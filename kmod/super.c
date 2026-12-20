// SPDX-License-Identifier: GPL-2.0
/* HyperFS: montaggio, superblocco, inode (sola lettura, fase F2). */
#include <linux/module.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/statfs.h>
#include <linux/fs_context.h>
#include <linux/seq_file.h>
#include <linux/uuid.h>
#include <linux/blkdev.h>
#include "hyperfs.h"

static struct kmem_cache *hfs_inode_cachep;

/* ------------------------------------------------------------------ inode */
static struct inode *hfs_alloc_inode(struct super_block *sb)
{
	struct hfs_inode_info *hi = alloc_inode_sb(sb, hfs_inode_cachep, GFP_KERNEL);

	if (!hi)
		return NULL;
	hi->leaf_type = HFS_LEAF_PLAIN;
	return &hi->vfs_inode;
}

static void hfs_free_inode(struct inode *inode)
{
	if (S_ISLNK(inode->i_mode))
		kfree(inode->i_link);
	kmem_cache_free(hfs_inode_cachep, HFS_I(inode));
}

static void init_once(void *p)
{
	struct hfs_inode_info *hi = p;

	inode_init_once(&hi->vfs_inode);
}

static void set_times(struct inode *inode, const struct hfs_inode_item *d)
{
	u32 rem;
	u64 s;

	s = div_u64_rem(le64_to_cpu(d->atime_ns), NSEC_PER_SEC, &rem);
	inode_set_atime(inode, s, rem);
	s = div_u64_rem(le64_to_cpu(d->mtime_ns), NSEC_PER_SEC, &rem);
	inode_set_mtime(inode, s, rem);
	s = div_u64_rem(le64_to_cpu(d->ctime_ns), NSEC_PER_SEC, &rem);
	inode_set_ctime(inode, s, rem);
}

/* Linux dev_t "grande" come lo restituisce stat(): major/minor a 12/20 bit. */
static dev_t decode_rdev(u64 r)
{
	u32 major = ((r >> 8) & 0xfff) | ((r >> 32) & ~0xfffU);
	u32 minor = (r & 0xff) | ((r >> 12) & ~0xffU);

	return MKDEV(major, minor);
}

static int hfs_read_symlink(struct inode *inode)
{
	struct hfs_cursor c;
	struct hfs_key key, want = hfs_mkkey(inode->i_ino, HFS_FILE_EXTENT_ITEM, 0);
	const struct hfs_file_extent *fe;
	const void *data;
	u32 len;
	char *target;
	int ret;

	hfs_cursor_init(&c, inode->i_sb);
	ret = hfs_cursor_seek_ge(&c, &want);
	if (!ret)
		ret = hfs_cursor_item(&c, &key, &data, &len);
	if (ret == -ENOENT || (!ret && hfs_key_cmp(&key, &want)))
		ret = -EUCLEAN;
	if (ret)
		goto out;
	fe = data;
	if (len < sizeof(*fe) || fe->kind != HFS_EXT_INLINE || len != sizeof(*fe) + le64_to_cpu(fe->len) ||
	    le64_to_cpu(fe->len) != inode->i_size || inode->i_size == 0 || inode->i_size >= PATH_MAX) {
		ret = -EUCLEAN;
		goto out;
	}
	target = kmalloc(inode->i_size + 1, GFP_KERNEL);
	if (!target) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy(target, (const char *)data + sizeof(*fe), inode->i_size);
	target[inode->i_size] = 0;
	inode->i_link = target;
out:
	hfs_cursor_release(&c);
	return ret;
}

static int hfs_fill_inode(struct inode *inode)
{
	struct hfs_cursor c;
	struct hfs_key key, want = hfs_mkkey(inode->i_ino, HFS_INODE_ITEM, 0);
	struct hfs_inode_item d;
	const void *data;
	u32 len, mode;
	int ret;

	hfs_cursor_init(&c, inode->i_sb);
	ret = hfs_cursor_seek_ge(&c, &want);
	if (!ret)
		ret = hfs_cursor_item(&c, &key, &data, &len);
	if (ret == -ENOENT || (!ret && (hfs_key_cmp(&key, &want) || len != sizeof(d))))
		ret = -ESTALE;
	if (ret) {
		hfs_cursor_release(&c);
		return ret;
	}
	memcpy(&d, data, sizeof(d));
	hfs_cursor_release(&c);

	mode = le32_to_cpu(d.mode);
	inode->i_mode = mode;
	i_uid_write(inode, le32_to_cpu(d.uid));
	i_gid_write(inode, le32_to_cpu(d.gid));
	set_nlink(inode, le32_to_cpu(d.nlink));
	i_size_write(inode, le64_to_cpu(d.size));
	inode->i_blocks = le64_to_cpu(d.nbytes) >> 9;
	HFS_I(inode)->leaf_type = d.leaf_type;
	set_times(inode, &d);

	switch (mode & S_IFMT) {
	case S_IFREG:
		inode->i_op = &hfs_file_iops;
		inode->i_fop = &hfs_file_fops;
		inode->i_mapping->a_ops = &hfs_aops;
		break;
	case S_IFDIR:
		inode->i_op = &hfs_dir_iops;
		inode->i_fop = &hfs_dir_fops;
		break;
	case S_IFLNK:
		ret = hfs_read_symlink(inode);
		if (ret)
			return ret;
		inode->i_op = &simple_symlink_inode_operations;
		inode->i_mapping->a_ops = &hfs_aops;
		break;
	case S_IFCHR: case S_IFBLK: case S_IFIFO: case S_IFSOCK:
		init_special_inode(inode, mode, decode_rdev(le64_to_cpu(d.rdev)));
		break;
	default:
		return -EUCLEAN;
	}
	return 0;
}

struct inode *hfs_iget(struct super_block *sb, u64 ino)
{
	struct inode *inode = iget_locked(sb, ino);
	int ret;

	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (!(inode->i_state & I_NEW))
		return inode;
	ret = hfs_fill_inode(inode);
	if (ret) {
		iget_failed(inode);
		return ERR_PTR(ret);
	}
	unlock_new_inode(inode);
	return inode;
}

/* ------------------------------------------------------------------ super */
static int hfs_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	struct super_block *sb = dentry->d_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u64 id = huge_encode_dev(sb->s_bdev->bd_dev);

	buf->f_type = HFS_MAGIC;
	buf->f_bsize = HFS_BLOCK_SIZE;
	buf->f_blocks = sbi->total_blocks;
	buf->f_bfree = buf->f_bavail = sbi->total_blocks - sbi->used_blocks;
	buf->f_files = sbi->next_ino - 1;
	buf->f_ffree = 0;
	buf->f_namelen = HFS_MAX_NAME;
	buf->f_fsid = u64_to_fsid(id);
	return 0;
}

static void hfs_put_super(struct super_block *sb)
{
	kfree(sb->s_fs_info);
	sb->s_fs_info = NULL;
}

static const struct super_operations hfs_sops = {
	.alloc_inode	= hfs_alloc_inode,
	.free_inode	= hfs_free_inode,
	.statfs		= hfs_statfs,
	.put_super	= hfs_put_super,
};

/* Sceglie fra i due superblocchi quello valido con la generazione piu' alta. */
static int hfs_read_super(struct super_block *sb, struct hfs_super_block *out)
{
	bool found = false;
	int i;

	for (i = 0; i < HFS_SB_COPIES; i++) {
		struct buffer_head *bh = sb_bread(sb, i);
		struct hfs_super_block *s;

		if (!bh)
			continue;
		s = (struct hfs_super_block *)bh->b_data;
		if (le64_to_cpu(s->magic) == HFS_SB_MAGIC &&
		    le32_to_cpu(s->csum) == crc32c(~0u, bh->b_data + 4, HFS_BLOCK_SIZE - 4) &&
		    le32_to_cpu(s->version) == HFS_FORMAT_VERSION &&
		    le32_to_cpu(s->block_size) == HFS_BLOCK_SIZE &&
		    (!found || le64_to_cpu(s->gen) > le64_to_cpu(out->gen))) {
			memcpy(out, s, sizeof(*out));
			found = true;
		}
		brelse(bh);
	}
	return found ? 0 : -EINVAL;
}

static int hfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct hfs_super_block disk;
	struct hfs_sb_info *sbi;
	struct inode *root;
	u64 dev_blocks;

	sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);
	if (!sbi)
		return -ENOMEM;
	sb->s_fs_info = sbi;
	sb->s_flags |= SB_RDONLY | SB_NODIRATIME;	/* F2: solo lettura */
	sb->s_magic = HFS_MAGIC;
	sb->s_op = &hfs_sops;
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_time_gran = 1;
	sb->s_time_min = 0;
	sb->s_time_max = U32_MAX * 4ULL;	/* abbastanza per i tempi realistici */

	if (!sb_set_blocksize(sb, HFS_BLOCK_SIZE)) {
		errorf(fc, "hyperfs: impossibile usare blocchi da 4 KiB");
		return -EINVAL;
	}
	if (hfs_read_super(sb, &disk)) {
		errorf(fc, "hyperfs: superblocco non valido");
		return -EINVAL;
	}
	if (le32_to_cpu(disk.feat_incompat) & ~HFS_INCOMPAT_SUPP) {
		errorf(fc, "hyperfs: feature incompatibili non supportate");
		return -EINVAL;
	}
	sbi->total_blocks = le64_to_cpu(disk.total_blocks);
	sbi->used_blocks = le64_to_cpu(disk.used_blocks);
	sbi->root_blocknr = le64_to_cpu(disk.root_blocknr);
	sbi->gen = le64_to_cpu(disk.gen);
	sbi->next_ino = le64_to_cpu(disk.next_ino);
	dev_blocks = bdev_nr_bytes(sb->s_bdev) >> HFS_BLOCK_SHIFT;
	if (sbi->total_blocks > dev_blocks || sbi->used_blocks > sbi->total_blocks ||
	    sbi->total_blocks < HFS_FIRST_DATA_BLOCK) {
		errorf(fc, "hyperfs: il volume dichiara %llu blocchi, il dispositivo ne ha %llu",
		       sbi->total_blocks, dev_blocks);
		return -EINVAL;
	}
	super_set_uuid(sb, disk.uuid, 16);

	root = hfs_iget(sb, HFS_ROOT_INO);
	if (IS_ERR(root))
		return PTR_ERR(root);
	if (!S_ISDIR(root->i_mode)) {
		iput(root);
		return -EUCLEAN;
	}
	sb->s_root = d_make_root(root);
	if (!sb->s_root)
		return -ENOMEM;
	return 0;
}

static int hfs_get_tree(struct fs_context *fc)
{
	return get_tree_bdev(fc, hfs_fill_super);
}

static int hfs_reconfigure(struct fs_context *fc)
{
	sync_filesystem(fc->root->d_sb);
	if (!(fc->sb_flags & SB_RDONLY))
		return -EROFS;	/* F2: solo lettura */
	return 0;
}

static const struct fs_context_operations hfs_context_ops = {
	.get_tree	= hfs_get_tree,
	.reconfigure	= hfs_reconfigure,
};

static int hfs_init_fs_context(struct fs_context *fc)
{
	fc->ops = &hfs_context_ops;
	if (fc->purpose == FS_CONTEXT_FOR_MOUNT)
		fc->sb_flags |= SB_RDONLY;	/* apre il dispositivo in sola lettura */
	return 0;
}

static struct file_system_type hfs_fs_type = {
	.owner			= THIS_MODULE,
	.name			= "hyperfs",
	.init_fs_context	= hfs_init_fs_context,
	.kill_sb		= kill_block_super,
	.fs_flags		= FS_REQUIRES_DEV,
};
MODULE_ALIAS_FS("hyperfs");

static int __init hfs_init(void)
{
	int ret;

	hfs_inode_cachep = kmem_cache_create("hyperfs_inode_cache", sizeof(struct hfs_inode_info), 0,
					     SLAB_RECLAIM_ACCOUNT | SLAB_ACCOUNT, init_once);
	if (!hfs_inode_cachep)
		return -ENOMEM;
	ret = register_filesystem(&hfs_fs_type);
	if (ret)
		kmem_cache_destroy(hfs_inode_cachep);
	else
		pr_info("hyperfs: registrato (formato v%d, sola lettura)\n", HFS_FORMAT_VERSION);
	return ret;
}

static void __exit hfs_exit(void)
{
	unregister_filesystem(&hfs_fs_type);
	rcu_barrier();	/* free_inode e' differito via RCU */
	kmem_cache_destroy(hfs_inode_cachep);
}

module_init(hfs_init);
module_exit(hfs_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("HyperFS - file system sperimentale (F2, sola lettura)");

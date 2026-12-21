// SPDX-License-Identifier: GPL-2.0
/* HyperFS: modulo, montaggio e superblocco (F3: lettura e scrittura). */
#include <linux/module.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/statfs.h>
#include <linux/fs_context.h>
#include <linux/seq_file.h>
#include <linux/uuid.h>
#include <linux/blkdev.h>
#include <linux/vmalloc.h>
#include "hyperfs.h"

static struct kmem_cache *hfs_inode_cachep;

static struct inode *hfs_alloc_inode(struct super_block *sb)
{
	struct hfs_inode_info *hi = alloc_inode_sb(sb, hfs_inode_cachep, GFP_KERNEL);

	if (!hi)
		return NULL;
	int i;

	hi->leaf_type = HFS_LEAF_PLAIN;
	hi->hflags = 0;
	hi->gen = 0;
	hi->class_id = 0;
	atomic_set(&hi->opens, 0);
	atomic_set(&hi->st_dirty, 0);
	hi->st_persisted = jiffies;
	for (i = 0; i < ST_N; i++)
		atomic64_set(&hi->st[i], 0);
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
	mutex_init(&hi->pack_lock);
}

static int hfs_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	struct super_block *sb = dentry->d_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u64 id = huge_encode_dev(sb->s_bdev->bd_dev);

	buf->f_type = HFS_MAGIC;
	buf->f_bsize = HFS_BLOCK_SIZE;
	buf->f_blocks = sbi->total_blocks;
	buf->f_bfree = hfs_avail_blocks(sbi);
	buf->f_bavail = hfs_avail_blocks(sbi) > HFS_RESERVE_BLOCKS ? hfs_avail_blocks(sbi) - HFS_RESERVE_BLOCKS : 0;
	buf->f_files = sbi->next_ino - 1;
	buf->f_ffree = 0;
	buf->f_namelen = HFS_MAX_NAME;
	buf->f_fsid = u64_to_fsid(id);
	return 0;
}

static int hfs_sync_fs(struct super_block *sb, int wait)
{
	if (sb_rdonly(sb) || !wait)
		return 0;
	return hfs_commit(sb);
}

static void hfs_free_sbi(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);

	if (!sbi)
		return;
	cancel_delayed_work_sync(&sbi->commit_work);
	kvfree(sbi->used_map);
	kvfree(sbi->pending_map);
	kfree(sbi->orphans);
	hfs_free_ring(sbi);
	hfs_packed_free(sbi);
	if (sbi->io)
		hfs_io_put(sbi->io);
	kfree(sbi);
	sb->s_fs_info = NULL;
}

static void hfs_put_super(struct super_block *sb)
{
	hfs_free_sbi(sb);
}

static void hfs_kill_sb(struct super_block *sb)
{
	kill_block_super(sb);
	hfs_free_sbi(sb);	/* montaggio fallito: put_super non e' stato chiamato */
}

static const struct super_operations hfs_sops = {
	.alloc_inode	= hfs_alloc_inode,
	.free_inode	= hfs_free_inode,
	.evict_inode	= hfs_evict_inode,
	.write_inode	= hfs_write_inode,
	.statfs		= hfs_statfs,
	.sync_fs	= hfs_sync_fs,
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
	int ret;

	sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);
	if (!sbi)
		return -ENOMEM;
	mutex_init(&sbi->cclock);
	xa_init(&sbi->cchunks);
	INIT_LIST_HEAD(&sbi->cc_lru);
	spin_lock_init(&sbi->zp_lock);
	INIT_LIST_HEAD(&sbi->zp_free);
	init_waitqueue_head(&sbi->zp_wq);
	mutex_init(&sbi->dlock);
	xa_init(&sbi->ddicts);
	sbi->sb = sb;
	init_rwsem(&sbi->tree_lock);
	spin_lock_init(&sbi->ev_lock);
	sbi->io = kzalloc(sizeof(*sbi->io), GFP_KERNEL);
	if (!sbi->io)
		return -ENOMEM;
	init_waitqueue_head(&sbi->io->wq);
	refcount_set(&sbi->io->ref, 1);
	atomic_set(&sbi->io_error, 0);
	INIT_DELAYED_WORK(&sbi->commit_work, hfs_commit_work);
	sb->s_fs_info = sbi;
	sb->s_flags |= SB_NODIRATIME;
	sb->s_magic = HFS_MAGIC;
	sb->s_op = &hfs_sops;
	sb->s_xattr = hfs_xattr_handlers;
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_time_gran = 1;
	sb->s_time_min = 0;
	sb->s_time_max = U32_MAX * 4ULL;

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
	if (!sb_rdonly(sb) && (le32_to_cpu(disk.feat_ro_compat) & ~HFS_ROCOMPAT_SUPP)) {
		errorf(fc, "hyperfs: feature ro_compat sconosciute: montare in sola lettura");
		return -EINVAL;
	}
	sbi->disk = disk;
	sbi->total_blocks = le64_to_cpu(disk.total_blocks);
	sbi->root_blocknr = le64_to_cpu(disk.root_blocknr);
	sbi->gen = le64_to_cpu(disk.gen);
	sbi->cur_gen = sbi->gen + 1;
	sbi->next_ino = le64_to_cpu(disk.next_ino);
	dev_blocks = bdev_nr_bytes(sb->s_bdev) >> HFS_BLOCK_SHIFT;
	if (sbi->total_blocks > dev_blocks || le64_to_cpu(disk.used_blocks) > sbi->total_blocks ||
	    sbi->total_blocks < HFS_FIRST_DATA_BLOCK) {
		errorf(fc, "hyperfs: il volume dichiara %llu blocchi, il dispositivo ne ha %llu",
		       sbi->total_blocks, dev_blocks);
		return -EINVAL;
	}
	sbi->free_blocks = sbi->total_blocks - le64_to_cpu(disk.used_blocks);
	super_set_uuid(sb, disk.uuid, 16);

	if (!sb_rdonly(sb)) {
		ret = hfs_prepare_rw(sb);
		if (ret) {
			errorf(fc, "hyperfs: impossibile preparare la scrittura (%d)", ret);
			return ret;
		}
	}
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
	if (sbi->rw_ready) {
		ret = hfs_recover_orphans(sb);
		if (ret)
			return ret;
	}
	return 0;
}

static int hfs_get_tree(struct fs_context *fc)
{
	return get_tree_bdev(fc, hfs_fill_super);
}

static int hfs_reconfigure(struct fs_context *fc)
{
	struct super_block *sb = fc->root->d_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	int ret;

	sync_filesystem(sb);
	if (!(fc->sb_flags & SB_RDONLY) && sb_rdonly(sb)) {
		if (sbi->aborted)
			return -EROFS;
		if (le32_to_cpu(sbi->disk.feat_ro_compat) & ~HFS_ROCOMPAT_SUPP)
			return -EROFS;
		ret = hfs_prepare_rw(sb);
		if (ret)
			return ret;
		ret = hfs_recover_orphans(sb);
		if (ret)
			return ret;
	} else if ((fc->sb_flags & SB_RDONLY) && !sb_rdonly(sb)) {
		ret = hfs_commit(sb);
		if (ret)
			return ret;
	}
	return 0;
}

static const struct fs_context_operations hfs_context_ops = {
	.get_tree	= hfs_get_tree,
	.reconfigure	= hfs_reconfigure,
};

static int hfs_init_fs_context(struct fs_context *fc)
{
	fc->ops = &hfs_context_ops;
	return 0;
}

static struct file_system_type hfs_fs_type = {
	.owner			= THIS_MODULE,
	.name			= "hyperfs",
	.init_fs_context	= hfs_init_fs_context,
	.kill_sb		= hfs_kill_sb,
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
		pr_info("hyperfs: registrato (formato v%d, lettura/scrittura)\n", HFS_FORMAT_VERSION);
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
MODULE_DESCRIPTION("HyperFS - file system sperimentale (F3)");

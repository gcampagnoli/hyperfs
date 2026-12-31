// SPDX-License-Identifier: GPL-2.0-or-later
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
#include <linux/fs_parser.h>
#include <linux/backing-dev.h>
#include <linux/exportfs.h>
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
	hi->trunc_keep = 0;
	hi->class_id = 0;
	hi->q_counted = false;
	hi->didx = NULL;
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
	hfs_reclaim_drain(HFS_SB(sb));
	return hfs_commit(sb);
}

static void hfs_free_sbi(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);

	if (!sbi)
		return;
	hfs_reclaim_exit(sbi);
	hfs_defer_exit(sbi);
	hfs_dirrm_exit(sbi);
	hfs_lc_exit(sbi);
	cancel_delayed_work_sync(&sbi->win_work);
	cancel_delayed_work_sync(&sbi->commit_work);
	kvfree(sbi->used_map);
	kvfree(sbi->pending_map);
	kvfree(sbi->flight_map);
	kvfree(sbi->snap_map);
	kfree(sbi->snap_arg);
	hfs_snap_mount_del(sbi);
	kfree(sbi->orphans);
	hfs_free_ring(sbi);
	hfs_packed_free(sbi);
	hfs_quota_free(sbi);
	xa_destroy(&sbi->mirrors);
	xa_destroy(&sbi->dup_new);
	xa_destroy(&sbi->parents);
	xa_destroy(&sbi->shared);
	hfs_codecs_put(sbi);
	if (sbi->io)
		hfs_io_put(sbi->io);
	if (sbi->io_spare)
		hfs_io_put(sbi->io_spare);
	kfree(sbi);
	sb->s_fs_info = NULL;
}

static void hfs_put_super(struct super_block *sb)
{
	/* inode cancellati durante lo smontaggio, dopo l'ultimo sync */
	if (!sb_rdonly(sb) && (hfs_reclaim_drain(HFS_SB(sb)) | (atomic_read(&HFS_SB(sb)->defer_count) != 0 || atomic_read(&HFS_SB(sb)->rm_count) != 0)))
		hfs_commit(sb);
	cancel_delayed_work_sync(&HFS_SB(sb)->win_work);
	hfs_win_save(sb);			/* lo smontaggio e' l'ultimo momento di riposo */
	hfs_seal_flush(sb, false);		/* resta qualcosa solo dopo un abort: si sganciano i buffer */
	hfs_ncache_release(sb);
	hfs_free_sbi(sb);
}

static void hfs_kill_sb(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);

	if (sbi && sbi->is_snap) {		/* dispositivo aperto senza reclamarlo e s_dev anonimo: vedi hfs_get_snap_tree */
		dev_t dev = sb->s_dev;

		generic_shutdown_super(sb);
		if (sb->s_bdev) {
			sync_blockdev(sb->s_bdev);
			bdev_fput(sb->s_bdev_file);
		}
		free_anon_bdev(dev);
	} else {
		if (sbi && !sb->s_root) {	/* montaggio fallito: put_super non passera' */
			hfs_seal_flush(sb, false);
			hfs_ncache_release(sb);
		}
		kill_block_super(sb);
	}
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

static struct hfs_sb_info *hfs_new_sbi(void)
{
	struct hfs_sb_info *sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);

	if (!sbi)
		return NULL;
	sbi->io = kzalloc(sizeof(*sbi->io), GFP_KERNEL);
	if (!sbi->io) {
		kfree(sbi);
		return NULL;
	}
	sbi->io_spare = kzalloc(sizeof(*sbi->io_spare), GFP_KERNEL);
	if (!sbi->io_spare) {
		kfree(sbi->io);
		kfree(sbi);
		return NULL;
	}
	init_waitqueue_head(&sbi->io_spare->wq);
	refcount_set(&sbi->io_spare->ref, 1);
	init_completion(&sbi->flight.done);
	hfs_cc_init(sbi);
	spin_lock_init(&sbi->zp_lock);
	INIT_LIST_HEAD(&sbi->zp_free);
	init_waitqueue_head(&sbi->zp_wq);
	mutex_init(&sbi->dlock);
	mutex_init(&sbi->mlock);
	xa_init(&sbi->ddicts);
	xa_init(&sbi->mirrors);
	xa_init(&sbi->dup_new);
	xa_init(&sbi->unsealed);
	xa_init(&sbi->parents);
	xa_init(&sbi->shared);
	mutex_init(&sbi->qlock);
	mutex_init(&sbi->commit_lock);
	init_waitqueue_head(&sbi->sync_wq);
	init_waitqueue_head(&sbi->batch_wq);
	xa_init(&sbi->quotas);
	init_rwsem(&sbi->tree_lock);
	spin_lock_init(&sbi->ev_lock);
	init_waitqueue_head(&sbi->io->wq);
	refcount_set(&sbi->io->ref, 1);
	atomic_set(&sbi->io_error, 0);
	INIT_DELAYED_WORK(&sbi->commit_work, hfs_commit_work);
	hfs_win_new(sbi);
	hfs_reclaim_init(sbi);
	hfs_defer_init(sbi);
	hfs_dirrm_init(sbi);
	hfs_lc_init(sbi);
	INIT_LIST_HEAD(&sbi->snap_node);
	return sbi;
}

static int hfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct hfs_super_block disk;
	struct hfs_sb_info *sbi;
	struct inode *root;
	u64 dev_blocks;
	int ret;

	sbi = sb->s_fs_info;			/* gia' presente per i montaggi di snapshot (serve alla chiave di condivisione) */
	if (!sbi) {
		sbi = hfs_new_sbi();
		if (!sbi)
			return -ENOMEM;
		sb->s_fs_info = sbi;
	}
	sbi->sb = sb;
	sb->s_flags |= SB_NODIRATIME | SB_NOSEC;	/* NOSEC: il VFS ricorda che un inode non ha security.capability */
	sb->s_magic = HFS_MAGIC;
	sb->s_op = &hfs_sops;
	sb->s_xattr = hfs_xattr_handlers;
	sb->s_export_op = &hfs_export_ops;
	sb->s_flags |= SB_POSIXACL;
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_time_gran = 1;
	sb->s_time_min = 0;
	sb->s_time_max = U32_MAX * 4ULL;

	if (sbi->is_snap) {
		/* il dispositivo e' aperto senza prenotarlo (il montaggio vivo lo tiene): la dimensione del blocco si imposta a mano */
		sb->s_blocksize = HFS_BLOCK_SIZE;
		sb->s_blocksize_bits = HFS_BLOCK_SHIFT;
	} else if (!sb_set_blocksize(sb, HFS_BLOCK_SIZE)) {
		errorf(fc, "hyperfs: impossibile usare blocchi da 4 KiB");
		return -EINVAL;
	}
	hfs_ncache_init(sb);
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
	sbi->dup = le32_to_cpu(disk.feat_incompat) & HFS_INCOMPAT_DUPMETA;
	if (sbi->dup && sbi->total_blocks > 0xffffffffULL) {
		errorf(fc, "hyperfs: con i metadati doppi il volume ha al massimo 2^32 blocchi");
		return -EINVAL;
	}
	dev_blocks = bdev_nr_bytes(sb->s_bdev) >> HFS_BLOCK_SHIFT;
	if (sbi->total_blocks > dev_blocks || le64_to_cpu(disk.used_blocks) > sbi->total_blocks ||
	    sbi->total_blocks < HFS_FIRST_DATA_BLOCK) {
		errorf(fc, "hyperfs: il volume dichiara %llu blocchi, il dispositivo ne ha %llu",
		       sbi->total_blocks, dev_blocks);
		return -EINVAL;
	}
	sbi->free_blocks = sbi->total_blocks - le64_to_cpu(disk.used_blocks);
	ret = hfs_codecs_load(sb);
	if (ret) {
		errorf(fc, "hyperfs: manca il modulo di un codec usato dal volume");
		return ret;
	}
	ret = hfs_snap_load(sb);
	if (ret) {
		errorf(fc, "hyperfs: tabella degli snapshot non valida (%d)", ret);
		return ret;
	}
	if (sbi->is_snap) {			/* montaggio di uno snapshot: radice e generazione di allora, sempre in sola lettura */
		ret = hfs_snap_select(sb, sbi->snap_arg);
		if (ret) {
			errorf(fc, "hyperfs: snapshot '%s' inesistente", sbi->snap_arg);
			return ret;
		}
		sb->s_flags |= SB_RDONLY;
		sbi->free_blocks = 0;
		hfs_snap_mount_add(sbi);
	}
	super_set_uuid(sb, disk.uuid, 16);

	if (!sb_rdonly(sb)) {
		ret = hfs_prepare_rw(sb);
		if (ret) {
			errorf(fc, "hyperfs: impossibile preparare la scrittura (%d)", ret);
			return ret;
		}
	}
	hfs_win_mount(sbi);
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

/*
 * Montaggio di uno snapshot (mount -o snapshot=<id|nome>): un secondo super_block sullo stesso dispositivo, in sola
 * lettura, con la radice dello snapshot. Non deve essere confuso con il montaggio vivo: ha un s_dev anonimo (la chiave
 * di get_tree_bdev e' il dev_t del dispositivo) e un test di condivisione suo (dispositivo e snapshot). Il dispositivo si
 * apre in lettura senza reclamarlo: il montaggio vivo ne e' il proprietario, e i blocchi raggiungibili da uno snapshot
 * il montaggio vivo non li riscrive mai.
 */
struct hfs_snap_key { dev_t dev; const char *arg; };

static int hfs_snap_test(struct super_block *s, struct fs_context *fc)
{
	struct hfs_snap_key *k = fc->sget_key;
	struct hfs_sb_info *o = s->s_fs_info;

	return o && o->is_snap && o->snap_dev == k->dev && !strcmp(o->snap_arg, k->arg);
}

static int hfs_snap_set(struct super_block *s, struct fs_context *fc)
{
	return get_anon_bdev(&s->s_dev);
}

static int hfs_get_snap_tree(struct fs_context *fc)
{
	struct hfs_snap_key key;
	struct hfs_sb_info *sbi;
	struct super_block *s;
	struct file *bf;
	dev_t dev;
	int err;

	if (!fc->source)
		return invalf(fc, "No source specified");
	err = lookup_bdev(fc->source, &dev);
	if (err) {
		errorf(fc, "%s: Can't lookup blockdev", fc->source);
		return err;
	}
	sbi = hfs_new_sbi();
	if (!sbi)
		return -ENOMEM;
	sbi->is_snap = true;
	sbi->snap_dev = dev;
	sbi->snap_arg = kstrdup(fc->fs_private, GFP_KERNEL);
	if (!sbi->snap_arg) {
		hfs_io_put(sbi->io);
		hfs_io_put(sbi->io_spare);
		kfree(sbi);
		return -ENOMEM;
	}
	fc->s_fs_info = sbi;			/* se non serve (montaggio gia' presente) lo libera hfs_free_fc */
	fc->sb_flags |= SB_RDONLY | SB_NOSEC;
	key.dev = dev;
	key.arg = sbi->snap_arg;
	fc->sget_key = &key;
	s = sget_fc(fc, hfs_snap_test, hfs_snap_set);
	if (IS_ERR(s))
		return PTR_ERR(s);
	if (!s->s_root) {
		bf = bdev_file_open_by_dev(dev, BLK_OPEN_READ, NULL, NULL);
		if (IS_ERR(bf)) {
			errorf(fc, "%s: Can't open blockdev", fc->source);
			err = PTR_ERR(bf);
			deactivate_locked_super(s);
			return err;
		}
		s->s_bdev_file = bf;
		s->s_bdev = file_bdev(bf);
		s->s_bdi = bdi_get(s->s_bdev->bd_disk->bdi);
		snprintf(s->s_id, sizeof(s->s_id), "%pg", s->s_bdev);
		err = hfs_fill_super(s, fc);
		if (err) {
			deactivate_locked_super(s);
			return err;
		}
		s->s_flags |= SB_ACTIVE;
	}
	fc->root = dget(s->s_root);
	return 0;
}

static int hfs_get_tree(struct fs_context *fc)
{
	if (fc->fs_private)
		return hfs_get_snap_tree(fc);
	return get_tree_bdev(fc, hfs_fill_super);
}

enum { Opt_snapshot };
static const struct fs_parameter_spec hfs_fs_parameters[] = {
	fsparam_string("snapshot", Opt_snapshot),
	{}
};

static int hfs_parse_param(struct fs_context *fc, struct fs_parameter *param)
{
	struct fs_parse_result result;
	int opt = fs_parse(fc, hfs_fs_parameters, param, &result);

	if (opt < 0)
		return opt;
	if (opt == Opt_snapshot) {
		if (!param->string || !*param->string)
			return invalf(fc, "snapshot: manca l'id o il nome");
		kfree(fc->fs_private);
		fc->fs_private = param->string;
		param->string = NULL;
	}
	return 0;
}

static void hfs_free_fc(struct fs_context *fc)
{
	struct hfs_sb_info *sbi = fc->s_fs_info;

	kfree(fc->fs_private);
	if (sbi) {				/* montaggio di snapshot non usato (gia' presente, o errore prima della sget) */
		hfs_io_put(sbi->io);
		hfs_io_put(sbi->io_spare);
		kfree(sbi->snap_arg);
		kfree(sbi);
		fc->s_fs_info = NULL;
	}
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
	.parse_param	= hfs_parse_param,
	.free		= hfs_free_fc,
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
	ret = hfs_gap_init();
	if (!ret) {
		ret = register_filesystem(&hfs_fs_type);
		if (ret)
			hfs_gap_exit();
	}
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
	hfs_gap_exit();
}

module_init(hfs_init);
module_exit(hfs_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("HyperFS - file system sperimentale (F3)");

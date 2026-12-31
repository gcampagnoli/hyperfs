// SPDX-License-Identifier: GPL-2.0-or-later
/* HyperFS: inode (lettura, creazione, aggiornamento, eliminazione, setattr/truncate). */
#include <linux/version.h>
#include <linux/slab.h>
#include <linux/pagemap.h>
#include <linux/posix_acl.h>
#include <linux/writeback.h>
#include <linux/mpage.h>
#include "hyperfs.h"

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

static __le64 ts_to_le_ns(struct timespec64 ts)
{
	if (ts.tv_sec < 0)
		return 0;
	return cpu_to_le64((u64)ts.tv_sec * NSEC_PER_SEC + ts.tv_nsec);
}

/* dev_t "grande" come lo restituisce stat(): major/minor a 12/20 bit. */
static dev_t decode_rdev(u64 r)
{
	u32 major = ((r >> 8) & 0xfff) | ((r >> 32) & ~0xfffU);
	u32 minor = (r & 0xff) | ((r >> 12) & ~0xffU);

	return MKDEV(major, minor);
}

static u64 encode_rdev(dev_t d)
{
	u64 major = MAJOR(d), minor = MINOR(d);

	return ((major & 0xfff) << 8) | (minor & 0xff) | ((minor & ~0xffULL) << 12) | ((major & ~0xfffULL) << 32);
}

static int hfs_read_symlink(struct inode *inode)
{
	struct hfs_sb_info *sbi = HFS_SB(inode->i_sb);
	struct hfs_key key = hfs_mkkey(inode->i_ino, HFS_FILE_EXTENT_ITEM, 0);
	struct hfs_file_extent *fe;
	u8 *buf;
	char *target;
	u32 len;
	int ret;

	if (inode->i_size == 0 || inode->i_size > HFS_MAX_SYMLINK)
		return -EUCLEAN;
	buf = kmalloc(sizeof(*fe) + HFS_MAX_SYMLINK, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	down_read(&sbi->tree_lock);
	ret = hfs_item_get(inode->i_sb, &key, buf, sizeof(*fe) + HFS_MAX_SYMLINK, &len);
	up_read(&sbi->tree_lock);
	if (ret) {
		ret = ret == -ENOENT || ret == -EOVERFLOW ? -EUCLEAN : ret;
		goto out;
	}
	fe = (void *)buf;
	if (len < sizeof(*fe) || fe->kind != HFS_EXT_INLINE || len != sizeof(*fe) + le64_to_cpu(fe->len) ||
	    le64_to_cpu(fe->len) != inode->i_size) {
		ret = -EUCLEAN;
		goto out;
	}
	target = kmalloc(inode->i_size + 1, GFP_KERNEL);
	if (!target) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy(target, buf + sizeof(*fe), inode->i_size);
	target[inode->i_size] = 0;
	inode->i_link = target;
out:
	kfree(buf);
	return ret;
}

static void hfs_set_ops(struct inode *inode)
{
	switch (inode->i_mode & S_IFMT) {
	case S_IFREG:
		inode->i_op = &hfs_file_iops;
		inode->i_fop = &hfs_file_fops;
		inode->i_mapping->a_ops = &hfs_aops;
		mapping_set_stable_writes(inode->i_mapping);
		mapping_set_release_always(inode->i_mapping);	/* invalidate/release_folio anche senza PG_private: servono alla prenotazione */
		break;
	case S_IFDIR:
		inode->i_op = &hfs_dir_iops;
		inode->i_fop = &hfs_dir_fops;
		break;
	case S_IFLNK:
		inode->i_op = &hfs_symlink_iops;
		inode->i_mapping->a_ops = &hfs_aops;
		break;
	}
}

static int hfs_fill_inode(struct inode *inode)
{
	struct hfs_sb_info *sbi = HFS_SB(inode->i_sb);
	struct hfs_key key = hfs_mkkey(inode->i_ino, HFS_INODE_ITEM, 0);
	struct hfs_inode_item d;
	u32 len, mode;
	int ret;

	down_read(&sbi->tree_lock);
	if (hfs_defer_get_item(inode->i_sb, inode->i_ino, &d)) {
		ret = 0;
		len = sizeof(d);
	} else {
		ret = hfs_item_get(inode->i_sb, &key, &d, sizeof(d), &len);
	}
	up_read(&sbi->tree_lock);
	if (ret == -ENOENT || ret == -EOVERFLOW || (!ret && len != sizeof(d)))
		return -ESTALE;
	if (ret)
		return ret;

	mode = le32_to_cpu(d.mode);
	inode->i_mode = mode;
	i_uid_write(inode, le32_to_cpu(d.uid));
	i_gid_write(inode, le32_to_cpu(d.gid));
	set_nlink(inode, le32_to_cpu(d.nlink));
	i_size_write(inode, le64_to_cpu(d.size));
	inode->i_blocks = le64_to_cpu(d.nbytes) >> 9;
	HFS_I(inode)->leaf_type = d.leaf_type;
	HFS_I(inode)->hflags = le32_to_cpu(d.flags);
	HFS_I(inode)->class_id = d.class_id;
	HFS_I(inode)->gen = le64_to_cpu(d.gen);
	HFS_I(inode)->q_uid = le32_to_cpu(d.uid);
	HFS_I(inode)->q_gid = le32_to_cpu(d.gid);
	HFS_I(inode)->q_blk = S_ISREG(mode) ? DIV_ROUND_UP_ULL(le64_to_cpu(d.size), HFS_BLOCK_SIZE) : 0;
	HFS_I(inode)->q_counted = true;
	set_times(inode, &d);
	if (S_ISREG(mode)) {
		down_read(&sbi->tree_lock);
		hfs_stats_load(inode);
		up_read(&sbi->tree_lock);
	}

	switch (mode & S_IFMT) {
	case S_IFREG: case S_IFDIR:
		hfs_set_ops(inode);
		break;
	case S_IFLNK:
		ret = hfs_read_symlink(inode);
		if (ret)
			return ret;
		hfs_set_ops(inode);
		break;
	case S_IFCHR: case S_IFBLK: case S_IFIFO: case S_IFSOCK:
		init_special_inode(inode, mode, decode_rdev(le64_to_cpu(d.rdev)));
		inode->i_op = &hfs_special_iops;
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
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
	if (!(inode_state_read_once(inode) & I_NEW))
#else
	if (!(inode->i_state & I_NEW))
#endif
		return inode;
	ret = hfs_fill_inode(inode);
	/* senza nomi e non in memoria: e' un orfano in attesa di eliminazione, non va riaperto */
	if (!ret && !inode->i_nlink && ino != HFS_ROOT_INO && HFS_SB(sb)->rw_ready)
		ret = -ESTALE;
	if (ret) {
		iget_failed(inode);
		return ERR_PTR(ret);
	}
	unlock_new_inode(inode);
	return inode;
}

/* Nuovo inode in memoria (l'elemento nell'albero lo scrive hfs_update_inode). tree_lock in scrittura. */
/* La parte che non ha bisogno di tree_lock: memoria, proprietario, tempi, operazioni. */
struct inode *hfs_alloc_vfs_inode(struct inode *dir, umode_t mode, dev_t rdev)
{
	struct inode *inode = new_inode(dir->i_sb);

	if (!inode)
		return NULL;
	inode_init_owner(&nop_mnt_idmap, inode, dir, mode);
	inode->i_blocks = 0;
	simple_inode_init_ts(inode);
	HFS_I(inode)->leaf_type = HFS_LEAF_PLAIN;
	set_nlink(inode, 1);
	hfs_set_ops(inode);
	if (!S_ISREG(mode) && !S_ISDIR(mode) && !S_ISLNK(mode)) {
		init_special_inode(inode, mode, rdev);
		inode->i_op = &hfs_special_iops;
	}
	if (S_ISDIR(mode))
		set_nlink(inode, 2);
	inode_has_no_xattr(inode);	/* appena creato: la prima scrittura non lo cerca nell'albero */
	return inode;
}

/* Numero, generazione e quota: tree_lock (in lettura solo per lazy_create). In caso di errore l'inode e' gia' rilasciato. */
struct inode *hfs_new_inode(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	int ret = hfs_quota_charge(sb, i_uid_read(inode), i_gid_read(inode), 0, 1);

	if (ret) {
		make_bad_inode(inode);		/* non e' ancora nell'albero: l'eliminazione non deve toccare nulla */
		iput(inode);
		return ERR_PTR(ret);
	}
	HFS_I(inode)->q_uid = i_uid_read(inode);
	HFS_I(inode)->q_gid = i_gid_read(inode);
	HFS_I(inode)->q_blk = 0;
	HFS_I(inode)->q_counted = true;
	spin_lock(&sbi->lc_lock);	/* con lazy_create si numera anche con tree_lock in sola lettura */
	inode->i_ino = sbi->next_ino++;
	spin_unlock(&sbi->lc_lock);
	HFS_I(inode)->gen = sbi->cur_gen;
	return inode;
}

void hfs_inode_to_item(struct inode *inode, struct hfs_inode_item *d)
{
	struct hfs_sb_info *sbi = HFS_SB(inode->i_sb);

	memset(d, 0, sizeof(*d));
	if (HFS_I(inode)->gen < sbi->cur_gen)
		HFS_I(inode)->gen = sbi->cur_gen;
	d->gen = cpu_to_le64(HFS_I(inode)->gen);
	/* troncamento in corso: i blocchi ci sono ancora, su disco resta la dimensione di prima (vedi hfs_truncate) */
	d->size = cpu_to_le64(max_t(u64, i_size_read(inode), READ_ONCE(HFS_I(inode)->trunc_keep)));
	d->nbytes = cpu_to_le64((u64)inode->i_blocks << 9);
	d->atime_ns = ts_to_le_ns(inode_get_atime(inode));
	d->mtime_ns = ts_to_le_ns(inode_get_mtime(inode));
	d->ctime_ns = ts_to_le_ns(inode_get_ctime(inode));
	d->rdev = cpu_to_le64(S_ISCHR(inode->i_mode) || S_ISBLK(inode->i_mode) ? encode_rdev(inode->i_rdev) : 0);
	d->nlink = cpu_to_le32(inode->i_nlink);
	d->mode = cpu_to_le32(inode->i_mode);
	d->uid = cpu_to_le32(i_uid_read(inode));
	d->gid = cpu_to_le32(i_gid_read(inode));
	d->leaf_type = HFS_I(inode)->leaf_type;
	d->flags = cpu_to_le32(HFS_I(inode)->hflags);
	d->class_id = HFS_I(inode)->class_id;
}

/* Scrive (o crea) l'elemento INODE. tree_lock in scrittura. */
int hfs_update_inode(struct inode *inode)
{
	struct hfs_key key = hfs_mkkey(inode->i_ino, HFS_INODE_ITEM, 0);
	struct hfs_inode_item d;

	hfs_quota_sync(inode);
	hfs_inode_to_item(inode, &d);
	hfs_defer_forget_item(inode->i_sb, inode->i_ino);
	return hfs_item_replace(inode->i_sb, &key, &d, sizeof(d));
}

int hfs_write_inode(struct inode *inode, struct writeback_control *wbc)
{
	struct super_block *sb = inode->i_sb;
	struct hfs_key key = hfs_mkkey(inode->i_ino, HFS_INODE_ITEM, 0);
	struct hfs_inode_item d;
	int ret;

	if (sb_rdonly(sb) || hfs_defer_write_inode(inode))
		return 0;
	ret = hfs_begin_meta(sb);
	if (ret)
		return ret == -EROFS ? 0 : ret;
	hfs_inode_to_item(inode, &d);
	if (hfs_defer_forget_item(sb, inode->i_ino))	/* creato in lazy_create: l'elemento va inserito */
		ret = hfs_item_replace(sb, &key, &d, sizeof(d));
	else
		ret = hfs_item_update(sb, &key, &d, sizeof(d));	/* se l'elemento non c'e' piu' l'inode e' stato cancellato */
	if (ret == -ENOENT)
		ret = 0;
	else if (!ret && inode->i_nlink)
		ret = hfs_stats_store(inode);
	if (ret)
		hfs_abort(sb, "aggiornamento inode", ret);
	hfs_end(sb);
	return ret;
}

void hfs_evict_inode(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;

	truncate_inode_pages_final(&inode->i_data);
	hfs_didx_free(HFS_I(inode)->didx);
	HFS_I(inode)->didx = NULL;
	if (!inode->i_nlink && !is_bad_inode(inode) && !sb_rdonly(sb) && HFS_SB(sb)->rw_ready) {
		if (hfs_reclaim_queue(sb, inode->i_ino)) {
			hfs_quota_release(inode);	/* il resto lo fa il lavoro in background */
		} else if (!hfs_begin_free(sb)) {
			int ret = hfs_destroy_inode_items(sb, inode->i_ino);

			if (!ret)
				hfs_quota_release(inode);
			if (ret == -ENOSPC)		/* fra due passi: l'albero e' coerente, l'inode resta orfano (recupero al prossimo montaggio) */
				pr_warn("hyperfs: inode %lu non eliminato per mancanza di spazio, resta orfano\n", inode->i_ino);
			else if (ret && ret != -ENOENT)
				hfs_abort(sb, "eliminazione inode", ret);
			hfs_end(sb);
		}
	}
	clear_inode(inode);
}

/* ------------------------------------------------------------------ truncate / setattr */

/* Converte un file INLINE in PLAIN scrivendo subito la pagina 0 in un blocco (nella stessa transazione). */
int hfs_convert_inline(struct inode *inode)
{
	struct folio *folio;
	int ret;

	if (HFS_I(inode)->leaf_type != HFS_LEAF_INLINE || !S_ISREG(inode->i_mode))
		return 0;
	folio = read_mapping_folio(inode->i_mapping, 0, NULL);
	if (IS_ERR(folio))
		return PTR_ERR(folio);
	folio_lock(folio);
	if (!folio_test_uptodate(folio) || HFS_I(inode)->leaf_type != HFS_LEAF_INLINE) {
		ret = folio_test_uptodate(folio) ? 0 : -EIO;
		folio_unlock(folio);
		folio_put(folio);
		return ret;
	}
	ret = hfs_convert_inline_folio(inode, folio);	/* sblocca la pagina */
	if (!ret)
		folio_wait_writeback(folio);
	folio_put(folio);
	return ret;
}

int hfs_inline_to_plain(struct inode *inode) { return hfs_convert_inline(inode); }

/* Azzera la coda dell'ultima pagina oltre newsize (anche su disco, tramite page cache). */
static int hfs_zero_tail(struct inode *inode, loff_t newsize)
{
	unsigned int off = newsize & (HFS_BLOCK_SIZE - 1);
	struct folio *folio;

	if (!off || newsize >= i_size_read(inode))
		return 0;
	folio = read_mapping_folio(inode->i_mapping, newsize >> HFS_BLOCK_SHIFT, NULL);
	if (IS_ERR(folio))
		return PTR_ERR(folio);
	folio_lock(folio);
	folio_wait_writeback(folio);	/* la scrittura in volo ha gia' il checksum di questo contenuto */
	hfs_resv_folio(folio, true);		/* accorciare un file non deve fallire: usa la riserva */
	folio_zero_segment(folio, off, HFS_BLOCK_SIZE);
	folio_mark_dirty(folio);
	folio_unlock(folio);
	folio_put(folio);
	return 0;
}

static int hfs_do_truncate(struct inode *inode, loff_t newsize)
{
	struct super_block *sb = inode->i_sb;
	loff_t old = i_size_read(inode);
	u64 freed;
	int ret;

	if (S_ISREG(inode->i_mode)) {			/* il contenuto cambia: l'archiviazione a campate in corso non vale piu' */
		ret = hfs_pack_discard_stage(inode);
		if (ret)
			return ret;
	}
	if (S_ISREG(inode->i_mode) &&
	    (HFS_I(inode)->leaf_type == HFS_LEAF_PACKED || (HFS_I(inode)->hflags & HFS_INO_OVERLAY))) {
		if (newsize == 0) {
			ret = hfs_begin_free(sb);
			if (ret)
				return ret;
			/* una sola transazione: con uno snapshot nulla si libera e ogni riferimento puo' toccare tre percorsi dell'albero.
			 * Se lo spazio (dopo un commit) non basta si rifiuta prima di toccare qualcosa. */
			ret = hfs_make_room(sb, (3 * (u64)READ_ONCE(HFS_SB(sb)->tree_height) + 3) *
					    min_t(u64, i_size_read(inode) / 16384 + 1, 64) + 16);
			if (ret) {
				hfs_end(sb);
				return ret;
			}
			ret = hfs_truncate_extents(sb, inode->i_ino, 0, &freed);	/* elimina i riferimenti PACKED */
			if (!ret) {
				HFS_I(inode)->leaf_type = HFS_LEAF_PLAIN;
				HFS_I(inode)->hflags &= ~HFS_INO_OVERLAY;
				inode->i_blocks = 0;
				i_size_write(inode, 0);
				ret = hfs_update_inode(inode);
			}
			if (ret)
				hfs_abort(sb, "truncate PACKED", ret);
			hfs_end(sb);
			if (!ret)
				truncate_pagecache(inode, 0);
			return ret;
		}
		/* accorciare butta via parte della base: si ripristina. Allungare no: oltre la base si leggono zeri */
		ret = newsize < old ? hfs_unpack_inode(inode) : hfs_packed_to_overlay(inode);
		if (ret)
			return ret;
	}
	if (S_ISREG(inode->i_mode) && HFS_I(inode)->leaf_type == HFS_LEAF_INLINE) {
		if (newsize == 0) {
			ret = hfs_begin_free(sb);	/* svuotare deve riuscire anche a volume pieno */
			if (ret)
				return ret;
			ret = hfs_truncate_extents(sb, inode->i_ino, 0, &freed);
			if (!ret) {
				HFS_I(inode)->leaf_type = HFS_LEAF_PLAIN;
				i_size_write(inode, 0);
				ret = hfs_update_inode(inode);
			}
			if (ret)
				hfs_abort(sb, "truncate inline", ret);
			hfs_end(sb);
			if (!ret)
				truncate_pagecache(inode, 0);
			return ret;
		}
		ret = hfs_convert_inline(inode);
		if (ret)
			return ret;
	}
	if (newsize < old) {
		ret = hfs_zero_tail(inode, newsize);
		if (ret)
			return ret;
	}
	/*
	 * truncate_setsize cambia i_size fuori da tree_lock e i blocchi si liberano solo dopo: se nel frattempo qualcuno
	 * riscrive l'inode (writeback) e passa un commit, su disco resterebbero la dimensione nuova e i blocchi vecchi.
	 */
	WRITE_ONCE(HFS_I(inode)->trunc_keep, newsize < old ? old : 0);
	smp_wmb();
	truncate_setsize(inode, newsize);
	/* estendere non alloca blocchi: basta aggiornare l'inode. Se la transazione non si apre, la dimensione torna quella
	 * di prima: un truncate che riporta un errore non deve aver cambiato il file */
	ret = newsize < old ? hfs_begin_free(sb) : hfs_begin_meta(sb);
	if (ret) {
		truncate_setsize(inode, old);
		WRITE_ONCE(HFS_I(inode)->trunc_keep, 0);
		return ret;
	}
	WRITE_ONCE(HFS_I(inode)->trunc_keep, 0);	/* da qui dimensione e blocchi cambiano nella stessa transazione */
	if (newsize < old) {
		ret = hfs_truncate_extents(sb, inode->i_ino, DIV_ROUND_UP_ULL(newsize, HFS_BLOCK_SIZE), &freed);
		if (!ret)
			inode->i_blocks -= freed * (HFS_BLOCK_SIZE >> 9);
	}
	if (!ret)
		ret = hfs_update_inode(inode);
	if (ret)
		hfs_abort(sb, "truncate", ret);
	hfs_end(sb);
	return ret;
}

int hfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry, struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	struct super_block *sb = inode->i_sb;
	int ret;

	ret = setattr_prepare(idmap, dentry, attr);
	if (ret)
		return ret;
	if (sb_rdonly(sb))
		return -EROFS;
	if ((attr->ia_valid & ATTR_SIZE) && attr->ia_size != i_size_read(inode)) {
		if (!S_ISREG(inode->i_mode))
			return -EINVAL;
		if (attr->ia_size > i_size_read(inode)) {
			ret = hfs_quota_grow(inode, attr->ia_size);
			if (ret)
				return ret;
		}
		ret = hfs_do_truncate(inode, attr->ia_size);
		if (ret) {
			hfs_quota_sync(inode);
			return ret;
		}
	}
	if (attr->ia_valid & (ATTR_UID | ATTR_GID)) {
		ret = hfs_quota_chown(inode,
				      attr->ia_valid & ATTR_UID ? from_kuid(&init_user_ns, from_vfsuid(idmap, i_user_ns(inode), attr->ia_vfsuid)) : i_uid_read(inode),
				      attr->ia_valid & ATTR_GID ? from_kgid(&init_user_ns, from_vfsgid(idmap, i_user_ns(inode), attr->ia_vfsgid)) : i_gid_read(inode));
		if (ret)
			return ret;
	}
	setattr_copy(idmap, inode, attr);
	/* da qui le modifiche sono gia' applicate (anche un truncate): non si puo' piu' rispondere ENOSPC. Se la
	 * transazione non si apre, l'inode resta da scrivere e ci pensa ->write_inode */
	ret = hfs_begin_meta(sb);
	if (ret) {
		if (ret == -EROFS)
			return ret;
		mark_inode_dirty(inode);
		return 0;
	}
	ret = hfs_update_inode(inode);
	if (ret)
		hfs_abort(sb, "setattr", ret);
	hfs_end(sb);
	if (!ret && (attr->ia_valid & ATTR_MODE))
		ret = posix_acl_chmod(idmap, dentry, inode->i_mode);
	return ret;
}

int hfs_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	struct inode *inode = file->f_mapping->host;
	int ret;

	ret = file_write_and_wait_range(file, start, end);
	if (ret)
		return ret;
	ret = sync_inode_metadata(inode, 1);
	if (ret)
		return ret;
	return hfs_commit_group(inode->i_sb);
}

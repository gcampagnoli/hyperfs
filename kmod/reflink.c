// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HyperFS: reflink (FICLONE, FICLONERANGE, FIDEDUPERANGE, copy_file_range). Le estensioni PLAIN si condividono blocco
 * per blocco; il conteggio dei riferimenti vive in memoria e si ricostruisce al montaggio (HFS_INCOMPAT_REFLINK). Un file
 * PACKED clonato per intero in un file vuoto resta PACKED e condivide i chunk.
 */
#include "hyperfs.h"

/* Porta un file alla foglia PLAIN. inode_lock e invalidate_lock tenuti. */
static int make_plain(struct inode *inode)
{
	int ret = 0;

	if (HFS_I(inode)->leaf_type == HFS_LEAF_PACKED || (HFS_I(inode)->hflags & HFS_INO_OVERLAY))
		ret = hfs_unpack_inode(inode);
	return ret ? ret : hfs_inline_to_plain(inode);
}

static int clone_blocks(struct inode *src, struct inode *dst, loff_t pos_in, loff_t pos_out, loff_t len)
{
	struct super_block *sb = src->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u64 slb = pos_in >> HFS_BLOCK_SHIFT, dlb = pos_out >> HFS_BLOCK_SHIFT;
	u64 n = DIV_ROUND_UP_ULL(len, HFS_BLOCK_SIZE);
	int ret = 0;

	while (n && !ret) {
		u64 done = 0;
		loff_t end;

		ret = hfs_begin(sb);
		if (ret)
			break;
		ret = hfs_make_room(sb, 8 * (u64)READ_ONCE(sbi->tree_height) + 16);
		if (!ret) {
			sbi->disk.feat_incompat |= cpu_to_le32(HFS_INCOMPAT_REFLINK);
			ret = hfs_clone_step(sb, src->i_ino, dst, slb, dlb, n, &done);
		}
		if (!ret) {
			/* la dimensione cresce con i blocchi: ogni commit intermedio resta coerente */
			end = min_t(loff_t, pos_out + len, (loff_t)(dlb + done) << HFS_BLOCK_SHIFT);
			if (end > i_size_read(dst))
				i_size_write(dst, end);
			ret = hfs_update_inode(dst);
			if (ret)
				hfs_abort(sb, "clonazione", ret);
		}
		hfs_end(sb);
		slb += done;
		dlb += done;
		n -= done;
		if (fatal_signal_pending(current))
			ret = -EINTR;
		cond_resched();
	}
	return ret;
}

loff_t hfs_remap_file_range(struct file *file_in, loff_t pos_in, struct file *file_out, loff_t pos_out, loff_t len,
			    unsigned int remap_flags)
{
	struct inode *src = file_inode(file_in), *dst = file_inode(file_out);
	bool dedup = remap_flags & REMAP_FILE_DEDUP, whole;
	int ret;

	if (remap_flags & ~(REMAP_FILE_DEDUP | REMAP_FILE_ADVISORY))
		return -EINVAL;
	lock_two_nondirectories(src, dst);
	filemap_invalidate_lock_two(src->i_mapping, dst->i_mapping);
	inode_dio_wait(src);
	inode_dio_wait(dst);

	/* file PACKED: e' gia' deduplicato, e "ripristinarlo per deduplicarlo" occuperebbe spazio invece di liberarlo */
	ret = -EOPNOTSUPP;
	if (dedup && (HFS_I(src)->leaf_type != HFS_LEAF_PLAIN || HFS_I(dst)->leaf_type != HFS_LEAF_PLAIN ||
		      ((HFS_I(src)->hflags | HFS_I(dst)->hflags) & HFS_INO_OVERLAY)))
		goto out;
	ret = hfs_pack_discard_stage(dst);
	if (ret)
		goto out;
	whole = !dedup && src != dst && HFS_I(src)->leaf_type == HFS_LEAF_PACKED && !pos_in && !pos_out &&
		!i_size_read(dst) && i_size_read(src) && (!len || len >= i_size_read(src));
	if (!whole) {
		ret = make_plain(src);
		if (!ret)
			ret = make_plain(dst);
		if (ret)
			goto out;
	}
	ret = generic_remap_file_range_prep(file_in, pos_in, file_out, pos_out, &len, remap_flags);
	if (ret < 0 || !len)
		goto out;
	ret = hfs_quota_grow(dst, pos_out + len);
	if (ret)
		goto out;
	truncate_inode_pages_range(dst->i_mapping, pos_out, round_up(pos_out + len, PAGE_SIZE) - 1);
	if (whole) {
		ret = hfs_packed_clone(src, dst);
	} else {
		ret = clone_blocks(src, dst, pos_in, pos_out, len);
	}
	hfs_quota_sync(dst);
out:
	filemap_invalidate_unlock_two(src->i_mapping, dst->i_mapping);
	unlock_two_nondirectories(src, dst);
	return ret < 0 ? ret : len;
}

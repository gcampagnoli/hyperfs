// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HyperFS: fallocate. Modi: preallocazione (con e senza KEEP_SIZE), PUNCH_HOLE e ZERO_RANGE; COLLAPSE_RANGE e
 * INSERT_RANGE non ci sono (sposterebbero le chiavi di tutte le estensioni successive).
 *
 * La preallocazione crea estensioni PREALLOC: la prima scrittura va in quegli stessi blocchi, quindi non puo' fallire
 * per mancanza di spazio per i dati. I metadati (le estensioni che si spezzano) si prendono invece dallo spazio libero.
 */
#include "hyperfs.h"
#include <linux/falloc.h>
#include <linux/pagemap.h>

/* Azzera nella page cache [from, to), dentro un solo blocco, se quel blocco ha dati. */
static int zero_partial(struct inode *inode, loff_t from, loff_t to)
{
	struct hfs_sb_info *sbi = HFS_SB(inode->i_sb);
	struct folio *folio;
	u64 phys;
	u32 crc;
	int ret;

	if (from >= to || from >= i_size_read(inode))
		return 0;
	down_read(&sbi->tree_lock);
	ret = hfs_lookup_block(inode->i_sb, inode->i_ino, from >> HFS_BLOCK_SHIFT, &phys, &crc);
	up_read(&sbi->tree_lock);
	if (ret == -ENOENT)		/* buco (le pagine sporche sono gia' state scritte): e' gia' zero */
		return 0;
	if (ret)
		return ret;
	folio = read_mapping_folio(inode->i_mapping, from >> HFS_BLOCK_SHIFT, NULL);
	if (IS_ERR(folio))
		return PTR_ERR(folio);
	folio_lock(folio);
	folio_wait_writeback(folio);	/* la scrittura in volo ha gia' il checksum di questo contenuto */
	ret = hfs_resv_folio(folio, false);
	if (!ret) {
		folio_zero_segment(folio, from & (HFS_BLOCK_SIZE - 1), ((to - 1) & (HFS_BLOCK_SIZE - 1)) + 1);
		folio_mark_dirty(folio);
	}
	folio_unlock(folio);
	folio_put(folio);
	return ret;
}

/* Toglie i blocchi [first, end) e la relativa page cache. inode_lock e invalidate_lock tenuti. */
static int punch_blocks(struct inode *inode, u64 first, u64 end)
{
	struct super_block *sb = inode->i_sb;
	u64 freed = 0;
	int ret;

	if (first >= end)
		return 0;
	truncate_pagecache_range(inode, (loff_t)first << HFS_BLOCK_SHIFT, ((loff_t)end << HFS_BLOCK_SHIFT) - 1);
	ret = hfs_begin_free(sb);
	if (ret)
		return ret;
	ret = hfs_punch_extents(sb, inode->i_ino, first, end, &freed);
	inode->i_blocks -= freed * (HFS_BLOCK_SIZE >> 9);
	if (!ret || ret == -ENOSPC) {
		int r = hfs_update_inode(inode);

		if (r)
			ret = r;
	}
	if (ret && ret != -ENOSPC)
		hfs_abort(sb, "punch hole", ret);
	hfs_end(sb);
	return ret;
}

/* Riserva i buchi di [first, end). Con 'grow' la dimensione cresce insieme ai blocchi, fino a new_size. */
static int prealloc_blocks(struct inode *inode, u64 first, u64 end, bool grow, loff_t new_size)
{
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u64 lblk = first;
	int ret = 0;

	while (lblk < end && !ret) {
		bool mapped;
		u64 n, avail, phys;
		u32 got = 0;

		if (fatal_signal_pending(current))
			return -EINTR;
		cond_resched();
		ret = hfs_begin(sb);
		if (ret)
			return ret;
		ret = hfs_extent_span(sb, inode->i_ino, lblk, end, &mapped, &n);
		if (ret)
			goto next;
		if (!mapped) {
			n = min_t(u64, n, HFS_MAX_EXTENT_BLOCKS);
			avail = hfs_avail_blocks(sbi);
			if (avail <= HFS_RESERVE_BLOCKS) {
				ret = hfs_make_room(sb, HFS_RESERVE_BLOCKS + n);
				avail = hfs_avail_blocks(sbi);
				if (avail <= HFS_RESERVE_BLOCKS) {
					ret = ret ?: -ENOSPC;
					goto next;
				}
				ret = 0;
			}
			n = min(n, avail - HFS_RESERVE_BLOCKS);
			phys = hfs_alloc_run(sb, 1, n, &got);
			if (!phys) {
				ret = -ENOSPC;
				goto next;
			}
			sbi->disk.feat_incompat |= cpu_to_le32(HFS_INCOMPAT_PREALLOC);
			HFS_I(inode)->hflags |= HFS_INO_PREALLOC;
			ret = hfs_insert_prealloc(sb, inode->i_ino, lblk, phys, got);
			if (ret) {
				hfs_abort(sb, "preallocazione", ret);
				goto next;
			}
			inode->i_blocks += (u64)got * (HFS_BLOCK_SIZE >> 9);
			n = got;
		}
		lblk += n;
		if (grow) {
			loff_t sz = min_t(loff_t, (loff_t)lblk << HFS_BLOCK_SHIFT, new_size), old = i_size_read(inode);

			if (sz > old) {
				i_size_write(inode, sz);
				pagecache_isize_extended(inode, old, sz);
			}
		}
		ret = hfs_update_inode(inode);
		if (ret)
			hfs_abort(sb, "preallocazione", ret);
next:
		hfs_end(sb);
	}
	return ret;
}

long hfs_fallocate(struct file *file, int mode, loff_t offset, loff_t len)
{
	struct inode *inode = file_inode(file);
	struct address_space *mapping = inode->i_mapping;
	int op = mode & ~FALLOC_FL_KEEP_SIZE;
	bool keep = mode & FALLOC_FL_KEEP_SIZE;
	loff_t end = offset + len, old;
	u64 first, last;
	int ret;

	if (op != FALLOC_FL_ALLOCATE_RANGE && op != FALLOC_FL_PUNCH_HOLE && op != FALLOC_FL_ZERO_RANGE)
		return -EOPNOTSUPP;
	if (!S_ISREG(inode->i_mode))
		return -EOPNOTSUPP;

	inode_lock(inode);
	old = i_size_read(inode);
	ret = 0;
	if (op != FALLOC_FL_PUNCH_HOLE && end > old) {
		if (!keep)
			ret = inode_newsize_ok(inode, end);
		/* blocchi oltre la fine del file non sono contati dalle quote (contano la dimensione): con le quote si rifiuta */
		else if (le32_to_cpu(HFS_SB(inode->i_sb)->disk.feat_incompat) & HFS_INCOMPAT_QUOTA)
			ret = -EOPNOTSUPP;
	}
	if (ret)
		goto out;
	ret = file_modified(file);
	if (ret)
		goto out;
	if (!keep && op != FALLOC_FL_PUNCH_HOLE && end > old) {
		ret = hfs_quota_grow(inode, end);
		if (ret)
			goto out;
	}
	ret = hfs_pack_discard_stage(inode);
	if (!ret && (HFS_I(inode)->leaf_type == HFS_LEAF_PACKED || (HFS_I(inode)->hflags & HFS_INO_OVERLAY)))
		ret = hfs_unpack_inode(inode);
	if (!ret)
		ret = hfs_inline_to_plain(inode);
	if (!ret)
		ret = filemap_write_and_wait_range(mapping, round_down(offset, HFS_BLOCK_SIZE),
						   round_up(end, HFS_BLOCK_SIZE) - 1);
	if (ret)
		goto out_quota;

	first = round_up(offset, HFS_BLOCK_SIZE) >> HFS_BLOCK_SHIFT;
	last = end >> HFS_BLOCK_SHIFT;
	if (op != FALLOC_FL_ALLOCATE_RANGE) {		/* parti di blocco ai due estremi */
		ret = zero_partial(inode, offset, min_t(loff_t, end, (loff_t)first << HFS_BLOCK_SHIFT));
		if (!ret && last >= first)
			ret = zero_partial(inode, max_t(loff_t, offset, (loff_t)last << HFS_BLOCK_SHIFT), end);
		if (ret)
			goto out_quota;
	}

	filemap_invalidate_lock(mapping);
	if (op != FALLOC_FL_ALLOCATE_RANGE)
		ret = punch_blocks(inode, first, last);
	if (!ret && op == FALLOC_FL_ALLOCATE_RANGE)
		ret = prealloc_blocks(inode, offset >> HFS_BLOCK_SHIFT, round_up(end, HFS_BLOCK_SIZE) >> HFS_BLOCK_SHIFT,
				      !keep, end);
	else if (!ret && op == FALLOC_FL_ZERO_RANGE)
		ret = prealloc_blocks(inode, first, last, !keep, end);
	/* ZERO_RANGE puo' estendere il file anche quando l'ultimo tratto e' un pezzo di blocco */
	if (!ret && op == FALLOC_FL_ZERO_RANGE && !keep && end > i_size_read(inode)) {
		loff_t cur = i_size_read(inode);

		ret = hfs_begin_meta(inode->i_sb);
		if (!ret) {
			i_size_write(inode, end);
			pagecache_isize_extended(inode, cur, end);
			ret = hfs_update_inode(inode);
			if (ret)
				hfs_abort(inode->i_sb, "zero range", ret);
			hfs_end(inode->i_sb);
		}
	}
	filemap_invalidate_unlock(mapping);
	if (!ret) {
		inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
		mark_inode_dirty(inode);
		if (file->f_flags & O_DSYNC)
			ret = hfs_fsync(file, offset, end - 1, 1);
	}
out_quota:
	hfs_quota_sync(inode);
out:
	inode_unlock(inode);
	return ret;
}

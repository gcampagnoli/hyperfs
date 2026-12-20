// SPDX-License-Identifier: GPL-2.0
/*
 * HyperFS: dati dei file.
 * Lettura: page cache + mappa a estensioni. Scrittura: i dati restano nella page cache; al
 * writeback ogni blocco sporco va SEMPRE in un blocco nuovo (copy-on-write), con il suo
 * checksum, e solo allora la mappa viene aggiornata nella transazione corrente.
 */
#include "hyperfs.h"
#include <linux/mpage.h>
#include <linux/highmem.h>
#include <linux/bio.h>
#include <linux/pagemap.h>
#include <linux/writeback.h>
#include <linux/blkdev.h>



/* Traduce un blocco logico in fisico cercando l'estensione PLAIN che lo contiene. */
int hfs_get_block(struct inode *inode, sector_t iblock, struct buffer_head *bh, int create)
{
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_cursor c;
	struct hfs_key key, want = hfs_mkkey(inode->i_ino, HFS_FILE_EXTENT_ITEM, (u64)iblock << HFS_BLOCK_SHIFT);
	const struct hfs_file_extent *fe;
	const void *data;
	u32 len;
	int ret;

	if (create)
		return -EROFS;
	down_read(&sbi->tree_lock);
	hfs_cursor_init(&c, sb);
	ret = hfs_cursor_seek_le(&c, &want);
	if (ret == -ENOENT) {
		ret = 0;			/* buco */
		goto out_unlock;
	}
	if (!ret)
		ret = hfs_cursor_item(&c, &key, &data, &len);
	if (ret)
		goto out;
	if (le64_to_cpu(key.objectid) != inode->i_ino || key.type != HFS_FILE_EXTENT_ITEM) {
		ret = 0;			/* nessuna estensione prima di questo blocco */
		goto out;
	}
	fe = data;
	if (len < sizeof(*fe)) {
		ret = -EUCLEAN;
		goto out;
	}
	if (fe->kind == HFS_EXT_PLAIN) {
		u64 start = le64_to_cpu(key.offset) >> HFS_BLOCK_SHIFT;
		u64 nb = le64_to_cpu(fe->nblocks), phys = le64_to_cpu(fe->phys_block);

		if (nb == 0 || phys < HFS_FIRST_DATA_BLOCK || phys + nb > sbi->total_blocks ||
		    nb > HFS_MAX_EXTENT_BLOCKS) {
			ret = -EUCLEAN;
			goto out;
		}
		if (iblock >= start && iblock - start < nb)
			map_bh(bh, sb, phys + (iblock - start));
	} else if (fe->kind != HFS_EXT_INLINE) {
		ret = -EUCLEAN;
	}
out:
	hfs_cursor_release(&c);
out_unlock:
	up_read(&sbi->tree_lock);
	return ret;
}

static int hfs_read_inline(struct folio *folio)
{
	struct inode *inode = folio->mapping->host;
	struct hfs_sb_info *sbi = HFS_SB(inode->i_sb);
	struct hfs_key key = hfs_mkkey(inode->i_ino, HFS_FILE_EXTENT_ITEM, 0);
	struct hfs_file_extent *fe;
	u8 *buf = NULL;
	u32 len;
	u64 n = 0;
	int ret = 0;

	if (folio->index == 0) {
		buf = kmalloc(sizeof(*fe) + HFS_MAX_INLINE, GFP_NOFS);
		if (!buf) {
			folio_unlock(folio);
			return -ENOMEM;
		}
		down_read(&sbi->tree_lock);
		ret = hfs_item_get(inode->i_sb, &key, buf, sizeof(*fe) + HFS_MAX_INLINE, &len);
		up_read(&sbi->tree_lock);
		if (ret == -ENOENT || ret == -EOVERFLOW)
			ret = -EUCLEAN;
		if (!ret) {
			fe = (void *)buf;
			n = le64_to_cpu(fe->len);
			if (len < sizeof(*fe) || fe->kind != HFS_EXT_INLINE || len != sizeof(*fe) + n ||
			    n > HFS_MAX_INLINE || n > folio_size(folio))
				ret = -EUCLEAN;
			else
				memcpy_to_folio(folio, 0, buf + sizeof(*fe), n);
		}
		kfree(buf);
		if (ret) {
			folio_unlock(folio);
			return ret;
		}
	}
	folio_zero_segment(folio, n, folio_size(folio));
	folio_mark_uptodate(folio);
	folio_unlock(folio);
	return 0;
}

static int hfs_read_folio(struct file *file, struct folio *folio)
{
	struct inode *inode = folio->mapping->host;

	if (S_ISLNK(inode->i_mode)) {
		folio_unlock(folio);
		return -EINVAL;
	}
	if (HFS_I(inode)->leaf_type == HFS_LEAF_INLINE)
		return hfs_read_inline(folio);
	return block_read_full_folio(folio, hfs_get_block);
}

static void hfs_readahead(struct readahead_control *rac)
{
	struct inode *inode = rac->mapping->host;

	if (HFS_I(inode)->leaf_type == HFS_LEAF_INLINE)
		return;
	mpage_readahead(rac, hfs_get_block);
}

static sector_t hfs_bmap(struct address_space *mapping, sector_t block)
{
	return generic_block_bmap(mapping, block, hfs_get_block);
}

/* ------------------------------------------------------------------ scrittura */
static int hfs_write_begin(const struct kiocb *iocb, struct address_space *mapping, loff_t pos,
			   unsigned len, struct folio **foliop, void **fsdata)
{
	struct inode *inode = mapping->host;
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct folio *folio;
	unsigned off = pos & (HFS_BLOCK_SIZE - 1);
	int ret;

	if (sb_rdonly(sb) || sbi->aborted)
		return -EROFS;
	if (sbi->free_blocks < HFS_RESERVE_BLOCKS)
		return -ENOSPC;
	ret = hfs_inline_to_plain(inode);
	if (ret)
		return ret;
retry:
	folio = __filemap_get_folio(mapping, pos >> HFS_BLOCK_SHIFT, FGP_WRITEBEGIN,
				    mapping_gfp_mask(mapping));
	if (IS_ERR(folio))
		return PTR_ERR(folio);
	if (!folio_test_uptodate(folio) && !(off == 0 && len == HFS_BLOCK_SIZE)) {
		if (folio_pos(folio) >= i_size_read(inode)) {
			folio_zero_range(folio, 0, HFS_BLOCK_SIZE);	/* niente dati su disco */
			folio_mark_uptodate(folio);
		} else {
			ret = hfs_read_folio(NULL, folio);	/* sblocca la pagina a lettura finita */
			if (ret) {
				folio_put(folio);
				return ret;
			}
			folio_wait_locked(folio);
			folio_lock(folio);
			if (folio->mapping != mapping) {
				folio_unlock(folio);
				folio_put(folio);
				goto retry;
			}
			if (!folio_test_uptodate(folio)) {
				folio_unlock(folio);
				folio_put(folio);
				return -EIO;
			}
		}
	}
	*foliop = folio;
	return 0;
}

static int hfs_write_end(const struct kiocb *iocb, struct address_space *mapping, loff_t pos,
			 unsigned len, unsigned copied, struct folio *folio, void *fsdata)
{
	struct inode *inode = mapping->host;
	unsigned off = pos & (HFS_BLOCK_SIZE - 1);

	if (!folio_test_uptodate(folio)) {
		if (copied < len) {
			copied = 0;
		} else if (off == 0 && len == HFS_BLOCK_SIZE) {
			folio_mark_uptodate(folio);
		}
	}
	if (copied) {
		folio_mark_dirty(folio);
		if (pos + copied > i_size_read(inode)) {
			i_size_write(inode, pos + copied);
			mark_inode_dirty(inode);
		}
	}
	folio_unlock(folio);
	folio_put(folio);
	return copied;
}

static void hfs_end_write_bio(struct bio *bio)
{
	struct folio *folio = bio_first_folio_all(bio);
	struct hfs_sb_info *sbi = bio->bi_private;

	if (bio->bi_status) {
		mapping_set_error(folio->mapping, -EIO);
		atomic_set(&sbi->io_error, 1);
	}
	folio_end_writeback(folio);
	bio_put(bio);
	if (atomic_dec_and_test(&sbi->inflight))
		wake_up_all(&sbi->bio_wq);
}

static int hfs_write_folio(struct folio *folio, struct writeback_control *wbc)
{
	struct inode *inode = folio->mapping->host;
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	loff_t pos = folio_pos(folio), isize = i_size_read(inode);
	struct bio *bio;
	void *addr;
	u64 newb;
	u32 crc;
	int ret;

	if (pos >= isize) {		/* troncata nel frattempo */
		folio_unlock(folio);
		return 0;
	}
	if (isize - pos < HFS_BLOCK_SIZE)
		folio_zero_segment(folio, isize - pos, HFS_BLOCK_SIZE);
	if (folio_buffers(folio))
		try_to_free_buffers(folio);	/* i buffer_head di lettura non servono piu' */
	addr = kmap_local_folio(folio, 0);
	crc = crc32c(~0u, addr, HFS_BLOCK_SIZE);
	kunmap_local(addr);

	ret = hfs_begin(sb);
	if (ret) {
		folio_redirty_for_writepage(wbc, folio);
		folio_unlock(folio);
		return ret;
	}
	newb = hfs_alloc_block(sb);
	if (!newb) {
		hfs_end(sb);
		folio_redirty_for_writepage(wbc, folio);
		folio_unlock(folio);
		return -ENOSPC;
	}
	ret = hfs_map_block(sb, inode, folio->index, newb, crc);
	if (!ret)
		ret = hfs_update_inode(inode);
	if (ret) {
		hfs_abort(sb, "mappatura blocco", ret);
		hfs_end(sb);
		folio_redirty_for_writepage(wbc, folio);
		folio_unlock(folio);
		return ret;
	}
	atomic_inc(&sbi->inflight);		/* il commit aspettera' questo bio */
	folio_start_writeback(folio);
	hfs_end(sb);
	folio_unlock(folio);

	bio = bio_alloc(sb->s_bdev, 1, REQ_OP_WRITE | REQ_SYNC, GFP_NOFS);
	bio->bi_iter.bi_sector = newb << (HFS_BLOCK_SHIFT - SECTOR_SHIFT);
	bio->bi_end_io = hfs_end_write_bio;
	bio->bi_private = sbi;
	bio_add_folio_nofail(bio, folio, HFS_BLOCK_SIZE, 0);
	submit_bio(bio);
	return 0;
}

static int hfs_writepages(struct address_space *mapping, struct writeback_control *wbc)
{
	struct folio *folio = NULL;
	int error = 0;

	while ((folio = writeback_iter(mapping, wbc, folio, &error)))
		error = hfs_write_folio(folio, wbc);
	return error;
}

const struct address_space_operations hfs_aops = {
	.read_folio	= hfs_read_folio,
	.readahead	= hfs_readahead,
	.writepages	= hfs_writepages,
	.dirty_folio	= filemap_dirty_folio,
	.write_begin	= hfs_write_begin,
	.write_end	= hfs_write_end,
	.bmap		= hfs_bmap,
};

const struct inode_operations hfs_file_iops = {
	.setattr	= hfs_setattr,
};

const struct file_operations hfs_file_fops = {
	.llseek		= generic_file_llseek,
	.read_iter	= generic_file_read_iter,
	.write_iter	= generic_file_write_iter,
	.mmap		= generic_file_mmap,
	.splice_read	= filemap_splice_read,
	.splice_write	= iter_file_splice_write,
	.fsync		= hfs_fsync,
};

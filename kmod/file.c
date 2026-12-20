// SPDX-License-Identifier: GPL-2.0
/* HyperFS: lettura dei file (page cache, estensioni PLAIN e INLINE). */
#include "hyperfs.h"
#include <linux/mpage.h>
#include <linux/highmem.h>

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
	hfs_cursor_init(&c, sb);
	ret = hfs_cursor_seek_le(&c, &want);
	if (ret == -ENOENT)
		return 0;			/* buco */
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
		/* altrimenti: buco dopo l'estensione */
	} else if (fe->kind != HFS_EXT_INLINE) {
		ret = -EUCLEAN;
	}
out:
	hfs_cursor_release(&c);
	return ret;
}

static int hfs_read_inline(struct folio *folio)
{
	struct inode *inode = folio->mapping->host;
	struct hfs_cursor c;
	struct hfs_key key, want = hfs_mkkey(inode->i_ino, HFS_FILE_EXTENT_ITEM, 0);
	const struct hfs_file_extent *fe;
	const void *data;
	u32 len;
	u64 n = 0;
	int ret;

	if (folio->index == 0) {
		hfs_cursor_init(&c, inode->i_sb);
		ret = hfs_cursor_seek_ge(&c, &want);
		if (!ret)
			ret = hfs_cursor_item(&c, &key, &data, &len);
		if (ret == -ENOENT || (!ret && hfs_key_cmp(&key, &want)))
			ret = -EUCLEAN;
		if (!ret) {
			fe = data;
			n = le64_to_cpu(fe->len);
			if (len < sizeof(*fe) || fe->kind != HFS_EXT_INLINE || len != sizeof(*fe) + n ||
			    n > HFS_MAX_INLINE || n > folio_size(folio))
				ret = -EUCLEAN;
			else
				memcpy_to_folio(folio, 0, (const char *)data + sizeof(*fe), n);
		}
		hfs_cursor_release(&c);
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
	if (HFS_I(folio->mapping->host)->leaf_type == HFS_LEAF_INLINE &&
	    S_ISREG(folio->mapping->host->i_mode))
		return hfs_read_inline(folio);
	if (S_ISLNK(folio->mapping->host->i_mode)) {
		folio_unlock(folio);
		return -EINVAL;
	}
	return block_read_full_folio(folio, hfs_get_block);
}

static void hfs_readahead(struct readahead_control *rac)
{
	struct inode *inode = rac->mapping->host;

	if (HFS_I(inode)->leaf_type == HFS_LEAF_INLINE)
		return;			/* le pagine arrivano da read_folio */
	mpage_readahead(rac, hfs_get_block);
}

static sector_t hfs_bmap(struct address_space *mapping, sector_t block)
{
	return generic_block_bmap(mapping, block, hfs_get_block);
}

const struct address_space_operations hfs_aops = {
	.read_folio	= hfs_read_folio,
	.readahead	= hfs_readahead,
	.bmap		= hfs_bmap,
};

const struct inode_operations hfs_file_iops = { };

const struct file_operations hfs_file_fops = {
	.llseek		= generic_file_llseek,
	.read_iter	= generic_file_read_iter,
	.mmap		= generic_file_readonly_mmap,
	.splice_read	= filemap_splice_read,
};

// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Metadati doppi su un solo disco (F29, bit incompatibile DUPMETA).
 *
 * Ogni nodo del B-tree (e la tabella snapshot) esiste in due copie identiche in blocchi lontani. Il puntatore a un
 * nodo e' un "bref": blocco primario nei 32 bit bassi, blocco della copia in quelli alti (0 = nessuna), quindi il formato
 * di nodi e superblocco non cambia e un volume ha al massimo 2^32 blocchi (16 TiB). In memoria la mappa primario->copia
 * si riempie leggendo i nodi (tutti si raggiungono dalla radice) e allocandoli. La copia e' scritta al commit, prima del
 * superblocco; una lettura che trova il primario rovinato usa la copia e la riscrive sopra il primario.
 */
#include <linux/buffer_head.h>
#include "hyperfs.h"

u64 hfs_node_ref(struct hfs_sb_info *sbi, u64 blk)
{
	void *v = sbi->dup ? xa_load(&sbi->mirrors, blk) : NULL;

	return HFS_BREF(blk, v ? xa_to_value(v) : 0);
}

void hfs_dup_note(struct hfs_sb_info *sbi, u64 bref)
{
	u64 m = HFS_BREF_MIRROR(bref);

	if (m)
		xa_store(&sbi->mirrors, HFS_BREF_BLK(bref), xa_mk_value(m), GFP_NOFS);
}

/* Blocco per un nodo (e, se il volume ha i metadati doppi, per la sua copia, lontana). 0 = spazio esaurito. */
u64 hfs_alloc_node(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u64 b = hfs_alloc_block(sb), m;

	if (!b || !sbi->dup)
		return b;
	m = hfs_alloc_block_far(sb, b + sbi->total_blocks / 2);
	if (!m || xa_is_err(xa_store(&sbi->mirrors, b, xa_mk_value(m), GFP_NOFS)) ||
	    xa_is_err(xa_store(&sbi->dup_new, b, xa_mk_value(1), GFP_NOFS))) {
		if (m)
			hfs_unalloc_run(sb, m, 1);
		hfs_unalloc_run(sb, b, 1);
		return 0;
	}
	return b;
}

/* Libera un nodo (primario e copia). La mappa resta: uno snapshot puo' ancora puntare al nodo. */
void hfs_free_node_block(struct super_block *sb, u64 blk)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	void *v;

	hfs_free_block(sb, blk);
	if (!sbi->dup)
		return;
	v = xa_load(&sbi->mirrors, blk);
	if (v)
		hfs_free_block(sb, xa_to_value(v));
	xa_erase(&sbi->dup_new, blk);
}

/* Al commit: scrive le copie dei nodi nuovi o modificati in questa generazione (poi sync_blockdev le porta su disco). */
int hfs_dup_flush(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	unsigned long blk;
	void *v;

	if (!sbi->dup)
		return 0;
	xa_for_each(&sbi->dup_new, blk, v) {
		void *m = xa_load(&sbi->mirrors, blk);
		struct buffer_head *bh, *mbh;

		if (!m)
			return -EUCLEAN;
		bh = sb_bread(sb, blk);
		mbh = sb_getblk(sb, xa_to_value(m));
		if (!bh || !mbh) {
			brelse(bh);
			brelse(mbh);
			return -EIO;
		}
		lock_buffer(mbh);
		memcpy(mbh->b_data, bh->b_data, HFS_BLOCK_SIZE);
		set_buffer_uptodate(mbh);
		unlock_buffer(mbh);
		mark_buffer_dirty(mbh);
		brelse(mbh);
		brelse(bh);
	}
	return 0;
}

/* Scrive subito 'data' su 'blk' (riparazione). */
int hfs_dup_rewrite(struct super_block *sb, u64 blk, const void *data)
{
	struct buffer_head *bh = sb_getblk(sb, blk);
	int ret = 0;

	if (!bh)
		return -ENOMEM;
	lock_buffer(bh);
	memcpy(bh->b_data, data, HFS_BLOCK_SIZE);
	set_buffer_uptodate(bh);
	unlock_buffer(bh);
	if (!sb_rdonly(sb)) {		/* in sola lettura si corregge solo la copia in memoria */
		mark_buffer_dirty(bh);
		ret = sync_dirty_buffer(bh);
	}
	brelse(bh);
	return ret;
}

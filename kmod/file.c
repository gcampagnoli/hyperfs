// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HyperFS: dati dei file.
 * Lettura: page cache + mappa a estensioni. Scrittura: i dati restano nella page cache; al
 * writeback ogni blocco sporco va SEMPRE in un blocco nuovo (copy-on-write), con il suo
 * checksum, e solo allora la mappa viene aggiornata nella transazione corrente.
 */
#include "hyperfs.h"
#include <linux/sort.h>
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
	if (len >= 1 && *(const u8 *)data == HFS_EXT_PACKED) {
		ret = 0;			/* nessun blocco fisico mappabile (FIBMAP): zero */
		goto out;
	}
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
	} else if (fe->kind != HFS_EXT_INLINE && fe->kind != HFS_EXT_PREALLOC) {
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

static void hfs_end_read_bio(struct bio *bio)
{
	struct folio *folio = bio_first_folio_all(bio);
	u32 want = (u32)(unsigned long)bio->bi_private;
	bool ok = !bio->bi_status;

	if (!ok) {
		pr_err_ratelimited("hyperfs: errore di lettura del blocco %llu\n",
				   (u64)bio->bi_iter.bi_sector >> (HFS_BLOCK_SHIFT - SECTOR_SHIFT));
	} else {
		void *addr = kmap_local_folio(folio, 0);
		u32 got = crc32c(~0u, addr, HFS_BLOCK_SIZE);

		kunmap_local(addr);
		if (got != want) {
			ok = false;
			pr_err_ratelimited("hyperfs: CHECKSUM DATI ERRATO inode %lu pagina %lu (atteso %08x, letto %08x)\n",
					   folio->mapping->host->i_ino, folio->index, want, got);
		}
	}
	folio_end_read(folio, ok);
	bio_put(bio);
}

/* Legge un blocco di dati verificandone il checksum. La pagina e' bloccata: la sblocca l'end_io. */
static int hfs_read_block_folio(struct inode *inode, struct folio *folio)
{
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct bio *bio;
	u64 phys;
	u32 crc;
	bool over;
	int ret;

again:
	down_read(&sbi->tree_lock);
	/* insieme alla ricerca: un ripristino a passi puo' finire fra le due, e un blocco della base passerebbe per un buco */
	over = HFS_I(inode)->hflags & HFS_INO_OVERLAY;
	ret = hfs_lookup_block(sb, inode->i_ino, folio->index, &phys, &crc);
	up_read(&sbi->tree_lock);
	if (ret == -ENOENT && over) {
		ret = hfs_packed_read_folio(inode, folio);	/* dalla base */
		if (ret == -EAGAIN)		/* ripristinato nel frattempo: ora e' mappato */
			goto again;
		return ret;
	}
	if (ret == -ENOENT) {			/* buco: zeri */
		folio_zero_range(folio, 0, HFS_BLOCK_SIZE);
		folio_mark_uptodate(folio);
		folio_unlock(folio);
		return 0;
	}
	if (ret) {
		folio_unlock(folio);
		return ret;
	}
	bio = bio_alloc(sb->s_bdev, 1, REQ_OP_READ, GFP_NOFS);
	bio->bi_iter.bi_sector = phys << (HFS_BLOCK_SHIFT - SECTOR_SHIFT);
	bio->bi_end_io = hfs_end_read_bio;
	bio->bi_private = (void *)(unsigned long)crc;
	bio_add_folio_nofail(bio, folio, HFS_BLOCK_SIZE, 0);
	hfs_stat_add(inode, ST_DISK_READS, 1);
	hfs_tele(inode, HFS_EV_READAHEAD, folio_pos(folio), folio_size(folio));
	submit_bio(bio);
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
	if (HFS_I(inode)->leaf_type == HFS_LEAF_PACKED) {
		int ret = hfs_packed_read_folio(inode, folio);

		if (ret != -EAGAIN)
			return ret;
	}
	return hfs_read_block_folio(inode, folio);
}

/*
 * Lettura a finestra (adaptive_window): un lookup per estensione e un bio per tratto contiguo; la finestra e' finita
 * quando e' finito l'ultimo bio, e il tempo va al regolatore.
 */
struct hfs_rwin {
	struct hfs_tuner *t;
	refcount_t left;
	u32 blocks;
	bool full;
};

struct hfs_rbio {
	struct hfs_rwin *w;		/* puo' mancare: niente misura */
	struct inode *inode;
	u32 crc[];
};

static void hfs_rwin_put(struct hfs_rwin *w)
{
	if (w && refcount_dec_and_test(&w->left)) {
		hfs_win_done(w->t, w->blocks, w->full);
		kfree(w);
	}
}

/* Dove finiscono i blocchi letti solo per unire due tratti vicini: nessuno ne guarda il contenuto. */
static struct page *hfs_gap_page;

int __init hfs_gap_init(void)
{
	hfs_gap_page = alloc_page(GFP_KERNEL);
	return hfs_gap_page ? 0 : -ENOMEM;
}

void hfs_gap_exit(void)
{
	__free_page(hfs_gap_page);
}

static void hfs_end_read_run(struct bio *bio)
{
	struct hfs_rbio *rb = bio->bi_private;
	struct folio_iter fi;
	u32 i = 0;

	bio_for_each_folio_all(fi, bio) {
		struct folio *folio = fi.folio;
		bool ok = !bio->bi_status;

		if (folio == page_folio(hfs_gap_page))
			continue;
		if (ok) {
			void *addr = kmap_local_folio(folio, 0);
			u32 got = crc32c(~0u, addr, HFS_BLOCK_SIZE);

			kunmap_local(addr);
			if (got != rb->crc[i]) {
				ok = false;
				pr_err_ratelimited("hyperfs: CHECKSUM DATI ERRATO inode %lu pagina %lu (atteso %08x, letto %08x)\n",
						   rb->inode->i_ino, folio->index, rb->crc[i], got);
			}
		} else {
			pr_err_ratelimited("hyperfs: errore di lettura, inode %lu pagina %lu\n", rb->inode->i_ino, folio->index);
		}
		folio_end_read(folio, ok);
		i++;
	}
	hfs_rwin_put(rb->w);
	kfree(rb);
	bio_put(bio);
}

/* Pagine non ancora prese: readahead_count() conta anche quella (folio) gia' presa per ultima. */
static u32 hfs_ra_left(struct readahead_control *rac)
{
	return readahead_count(rac) - readahead_batch_length(rac) / HFS_BLOCK_SIZE;
}

/*
 * Anticipo a tratti: una ricerca nell'albero per ogni tratto contiguo del file, poi i tratti della finestra si ordinano
 * per posizione su disco e quelli vicini si leggono con un bio solo. Dopo riscritture casuali un file ha i blocchi vecchi
 * separati da piccoli buchi e quelli nuovi contigui fra loro ma sparsi nel file: nell'ordine del file sarebbero decine
 * di richieste piccole per finestra. Con adaptive_window la quantita' la decide il regolatore; senza, quella del kernel.
 */
static bool read_runs = true;
module_param(read_runs, bool, 0644);
MODULE_PARM_DESC(read_runs, "anticipo di lettura a tratti contigui (predefinito: si)");

#define HFS_GAP_MAX	32u
static unsigned int read_gap = 4;
module_param(read_gap, uint, 0644);
MODULE_PARM_DESC(read_gap, "blocchi estranei che si leggono e scartano pur di unire due tratti (predefinito 4, 0 = no, massimo 32)");

struct hfs_rseg {
	u64 phys;
	u16 off, len;		/* posizione in fv[] e crc[] */
};

static int hfs_rseg_cmp(const void *a, const void *b)
{
	const struct hfs_rseg *x = a, *y = b;

	return x->phys < y->phys ? -1 : x->phys > y->phys;
}

/* Un bio per i tratti seg[0..n), in ordine di posizione e separati al piu' da buchi piccoli. */
static void hfs_submit_segs(struct inode *inode, const struct hfs_rseg *seg, u32 n, u32 vecs, u32 blocks,
			    struct folio **fv, const u32 *crc, struct hfs_rwin *w)
{
	struct hfs_rbio *rb = kmalloc(struct_size(rb, crc, blocks), GFP_NOFS);
	u64 pos = seg[0].phys;
	struct bio *bio;
	u32 i, k, c = 0;

	if (!rb) {		/* le pagine le rilegge read_folio */
		for (i = 0; i < n; i++)
			for (k = 0; k < seg[i].len; k++)
				folio_unlock(fv[seg[i].off + k]);
		return;
	}
	rb->w = w;
	rb->inode = inode;
	bio = bio_alloc(inode->i_sb->s_bdev, vecs, REQ_OP_READ | REQ_RAHEAD, GFP_NOFS);
	bio->bi_iter.bi_sector = pos << (HFS_BLOCK_SHIFT - SECTOR_SHIFT);
	bio->bi_end_io = hfs_end_read_run;
	bio->bi_private = rb;
	for (i = 0; i < n; i++) {
		for (; pos < seg[i].phys; pos++)
			__bio_add_page(bio, hfs_gap_page, HFS_BLOCK_SIZE, 0);
		for (k = 0; k < seg[i].len; k++, pos++) {
			bio_add_folio_nofail(bio, fv[seg[i].off + k], HFS_BLOCK_SIZE, 0);
			rb->crc[c++] = crc[seg[i].off + k];
		}
	}
	if (w)
		refcount_inc(&w->left);
	hfs_stat_add(inode, ST_DISK_READS, blocks);
	for (i = 0; i < n; i++)		/* un evento per pagina, come nella lettura blocco per blocco */
		for (k = 0; k < seg[i].len; k++)
			hfs_tele(inode, HFS_EV_READAHEAD, folio_pos(fv[seg[i].off + k]), HFS_BLOCK_SIZE);
	submit_bio(bio);
}

static void hfs_readahead_runs(struct inode *inode, struct readahead_control *rac)
{
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	bool tune = READ_ONCE(hfs_adaptive_window);
	u32 win = tune ? hfs_win_blocks(&sbi->rd_win) : BIO_MAX_VECS;
	u32 gap = min(READ_ONCE(read_gap), HFS_GAP_MAX);
	struct hfs_rseg *seg;
	struct folio **fv;
	struct blk_plug plug;
	u32 *crc;

	/* la finestra di anticipo del kernel: dal prossimo giro chiede al piu' 'win' blocchi */
	if (tune && rac->ra)
		rac->ra->ra_pages = win;
	else if (!tune && rac->ra && sbi->media == HFS_MEDIA_HDD && rac->ra->ra_pages < HFS_HDD_RA_PAGES)
		rac->ra->ra_pages = HFS_HDD_RA_PAGES;	/* su disco rotante conviene leggere a finestre grandi */
	fv = kmalloc_array(BIO_MAX_VECS, sizeof(*fv), GFP_NOFS);
	crc = kmalloc_array(BIO_MAX_VECS, sizeof(*crc), GFP_NOFS);
	seg = kmalloc_array(BIO_MAX_VECS, sizeof(*seg), GFP_NOFS);
	if (!fv || !crc || !seg)
		goto out;		/* le pagine non prese le rilegge read_folio */
	blk_start_plug(&plug);
	while (hfs_ra_left(rac)) {
		u32 take = min_t(u32, win, hfs_ra_left(rac)), done = 0;
		struct hfs_rwin *w = tune ? kmalloc(sizeof(*w), GFP_NOFS) : NULL;

		if (w) {
			w->t = &sbi->rd_win;
			w->blocks = take;
			w->full = take == win;
			refcount_set(&w->left, 1);
			hfs_win_start(w->t);
		}
		while (done < take) {
			u32 n = min_t(u32, take - done, BIO_MAX_VECS), at = 0, nseg = 0, i, j;
			u64 first = readahead_index(rac) + readahead_batch_length(rac) / HFS_BLOCK_SIZE;

			while (at < n) {
				u32 run = 0, got;
				u64 phys;
				int ret;

				down_read(&sbi->tree_lock);
				ret = hfs_lookup_run(sb, inode->i_ino, first + at, n - at, &phys, crc + at, &run);
				up_read(&sbi->tree_lock);
				got = ret ? 1 : run;
				for (i = 0; i < got; i++)
					fv[at + i] = readahead_folio(rac);
				if (ret == -ENOENT) {		/* buco: zeri */
					folio_zero_range(fv[at], 0, HFS_BLOCK_SIZE);
					folio_mark_uptodate(fv[at]);
					folio_unlock(fv[at]);
				} else if (ret) {
					folio_unlock(fv[at]);
				} else {
					seg[nseg++] = (struct hfs_rseg){ .phys = phys, .off = at, .len = got };
				}
				at += got;
			}
			done += n;
			sort(seg, nseg, sizeof(*seg), hfs_rseg_cmp, NULL);
			for (i = 0; i < nseg; i = j) {
				u32 vecs = seg[i].len, blocks = seg[i].len;
				u64 end = seg[i].phys + seg[i].len;

				for (j = i + 1; j < nseg && seg[j].phys >= end && seg[j].phys - end <= gap; j++) {
					u32 more = seg[j].phys - end + seg[j].len;

					if (vecs + more > BIO_MAX_VECS)
						break;
					vecs += more;
					blocks += seg[j].len;
					end = seg[j].phys + seg[j].len;
				}
				hfs_submit_segs(inode, seg + i, j - i, vecs, blocks, fv, crc, w);
			}
		}
		hfs_rwin_put(w);
	}
	blk_finish_plug(&plug);
out:
	kfree(seg);
	kfree(crc);
	kfree(fv);
}

static void hfs_readahead(struct readahead_control *rac)
{
	struct inode *inode = rac->mapping->host;
	struct folio *folio;

	if (HFS_I(inode)->leaf_type == HFS_LEAF_INLINE)
		return;
	if (HFS_I(inode)->leaf_type == HFS_LEAF_PACKED) {
		if (HFS_SB(inode->i_sb)->media == HFS_MEDIA_HDD && rac->ra->ra_pages < HFS_HDD_RA_PAGES)
			rac->ra->ra_pages = HFS_HDD_RA_PAGES;
		hfs_packed_readahead(inode, rac);
		return;
	}
	struct blk_plug plug;

	if ((READ_ONCE(read_runs) || READ_ONCE(hfs_adaptive_window)) && !(HFS_I(inode)->hflags & HFS_INO_OVERLAY)) {
		hfs_readahead_runs(inode, rac);
		return;
	}
	if (HFS_SB(inode->i_sb)->media == HFS_MEDIA_HDD && rac->ra->ra_pages < HFS_HDD_RA_PAGES)
		rac->ra->ra_pages = HFS_HDD_RA_PAGES;	/* su disco rotante conviene leggere a finestre grandi */
	blk_start_plug(&plug);			/* i blocchi contigui diventano una sola richiesta */
	while ((folio = readahead_folio(rac)))
		hfs_read_block_folio(inode, folio);
	blk_finish_plug(&plug);
}

static sector_t hfs_bmap(struct address_space *mapping, sector_t block)
{
	return generic_block_bmap(mapping, block, hfs_get_block);
}

/* ------------------------------------------------------------------ scrittura */
/* La pagina lblk ha gia' un blocco preallocato da fallocate? Non va prenotato nulla. */
bool hfs_has_prealloc(struct inode *inode, u64 lblk)
{
	struct hfs_sb_info *sbi = HFS_SB(inode->i_sb);
	bool ret;

	if (!(READ_ONCE(HFS_I(inode)->hflags) & HFS_INO_PREALLOC))
		return false;
	down_read(&sbi->tree_lock);
	ret = hfs_prealloc_phys(inode->i_sb, inode->i_ino, lblk) != 0;
	up_read(&sbi->tree_lock);
	return ret;
}

static int __hfs_write_begin(const struct kiocb *iocb, struct address_space *mapping, loff_t pos,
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
	if (hfs_avail_blocks(sbi) < HFS_RESERVE_BLOCKS && !hfs_has_prealloc(inode, pos >> HFS_BLOCK_SHIFT) &&
	    !(hfs_reclaim_drain(sbi) && !hfs_commit(sb) && hfs_avail_blocks(sbi) >= HFS_RESERVE_BLOCKS))
		return -ENOSPC;
	ret = hfs_pack_discard_stage(inode);	/* una scrittura invalida l'archiviazione a campate in corso */
	if (ret)
		return ret;
	if (HFS_I(inode)->leaf_type == HFS_LEAF_PACKED) {	/* ogni foglia supporta ogni operazione: si scrive sopra la base */
		ret = hfs_packed_to_overlay(inode);
		if (ret)
			return ret;
	}
	ret = hfs_quota_grow(inode, pos + len);	/* prima di tutto: oltre il limite la write fallisce con EDQUOT */
	if (ret)
		return ret;
	ret = hfs_inline_to_plain(inode);
	if (ret) {
		hfs_quota_sync(inode);
		return ret;
	}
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
	ret = hfs_resv_folio(folio, false);		/* il blocco della scrittura e' prenotato ora, non al writeback */
	if (ret) {
		folio_unlock(folio);
		folio_put(folio);
		return ret;
	}
	*foliop = folio;
	return 0;
}

static int hfs_write_begin(const struct kiocb *iocb, struct address_space *mapping, loff_t pos,
			   unsigned len, struct folio **foliop, void **fsdata)
{
	int ret = __hfs_write_begin(iocb, mapping, pos, len, foliop, fsdata);

	if (ret)
		hfs_quota_sync(mapping->host);	/* l'addebito anticipato torna indietro */
	return ret;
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
	if (!copied && !folio_test_dirty(folio))
		hfs_resv_release(folio);		/* niente da scrivere: la prenotazione non serve */
	if (copied) {
		folio_mark_dirty(folio);
		if (pos + copied > i_size_read(inode)) {
			i_size_write(inode, pos + copied);
			mark_inode_dirty(inode);
		}
	}
	hfs_quota_sync(inode);		/* cio' che non e' stato scritto non resta addebitato */
	folio_unlock(folio);
	folio_put(folio);
	return copied;
}

static void hfs_end_write_bio(struct bio *bio)
{
	struct folio *folio = bio_first_folio_all(bio);
	struct hfs_io *io = bio->bi_private;
	struct hfs_sb_info *sbi = HFS_SB(folio->mapping->host->i_sb);

	if (bio->bi_status) {
		mapping_set_error(folio->mapping, -EIO);
		atomic_set(&sbi->io_error, 1);
	}
	folio_end_writeback(folio);
	bio_put(bio);
	if (atomic_dec_and_test(&io->inflight))
		wake_up_all(&io->wq);
	hfs_io_put(io);
}

/*
 * Alloca un blocco nuovo per la pagina bloccata, aggiorna mappa e inode nella transazione e invia la
 * scrittura. Se 'convert' e' vero elimina anche l'elemento inline dello stesso file nella stessa
 * transazione (conversione inline -> normale senza finestre). Sblocca sempre la pagina.
 */
static int hfs_write_folio_core(struct folio *folio, struct writeback_control *wbc, bool convert)
{
	struct inode *inode = folio->mapping->host;
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	loff_t pos = folio_pos(folio), isize = i_size_read(inode);
	struct hfs_io *io;
	struct bio *bio;
	void *addr;
	u64 newb;
	u32 crc;
	int ret;

	if (pos >= isize && !convert) {		/* troncata nel frattempo */
		hfs_resv_release(folio);
		folio_unlock(folio);
		return 0;
	}
	if (isize - pos < HFS_BLOCK_SIZE)
		folio_zero_segment(folio, max_t(loff_t, isize - pos, 0), HFS_BLOCK_SIZE);
	if (folio_buffers(folio))
		try_to_free_buffers(folio);
	addr = kmap_local_folio(folio, 0);
	crc = crc32c(~0u, addr, HFS_BLOCK_SIZE);
	kunmap_local(addr);

	/* prenotata, o diretta in un blocco preallocato: puo' usare la riserva */
	ret = folio_test_checked(folio) || (HFS_I(inode)->hflags & HFS_INO_PREALLOC) ? hfs_begin_wb(sb) : hfs_begin(sb);
	if (ret)
		goto redirty;
	if (HFS_I(inode)->leaf_type == HFS_LEAF_PACKED) {	/* non deve succedere (invalidate_lock): sotto tree_lock */
		pr_crit_ratelimited("hyperfs: pagina sporca su file archiviato, inode %lu blocco %lu\n",
				    inode->i_ino, (unsigned long)folio->index);
		hfs_end(sb);
		hfs_resv_release(folio);
		folio_unlock(folio);
		return -EUCLEAN;
	}
	if (convert && HFS_I(inode)->leaf_type == HFS_LEAF_INLINE) {
		struct hfs_key k = hfs_mkkey(inode->i_ino, HFS_FILE_EXTENT_ITEM, 0);

		ret = hfs_item_delete(sb, &k);
		if (ret) {
			hfs_abort(sb, "conversione inline", ret);
			hfs_end(sb);
			goto redirty;
		}
		HFS_I(inode)->leaf_type = HFS_LEAF_PLAIN;
	}
	newb = 0;
	if (HFS_I(inode)->hflags & HFS_INO_PREALLOC)
		newb = hfs_prealloc_phys(sb, inode->i_ino, folio->index);
	if (!newb)
		newb = hfs_alloc_block(sb);
	if (!newb) {
		hfs_end(sb);
		ret = -ENOSPC;
		goto redirty;
	}
	ret = hfs_map_block(sb, inode, folio->index, newb, crc);
	if (!ret)
		ret = hfs_update_inode(inode);
	if (ret) {
		pr_crit("hyperfs: mappatura blocco: inode %lu, tipo foglia %u, blocco logico %lu, errore %d\n",
			inode->i_ino, HFS_I(inode)->leaf_type, (unsigned long)folio->index, ret);
		hfs_abort(sb, "mappatura blocco", ret);
		hfs_end(sb);
		goto redirty;
	}
	hfs_resv_release(folio);		/* il blocco e' stato allocato davvero: la prenotazione finisce */
	io = sbi->io;
	refcount_inc(&io->ref);
	atomic_inc(&io->inflight);		/* il commit aspettera' questo bio */
	folio_start_writeback(folio);
	hfs_end(sb);
	folio_unlock(folio);

	bio = bio_alloc(sb->s_bdev, 1, REQ_OP_WRITE | (wbc ? wbc_to_write_flags(wbc) : REQ_SYNC), GFP_NOFS);
	bio->bi_iter.bi_sector = newb << (HFS_BLOCK_SHIFT - SECTOR_SHIFT);
	bio->bi_end_io = hfs_end_write_bio;
	bio->bi_private = io;
	bio_add_folio_nofail(bio, folio, HFS_BLOCK_SIZE, 0);
	submit_bio(bio);
	return 0;
redirty:
	if (wbc)
		folio_redirty_for_writepage(wbc, folio);
	folio_unlock(folio);
	return ret;
}

static int hfs_write_folio(struct folio *folio, struct writeback_control *wbc)
{
	return hfs_write_folio_core(folio, wbc, false);
}

/* Converte un file inline in normale: la pagina 0 (bloccata) viene scritta subito. */
int hfs_convert_inline_folio(struct inode *inode, struct folio *folio)
{
	return hfs_write_folio_core(folio, NULL, true);
}

static void hfs_invalidate_folio(struct folio *folio, size_t offset, size_t len)
{
	if (offset == 0 && len == folio_size(folio))
		hfs_resv_release(folio);	/* pagina sporca eliminata (truncate): la prenotazione torna libera */
}

static bool hfs_release_folio(struct folio *folio, gfp_t gfp)
{
	if (folio_test_writeback(folio))
		return false;
	hfs_resv_release(folio);		/* pagina pulita che il kernel sta liberando */
	return folio_buffers(folio) ? try_to_free_buffers(folio) : true;
}

/*
 * Writeback a lotti (parametro wb_batch, spento di default): fino a wb_batch pagine di un file PLAIN entrano in una sola
 * transazione, con una sola scrittura dell'inode e una per estensione. Vale solo con spazio abbondante; altrimenti, e
 * per ogni caso particolare, si passa dal percorso di sempre, una pagina alla volta.
 */
#define HFS_WB_MAX	256u
#define HFS_WB_MARGIN	4096u		/* blocchi disponibili minimi per lavorare a lotti */
static unsigned int wb_batch = HFS_WB_MAX;
module_param(wb_batch, uint, 0644);
MODULE_PARM_DESC(wb_batch, "pagine per transazione nel writeback, 0 = una alla volta, massimo 256 (predefinito)");

struct hfs_wb {
	unsigned int n, cap;
	unsigned int limit;		/* pagine di questo lotto (la finestra corrente, o wb_batch) */
	bool window;			/* finestra adattiva: run contigue e misura del tempo */
	u64 *phys;
	u32 *crc;
	struct folio *folio[];
};

static struct hfs_wb *hfs_wb_alloc(unsigned int cap, bool window)
{
	struct hfs_wb *b = kvmalloc(struct_size(b, folio, cap) + cap * (sizeof(u64) + sizeof(u32)), GFP_NOFS | __GFP_NOWARN);

	if (!b)
		return NULL;
	b->n = 0;
	b->cap = cap;
	b->window = window;
	b->phys = (u64 *)&b->folio[cap];
	b->crc = (u32 *)&b->phys[cap];
	return b;
}

/* Una finestra di scrittura in volo. */
struct hfs_wwin {
	struct hfs_tuner *t;
	refcount_t left;
	u32 blocks;
	bool full;
};

struct hfs_wbio {
	struct hfs_io *io;
	struct hfs_wwin *w;
};

static void hfs_wwin_put(struct hfs_wwin *w)
{
	if (w && refcount_dec_and_test(&w->left)) {
		hfs_win_done(w->t, w->blocks, w->full);
		kfree(w);
	}
}

static void hfs_end_write_run(struct bio *bio)
{
	struct hfs_wbio *wb = bio->bi_private;
	struct hfs_io *io = wb->io;
	struct folio_iter fi;
	int done = 0;

	bio_for_each_folio_all(fi, bio) {
		if (bio->bi_status) {
			mapping_set_error(fi.folio->mapping, -EIO);
			atomic_set(&HFS_SB(fi.folio->mapping->host->i_sb)->io_error, 1);
		}
		folio_end_writeback(fi.folio);
		done++;
	}
	hfs_wwin_put(wb->w);
	kfree(wb);
	bio_put(bio);
	if (atomic_sub_and_test(done, &io->inflight))
		wake_up_all(&io->wq);
	while (done--)
		hfs_io_put(io);
}

/*
 * Alloca i blocchi del lotto a finestre contigue di 2^n: se una finestra intera non sta in nessun buco libero si dimezza
 * (... 16, 8, 4, 2, 1). 0, oppure -ENOSPC senza aver allocato nulla.
 */
static int hfs_alloc_windows(struct super_block *sb, u64 *phys, u32 n, u32 win)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u32 off = 0, i;

	while (off < n) {
		u32 want = rounddown_pow_of_two(min(win, n - off)), k = min(want, sbi->wr_fit), got = 0;
		u64 start = 0;

		while (k && !(start = hfs_alloc_run(sb, k, k, &got)))
			k >>= 1;
		if (!start) {
			while (off--)
				hfs_free_block(sb, phys[off]);
			return -ENOSPC;
		}
		if (k < want) {
			if (k < sbi->wr_fit)
				pr_info("hyperfs: finestra di scrittura ridotta da %u a %u blocchi (spazio contiguo)\n", want, k);
			sbi->wr_fit = k;
		}
		for (i = 0; i < got; i++)
			phys[off + i] = start + i;
		off += got;
	}
	return 0;
}

/* Invia il lotto gia' mappato: un bio per tratto contiguo (file e disco); la finestra finisce con l'ultimo bio. */
static void hfs_wb_submit(struct super_block *sb, struct hfs_wb *b, struct writeback_control *wbc, u32 n,
			  struct hfs_wwin *w)
{
	struct hfs_io *io = HFS_SB(sb)->io;
	u32 i, j, k;

	for (i = 0; i < n; i = j) {
		struct hfs_wbio *wb = kmalloc(sizeof(*wb), GFP_NOFS | __GFP_NOFAIL);
		struct bio *bio;

		for (j = i + 1; j < n && j - i < BIO_MAX_VECS && b->folio[j]->index == b->folio[j - 1]->index + 1 &&
		     b->phys[j] == b->phys[j - 1] + 1; j++)
			;
		wb->io = io;
		wb->w = w;
		bio = bio_alloc(sb->s_bdev, j - i, REQ_OP_WRITE | wbc_to_write_flags(wbc), GFP_NOFS);
		bio->bi_iter.bi_sector = b->phys[i] << (HFS_BLOCK_SHIFT - SECTOR_SHIFT);
		bio->bi_end_io = hfs_end_write_run;
		bio->bi_private = wb;
		for (k = i; k < j; k++) {
			folio_unlock(b->folio[k]);
			bio_add_folio_nofail(bio, b->folio[k], HFS_BLOCK_SIZE, 0);
		}
		if (w)
			refcount_inc(&w->left);
		submit_bio(bio);
	}
	hfs_wwin_put(w);
}

static int hfs_wb_one_by_one(struct hfs_wb *b, struct writeback_control *wbc)
{
	unsigned int i;
	int ret = 0, r;

	for (i = 0; i < b->n; i++) {
		r = hfs_write_folio(b->folio[i], wbc);
		if (r && !ret)
			ret = r;
	}
	b->n = 0;
	return ret;
}

static void hfs_wb_redirty(struct hfs_wb *b, struct writeback_control *wbc)
{
	unsigned int i;

	for (i = 0; i < b->n; i++) {
		folio_redirty_for_writepage(wbc, b->folio[i]);
		folio_unlock(b->folio[i]);
	}
	b->n = 0;
}

/* Le pagine del lotto sono bloccate, in ordine crescente. Al ritorno sono tutte sbloccate. */
static int hfs_wb_flush(struct inode *inode, struct hfs_wb *b, struct writeback_control *wbc)
{
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	loff_t isize = i_size_read(inode);
	bool reserved = true;
	unsigned int i, j, n = 0;
	u64 margin = b->window ? HFS_RESERVE_BLOCKS + 64 : HFS_WB_MARGIN;	/* a finestre si va fin quasi al pieno */
	u32 win = b->window ? b->limit : 0;
	struct hfs_wwin *w = NULL;
	struct hfs_io *io;
	int ret;

	for (i = 0; i < b->n; i++) {
		struct folio *folio = b->folio[i];
		loff_t pos = folio_pos(folio);
		void *addr;

		if (pos >= isize) {			/* troncata nel frattempo */
			hfs_resv_release(folio);
			folio_unlock(folio);
			continue;
		}
		if (isize - pos < HFS_BLOCK_SIZE)
			folio_zero_segment(folio, isize - pos, HFS_BLOCK_SIZE);
		if (folio_buffers(folio))
			try_to_free_buffers(folio);
		addr = kmap_local_folio(folio, 0);
		b->crc[n] = crc32c(~0u, addr, HFS_BLOCK_SIZE);
		kunmap_local(addr);
		reserved &= folio_test_checked(folio);
		b->folio[n++] = folio;
	}
	b->n = n;
	if (!n)
		return 0;
	if (hfs_avail_blocks(sbi) < margin)
		return hfs_wb_one_by_one(b, wbc);
	/* il tempo di una finestra comprende transazione e allocazione, non solo il disco */
	if (b->window && (w = kmalloc(sizeof(*w), GFP_NOFS))) {
		w->t = &sbi->wr_win;
		w->blocks = n;
		w->full = n == win;
		refcount_set(&w->left, 1);
		hfs_win_start(w->t);
	}
	ret = reserved ? hfs_begin_wb(sb) : hfs_begin(sb);
	if (ret) {
		hfs_wb_redirty(b, wbc);
		goto drop;
	}
	if (HFS_I(inode)->leaf_type != HFS_LEAF_PLAIN || hfs_avail_blocks(sbi) < margin)
		goto fallback;
	if (b->window) {
		if (hfs_alloc_windows(sb, b->phys, n, win))
			goto fallback;
	}
	for (i = 0; !b->window && i < n; i++) {
		b->phys[i] = hfs_alloc_block(sb);
		if (!b->phys[i]) {
			while (i--)
				hfs_free_block(sb, b->phys[i]);
			goto fallback;
		}
	}
	for (i = 0; i < n; i = j) {		/* tratti consecutivi sia nel file sia sul disco */
		for (j = i + 1; j < n && b->folio[j]->index == b->folio[j - 1]->index + 1 &&
		     b->phys[j] == b->phys[j - 1] + 1; j++)
			;
		ret = hfs_map_blocks(sb, inode, b->folio[i]->index, b->phys[i], j - i, &b->crc[i]);
		if (ret)
			goto abort;
	}
	ret = hfs_update_inode(inode);
	if (ret)
		goto abort;
	io = sbi->io;
	for (i = 0; i < n; i++) {
		hfs_resv_release(b->folio[i]);
		refcount_inc(&io->ref);
		atomic_inc(&io->inflight);		/* il commit aspettera' questo bio */
		folio_start_writeback(b->folio[i]);
	}
	hfs_end(sb);
	if (b->window) {
		hfs_wb_submit(sb, b, wbc, n, w);
		b->n = 0;
		return 0;
	}
	for (i = 0; i < n; i++) {
		struct bio *bio;

		folio_unlock(b->folio[i]);
		bio = bio_alloc(sb->s_bdev, 1, REQ_OP_WRITE | wbc_to_write_flags(wbc), GFP_NOFS);
		bio->bi_iter.bi_sector = b->phys[i] << (HFS_BLOCK_SHIFT - SECTOR_SHIFT);
		bio->bi_end_io = hfs_end_write_bio;
		bio->bi_private = io;
		bio_add_folio_nofail(bio, b->folio[i], HFS_BLOCK_SIZE, 0);
		submit_bio(bio);
	}
	b->n = 0;
	return 0;
fallback:
	hfs_end(sb);
	if (w) {			/* niente finestra: non entra nella misura */
		w->blocks = 0;
		w->full = false;
		hfs_wwin_put(w);
	}
	return hfs_wb_one_by_one(b, wbc);
abort:
	pr_crit("hyperfs: mappatura a lotti: inode %lu, errore %d\n", inode->i_ino, ret);
	hfs_abort(sb, "mappatura blocco", ret);
	hfs_end(sb);
	hfs_wb_redirty(b, wbc);
drop:
	if (w) {
		w->blocks = 0;
		w->full = false;
		hfs_wwin_put(w);
	}
	return ret;
}

static int hfs_writepages(struct address_space *mapping, struct writeback_control *wbc)
{
	struct folio *folio = NULL;
	int error = 0;

	struct blk_plug plug;

	struct inode *inode = mapping->host;
	bool window = READ_ONCE(hfs_adaptive_window);
	unsigned int batch = window ? 1u << HFS_WIN_MAX_LOG : min(READ_ONCE(wb_batch), HFS_WB_MAX);
	struct hfs_wb *b = NULL;

	hfs_lc_before_writeback(inode->i_sb, inode->i_ino);
	/* con blocchi preallocati si scrive una pagina alla volta: vanno cercati uno per uno */
	if ((window || batch > 1) && HFS_I(inode)->leaf_type == HFS_LEAF_PLAIN && !(HFS_I(inode)->hflags & HFS_INO_PREALLOC))
		b = hfs_wb_alloc(batch, window);		/* senza memoria: una pagina alla volta */

	blk_start_plug(&plug);			/* i blocchi allocati di seguito si fondono in poche scritture grandi */
	while ((folio = writeback_iter(mapping, wbc, folio, &error))) {
		if (!b) {
			error = hfs_write_folio(folio, wbc);
			continue;
		}
		if (!b->n)			/* il regolatore puo' cambiare finestra durante una stessa chiamata */
			b->limit = window ? hfs_win_blocks(&HFS_SB(inode->i_sb)->wr_win) : batch;
		b->folio[b->n++] = folio;	/* resta bloccata: l'iteratore procede per indici crescenti */
		if (b->n == b->limit)
			error = hfs_wb_flush(inode, b, wbc);
	}
	if (b && b->n) {
		int ret = hfs_wb_flush(inode, b, wbc);

		if (!error)
			error = ret;
	}
	blk_finish_plug(&plug);
	kvfree(b);
	return error;
}

const struct address_space_operations hfs_aops = {
	.read_folio	= hfs_read_folio,
	.readahead	= hfs_readahead,
	.writepages	= hfs_writepages,
	.dirty_folio	= filemap_dirty_folio,
	.invalidate_folio = hfs_invalidate_folio,
	.release_folio	= hfs_release_folio,
	.write_begin	= hfs_write_begin,
	.write_end	= hfs_write_end,
	.bmap		= hfs_bmap,
	.migrate_folio	= filemap_migrate_folio,	/* senza, kcompactd usa il ripiego e il kernel 6.18 avvisa */
};

const struct inode_operations hfs_file_iops = {
	.setattr	= hfs_setattr,
	.listxattr	= hfs_listxattr,
	.get_inode_acl	= hfs_get_inode_acl,
	.set_acl	= hfs_set_acl,
};

static int hfs_file_open(struct inode *inode, struct file *file)
{
	struct hfs_inode_info *hi = HFS_I(inode);
	bool exec = (file->f_mode & FMODE_EXEC) || (file->f_flags & __FMODE_EXEC);

	file->f_mode |= FMODE_CAN_ODIRECT;
	atomic_inc(&hi->opens);
	hfs_stat_add(inode, ST_OPENS, 1);
	if (exec)
		hfs_stat_add(inode, ST_EXECS, 1);
	hfs_stats_touch(inode, false);
	hfs_tele(inode, exec ? HFS_EV_OPEN_EXEC : HFS_EV_OPEN, 0, 0);
	return 0;
}

static int hfs_file_release(struct inode *inode, struct file *file)
{
	atomic_dec(&HFS_I(inode)->opens);
	hfs_tele(inode, HFS_EV_CLOSE, 0, 0);
	return 0;
}

static ssize_t hfs_file_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	loff_t pos = iocb->ki_pos;
	ssize_t ret = iocb->ki_flags & IOCB_DIRECT ? hfs_dio_read(iocb, to) : generic_file_read_iter(iocb, to);

	if (ret > 0) {
		hfs_stat_add(inode, ST_READS, 1);
		hfs_stat_add(inode, ST_BYTES_R, ret);
		hfs_stats_touch(inode, false);
		hfs_tele(inode, HFS_EV_READ, pos, ret);
	}
	return ret;
}

static ssize_t hfs_file_splice_read(struct file *file, loff_t *ppos, struct pipe_inode_info *pipe, size_t len, unsigned int flags)
{
	struct inode *inode = file_inode(file);
	loff_t pos = *ppos;
	ssize_t ret = filemap_splice_read(file, ppos, pipe, len, flags);

	if (ret > 0) {
		hfs_stat_add(inode, ST_READS, 1);
		hfs_stat_add(inode, ST_BYTES_R, ret);
		hfs_stats_touch(inode, false);
		hfs_tele(inode, HFS_EV_READ, pos, ret);
	}
	return ret;
}

static ssize_t hfs_file_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	loff_t pos = iocb->ki_pos;
	ssize_t ret = iocb->ki_flags & IOCB_DIRECT ? hfs_dio_write(iocb, from) : generic_file_write_iter(iocb, from);

	if (ret > 0) {
		hfs_stat_add(inode, ST_WRITES, 1);
		hfs_stat_add(inode, ST_BYTES_W, ret);
		hfs_stats_touch(inode, true);
		hfs_tele(inode, HFS_EV_WRITE, iocb->ki_flags & IOCB_APPEND ? i_size_read(inode) - ret : pos, ret);
	}
	return ret;
}

/*
 * Prima scrittura su una pagina mappata. invalidate_lock condiviso: finche' la pagina non e' segnata sporca nessuna
 * conversione di foglia (archiviazione PACKED, SWAP_LEAF) puo' partire, e quelle in corso si aspettano. write() non ne
 * ha bisogno: e' gia' esclusa da inode_lock.
 */
static vm_fault_t hfs_page_mkwrite(struct vm_fault *vmf)
{
	struct inode *inode = file_inode(vmf->vma->vm_file);
	struct address_space *mapping = inode->i_mapping;
	struct folio *folio = page_folio(vmf->page);
	vm_fault_t ret = VM_FAULT_SIGBUS;

	sb_start_pagefault(inode->i_sb);
	file_update_time(vmf->vma->vm_file);
	filemap_invalidate_lock_shared(mapping);
	if (HFS_I(inode)->leaf_type == HFS_LEAF_PACKED && hfs_packed_to_overlay(inode))
		goto out;
	if (hfs_pack_discard_stage(inode))
		goto out;
	folio_lock(folio);
	if (folio->mapping != mapping) {		/* troncata nel frattempo */
		folio_unlock(folio);
		ret = VM_FAULT_NOPAGE;
		goto out;
	}
	if (hfs_resv_folio(folio, false)) {
		folio_unlock(folio);
		goto out;				/* volume pieno: SIGBUS invece di dati che non si potranno scrivere */
	}
	folio_mark_dirty(folio);
	folio_wait_stable(folio);
	ret = VM_FAULT_LOCKED;
out:
	filemap_invalidate_unlock_shared(mapping);
	sb_end_pagefault(inode->i_sb);
	return ret;
}

static const struct vm_operations_struct hfs_file_vm_ops = {
	.fault		= filemap_fault,
	.map_pages	= filemap_map_pages,
	.page_mkwrite	= hfs_page_mkwrite,
};

static int hfs_file_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct inode *inode = file_inode(file);
	int ret = generic_file_mmap(file, vma);

	if (!ret)
		vma->vm_ops = &hfs_file_vm_ops;

	if (!ret && (vma->vm_flags & VM_EXEC)) {
		hfs_stat_add(inode, ST_EXECS, 1);
		hfs_stats_touch(inode, false);
		hfs_tele(inode, HFS_EV_MMAP_EXEC, (u64)vma->vm_pgoff << PAGE_SHIFT, vma->vm_end - vma->vm_start);
	}
	return ret;
}

const struct file_operations hfs_file_fops = {
	.llseek		= generic_file_llseek,
	.fallocate	= hfs_fallocate,
	.remap_file_range = hfs_remap_file_range,
	.open		= hfs_file_open,
	.release	= hfs_file_release,
	.read_iter	= hfs_file_read_iter,
	.write_iter	= hfs_file_write_iter,
	.mmap		= hfs_file_mmap,
	.splice_read	= hfs_file_splice_read,
	.splice_write	= iter_file_splice_write,
	.fsync		= hfs_fsync,
	.unlocked_ioctl	= hfs_ioctl,
	.compat_ioctl	= hfs_ioctl,
};

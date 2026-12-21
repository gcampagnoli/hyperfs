// SPDX-License-Identifier: GPL-2.0
/*
 * HyperFS: allocatore di blocchi, transazioni e commit.
 *
 * Modello: una sola transazione aperta alla volta. Ogni modifica copia i nodi (COW) in blocchi
 * liberi; i blocchi che smettono di servire restano "in uso" fino al commit (pending_map) cosi'
 * lo stato committato su disco non viene mai toccato. Il commit:
 *   1. attende i bio di dati in volo,
 *   2. scrive tutti i nodi sporchi e svuota la cache del disco,
 *   3. scrive il superblocco con la nuova radice (FUA), alternando i due slot per generazione,
 *   4. libera i blocchi in attesa.
 * La mappa dei blocchi usati non e' su disco: si ricostruisce al montaggio visitando l'albero.
 */
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/blkdev.h>
#include <linux/bitmap.h>
#include "hyperfs.h"

u64 hfs_alloc_block(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u64 b;

	if (!sbi->rw_ready || !sbi->free_blocks)
		return 0;
	b = find_next_zero_bit(sbi->used_map, sbi->total_blocks, max_t(u64, sbi->alloc_hint, HFS_FIRST_DATA_BLOCK));
	if (b >= sbi->total_blocks)
		b = find_next_zero_bit(sbi->used_map, sbi->total_blocks, HFS_FIRST_DATA_BLOCK);
	if (b >= sbi->total_blocks)
		return 0;
	__set_bit(b, sbi->used_map);
	sbi->free_blocks--;
	sbi->alloc_hint = b + 1;
	sbi->txn_dirty = true;
	return b;
}

u64 hfs_alloc_run(struct super_block *sb, u32 min, u32 max, u32 *got)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u64 pos, start = 0, end;
	int pass;

	if (!sbi->rw_ready || !min || min > max || sbi->free_blocks < min)
		return 0;
	pos = max_t(u64, sbi->alloc_hint, HFS_FIRST_DATA_BLOCK);
	for (pass = 0; pass < 2; pass++) {
		u64 stop = sbi->total_blocks;
		u64 cur = pass ? HFS_FIRST_DATA_BLOCK : pos;

		while (cur < stop) {
			start = find_next_zero_bit(sbi->used_map, stop, cur);
			if (start >= stop)
				break;
			end = find_next_bit(sbi->used_map, sbi->total_blocks, start);
			if (end - start >= min) {
				u32 n = min_t(u64, end - start, max);
				u32 i;

				for (i = 0; i < n; i++)
					__set_bit(start + i, sbi->used_map);
				sbi->free_blocks -= n;
				sbi->alloc_hint = start + n;
				sbi->txn_dirty = true;
				*got = n;
				return start;
			}
			cur = end;
		}
	}
	return 0;
}

void hfs_unalloc_run(struct super_block *sb, u64 start, u32 n)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u32 i;

	for (i = 0; i < n; i++)
		__clear_bit(start + i, sbi->used_map);
	sbi->free_blocks += n;
}

void hfs_free_block(struct super_block *sb, u64 b)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);

	if (!sbi->rw_ready)
		return;
	if (b < HFS_FIRST_DATA_BLOCK || b >= sbi->total_blocks || !test_bit(b, sbi->used_map)) {
		hfs_abort(sb, "liberazione di un blocco non allocato", -EUCLEAN);
		return;
	}
	if (!__test_and_set_bit(b, sbi->pending_map))
		sbi->pending_count++;
	sbi->txn_dirty = true;
}

void hfs_abort(struct super_block *sb, const char *why, int err)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);

	if (sbi->aborted)
		return;
	sbi->aborted = true;
	pr_crit("hyperfs: ABORT (%s, errore %d): il volume passa in sola lettura; lo stato su disco "
		"resta l'ultimo commit valido\n", why, err);
	sb->s_flags |= SB_RDONLY;
}

/* ------------------------------------------------------------------ montaggio rw */
struct scan_ctx {
	struct super_block *sb;
	u64 used;
};

static int mark(struct scan_ctx *x, u64 b, u64 n)
{
	struct hfs_sb_info *sbi = HFS_SB(x->sb);
	u64 i;

	if (b < HFS_FIRST_DATA_BLOCK || n == 0 || b + n > sbi->total_blocks || b + n < b)
		return -EUCLEAN;
	for (i = 0; i < n; i++) {
		if (__test_and_set_bit(b + i, sbi->used_map)) {
			pr_err("hyperfs: blocco %llu usato due volte\n", b + i);
			return -EUCLEAN;
		}
	}
	x->used += n;
	return 0;
}

static int add_orphan(struct hfs_sb_info *sbi, u64 ino)
{
	if (sbi->nr_orphans == sbi->cap_orphans) {
		u32 ncap = sbi->cap_orphans ? sbi->cap_orphans * 2 : 16;
		u64 *n = krealloc_array(sbi->orphans, ncap, sizeof(u64), GFP_KERNEL);

		if (!n)
			return -ENOMEM;
		sbi->orphans = n;
		sbi->cap_orphans = ncap;
	}
	sbi->orphans[sbi->nr_orphans++] = ino;
	return 0;
}

static int scan_node(struct scan_ctx *x, u64 blocknr, int level, int depth)
{
	struct hfs_sb_info *sbi = HFS_SB(x->sb);
	struct buffer_head *bh;
	struct hfs_node_header *h;
	u32 n, i;
	int ret;

	if (depth >= HFS_MAX_LEVEL)
		return -EUCLEAN;
	ret = mark(x, blocknr, 1);
	if (ret)
		return ret;
	bh = hfs_read_node(x->sb, blocknr, level);
	if (IS_ERR(bh))
		return PTR_ERR(bh);
	h = (struct hfs_node_header *)bh->b_data;
	n = le32_to_cpu(h->nritems);
	if (h->level) {
		struct hfs_node_ptr *p = (struct hfs_node_ptr *)(bh->b_data + sizeof(*h));

		for (i = 0; i < n && !ret; i++)
			ret = scan_node(x, le64_to_cpu(p[i].blocknr), h->level - 1, depth + 1);
	} else {
		struct hfs_leaf_item *it = (struct hfs_leaf_item *)(bh->b_data + sizeof(*h));

		for (i = 0; i < n && !ret; i++) {
			u32 off = le32_to_cpu(it[i].data_off), sz = le32_to_cpu(it[i].data_size);

			if (off < sizeof(*h) + n * sizeof(*it) || (u64)off + sz > HFS_BLOCK_SIZE) {
				ret = -EUCLEAN;
				break;
			}
			if (it[i].key.type == HFS_SEGMENT_ITEM && le64_to_cpu(it[i].key.objectid) == HFS_CHUNK_OBJ &&
			    sz == sizeof(struct hfs_segment_item)) {
				const struct hfs_segment_item *sg = (void *)(bh->b_data + off);

				ret = mark(x, le64_to_cpu(it[i].key.offset), le32_to_cpu(sg->nblocks));
			} else if (it[i].key.type == HFS_DICT_ITEM && le64_to_cpu(it[i].key.objectid) == HFS_CHUNK_OBJ &&
				   sz == sizeof(struct hfs_dict_item)) {
				const struct hfs_dict_item *di = (void *)(bh->b_data + off);

				ret = mark(x, le64_to_cpu(di->start), le32_to_cpu(di->nblocks));
				sbi->st_dicts++;
				sbi->st_dict_bytes += le32_to_cpu(di->size);
			} else if (it[i].key.type == HFS_CHUNK_ITEM && le64_to_cpu(it[i].key.objectid) == HFS_CHUNK_OBJ &&
				   sz == sizeof(struct hfs_chunk_item)) {
				const struct hfs_chunk_item *ci = (void *)(bh->b_data + off);

				sbi->st_chunks++;
				sbi->st_chunk_refs += le32_to_cpu(ci->refs);
				sbi->st_chunk_raw += le32_to_cpu(ci->raw_len);
				sbi->st_chunk_stored += le32_to_cpu(ci->comp_len);
			} else if (it[i].key.type == HFS_FILE_EXTENT_ITEM && sz >= sizeof(struct hfs_file_extent)) {
				const struct hfs_file_extent *fe = (void *)(bh->b_data + off);

				if (fe->kind == HFS_EXT_PLAIN)
					ret = mark(x, le64_to_cpu(fe->phys_block), le64_to_cpu(fe->nblocks));
			} else if (it[i].key.type == HFS_INODE_ITEM && sz == sizeof(struct hfs_inode_item)) {
				const struct hfs_inode_item *in = (void *)(bh->b_data + off);

				if (in->leaf_type == HFS_LEAF_PACKED)
					sbi->st_packed_files++;
				if (!le32_to_cpu(in->nlink) && le64_to_cpu(it[i].key.objectid) != HFS_ROOT_INO)
					ret = add_orphan(sbi, le64_to_cpu(it[i].key.objectid));
			}
		}
	}
	brelse(bh);
	return ret;
}

int hfs_prepare_rw(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct scan_ctx x = { .sb = sb };
	size_t longs = BITS_TO_LONGS(sbi->total_blocks);
	int ret;

	if (sbi->rw_ready)
		return 0;
	sbi->used_map = kvcalloc(longs, sizeof(long), GFP_KERNEL);
	sbi->pending_map = kvcalloc(longs, sizeof(long), GFP_KERNEL);
	if (!sbi->used_map || !sbi->pending_map) {
		ret = -ENOMEM;
		goto fail;
	}
	__set_bit(0, sbi->used_map);
	__set_bit(1, sbi->used_map);
	x.used = HFS_FIRST_DATA_BLOCK;
	ret = scan_node(&x, sbi->root_blocknr, -1, 0);
	if (ret) {
		pr_err("hyperfs: scansione del volume fallita (%d): montare in sola lettura e usare fsck\n", ret);
		goto fail;
	}
	sbi->free_blocks = sbi->total_blocks - x.used;
	sbi->cur_gen = sbi->gen + 1;
	sbi->alloc_hint = HFS_FIRST_DATA_BLOCK;
	sbi->pending_count = 0;
	sbi->txn_dirty = false;
	sbi->rw_ready = true;
	return 0;
fail:
	kvfree(sbi->used_map);
	kvfree(sbi->pending_map);
	sbi->used_map = sbi->pending_map = NULL;
	return ret;
}

/* Elimina gli inode con nlink 0 rimasti dopo un crash (file cancellati ma ancora aperti). */
int hfs_recover_orphans(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u32 i;
	int ret = 0;

	if (!sbi->nr_orphans)
		return 0;
	for (i = 0; i < sbi->nr_orphans && !ret; i++) {
		struct hfs_key k = hfs_mkkey(sbi->orphans[i], HFS_INODE_ITEM, 0);
		u64 freed;

		ret = hfs_begin_free(sb);
		if (ret)
			break;
		ret = hfs_truncate_extents(sb, sbi->orphans[i], 0, &freed);
		if (!ret)
			ret = hfs_drop_aux_items(sb, sbi->orphans[i]);
		if (!ret)
			ret = hfs_item_delete(sb, &k);
		if (ret)
			hfs_abort(sb, "recupero inode orfano", ret);
		hfs_end(sb);
	}
	if (!ret)
		pr_info("hyperfs: recuperati %u inode orfani\n", sbi->nr_orphans);
	kfree(sbi->orphans);
	sbi->orphans = NULL;
	sbi->nr_orphans = sbi->cap_orphans = 0;
	return ret;
}

/* ------------------------------------------------------------------ transazioni */
static int do_commit(struct super_block *sb);

/*
 * Apre una modifica (prende tree_lock in scrittura). Le operazioni che liberano spazio
 * (freeing) possono usare la riserva, cosi' un volume pieno si puo' sempre svuotare.
 * Se lo spazio e' poco ma ci sono blocchi liberati in attesa, si fa subito un commit: lo stato
 * dell'albero e' sempre coerente quando il lock viene rilasciato.
 */
enum { BEGIN_NORMAL, BEGIN_FREEING, BEGIN_WRITEBACK, BEGIN_META };

static int begin(struct super_block *sb, int mode)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	bool raw = mode != BEGIN_NORMAL;		/* liberare e scrivere pagine prenotate possono usare i blocchi riservati */
	u64 min_free = mode == BEGIN_FREEING || mode == BEGIN_META ? HFS_MIN_FREE_BLOCKS : HFS_RESERVE_BLOCKS;
	u64 avail;

	down_write(&sbi->tree_lock);
	if (sbi->aborted || !sbi->rw_ready || sb_rdonly(sb)) {
		up_write(&sbi->tree_lock);
		return -EROFS;
	}
	avail = raw ? sbi->free_blocks : hfs_avail_blocks(sbi);
	if (avail < HFS_RESERVE_BLOCKS && sbi->pending_count) {
		do_commit(sb);
		avail = raw ? sbi->free_blocks : hfs_avail_blocks(sbi);
	}
	if (mode == BEGIN_WRITEBACK)
		min_free = HFS_MIN_FREE_BLOCKS;
	if (sbi->aborted || avail < min_free) {
		bool ab = sbi->aborted;

		up_write(&sbi->tree_lock);
		return ab ? -EROFS : -ENOSPC;
	}
	return 0;
}

int hfs_begin(struct super_block *sb)
{
	return begin(sb, BEGIN_NORMAL);
}

int hfs_begin_free(struct super_block *sb)
{
	return begin(sb, BEGIN_FREEING);
}

/* Aggiornamento di un inode esistente (tempi, dimensione): non deve fallire per la sola riserva dei metadati,
 * ma rispetta le pagine prenotate. */
int hfs_begin_meta(struct super_block *sb)
{
	return begin(sb, BEGIN_META);
}

int hfs_begin_wb(struct super_block *sb)
{
	return begin(sb, BEGIN_WRITEBACK);
}

/*
 * Prenotazione di spazio per le pagine sporche. Ogni pagina sporca ha prenotato il blocco che la scrittura
 * (writeback) alloca: write() fallisce subito con ENOSPC se non c'e' spazio, invece di accettare dati che poi non si
 * possono scrivere. La pagina porta il flag PG_checked finche' la prenotazione e' viva.
 */
int hfs_resv_folio(struct folio *folio, bool force)
{
	struct super_block *sb = folio->mapping->host->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	s64 r;

	if (folio_test_checked(folio))
		return 0;
	r = atomic64_inc_return(&sbi->resv_blocks);
	if (!force && (u64)READ_ONCE(sbi->free_blocks) < (u64)r + HFS_RESERVE_BLOCKS) {
		/* i blocchi liberati nella transazione corrente tornano disponibili con un commit: si prova una volta */
		if (READ_ONCE(sbi->pending_count) && !hfs_commit(sb) &&
		    (u64)READ_ONCE(sbi->free_blocks) >= (u64)atomic64_read(&sbi->resv_blocks) + HFS_RESERVE_BLOCKS)
			goto ok;
		atomic64_dec(&sbi->resv_blocks);
		sbi->st_resv_fail++;
		return -ENOSPC;
	}
ok:
	folio_set_checked(folio);
	return 0;
}

void hfs_resv_release(struct folio *folio)
{
	if (folio_test_checked(folio)) {		/* sempre con la pagina bloccata */
		folio_clear_checked(folio);
		atomic64_dec(&HFS_SB(folio->mapping->host->i_sb)->resv_blocks);
	}
}

void hfs_end(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	bool dirty = sbi->txn_dirty;

	up_write(&sbi->tree_lock);
	if (dirty)
		schedule_delayed_work(&sbi->commit_work, HFS_COMMIT_DELAY);
}

static int do_commit(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct buffer_head *bh;
	struct hfs_super_block *d = &sbi->disk;
	u64 slot, b;
	int ret;

	if (sbi->aborted)
		return -EROFS;
	if (!sbi->rw_ready || !sbi->txn_dirty)
		return 0;

	ret = hfs_seg_close(sb);			/* restituisce la coda inutilizzata del segmento aperto */
	if (ret) {
		hfs_abort(sb, "chiusura del segmento", ret);
		return ret;
	}
	wait_event(sbi->io->wq, atomic_read(&sbi->io->inflight) == 0);
	if (atomic_read(&sbi->io_error)) {
		hfs_abort(sb, "errore di scrittura dei dati", -EIO);
		return -EIO;
	}
	ret = sync_blockdev(sb->s_bdev);		/* tutti i nodi sporchi */
	if (!ret)
		ret = blkdev_issue_flush(sb->s_bdev);	/* dati e nodi durevoli prima del superblocco */
	if (ret) {
		hfs_abort(sb, "scrittura dei nodi", ret);
		return ret;
	}

	d->gen = cpu_to_le64(sbi->cur_gen);
	d->root_blocknr = cpu_to_le64(sbi->root_blocknr);
	d->root_gen = cpu_to_le64(sbi->cur_gen);
	d->next_ino = cpu_to_le64(sbi->next_ino);
	d->used_blocks = cpu_to_le64(sbi->total_blocks - (sbi->free_blocks + sbi->pending_count));
	d->csum = 0;
	slot = sbi->cur_gen & 1;
	bh = sb_getblk(sb, slot);
	if (!bh) {
		hfs_abort(sb, "superblocco", -ENOMEM);
		return -ENOMEM;
	}
	lock_buffer(bh);
	memset(bh->b_data, 0, HFS_BLOCK_SIZE);
	memcpy(bh->b_data, d, sizeof(*d));
	((struct hfs_super_block *)bh->b_data)->csum =
		cpu_to_le32(crc32c(~0u, bh->b_data + 4, HFS_BLOCK_SIZE - 4));
	set_buffer_uptodate(bh);
	unlock_buffer(bh);
	mark_buffer_dirty(bh);
	ret = __sync_dirty_buffer(bh, REQ_SYNC | REQ_PREFLUSH | REQ_FUA);
	brelse(bh);
	if (ret) {
		hfs_abort(sb, "scrittura del superblocco", ret);
		return ret;
	}

	/* commit riuscito: i blocchi liberati diventano riusabili */
	for_each_set_bit(b, sbi->pending_map, sbi->total_blocks)
		__clear_bit(b, sbi->used_map);
	sbi->free_blocks += sbi->pending_count;
	bitmap_zero(sbi->pending_map, sbi->total_blocks);
	sbi->pending_count = 0;
	sbi->gen = sbi->cur_gen;
	sbi->cur_gen++;
	sbi->txn_dirty = false;
	return 0;
}

int hfs_commit(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	int ret;

	down_write(&sbi->tree_lock);
	ret = do_commit(sb);
	up_write(&sbi->tree_lock);
	return ret;
}

void hfs_commit_work(struct work_struct *w)
{
	struct hfs_sb_info *sbi = container_of(to_delayed_work(w), struct hfs_sb_info, commit_work);
	struct super_block *sb = sbi->sb;

	if (!down_read_trylock(&sb->s_umount)) {
		schedule_delayed_work(&sbi->commit_work, HZ);
		return;
	}
	if (!sb_rdonly(sb) && sb->s_root)
		sync_filesystem(sb);	/* scrive inode e dati, poi ->sync_fs fa il commit */
	up_read(&sb->s_umount);
}

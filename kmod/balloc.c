// SPDX-License-Identifier: GPL-2.0-or-later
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
#include <linux/log2.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/blkdev.h>
#include <linux/bitmap.h>
#include <linux/fs.h>
#include <linux/moduleparam.h>
#include <linux/sched/mm.h>
#include "hyperfs.h"

/* Tipo di supporto: 0 = automatico (dal kernel), 1 = disco rotante, 2 = SSD. Letto al montaggio. */
static unsigned int media;
module_param(media, uint, 0644);
MODULE_PARM_DESC(media, "tipo di supporto: 0 automatico, 1 disco rotante (HDD), 2 SSD; letto al montaggio");
/*
 * Discard dei blocchi liberati a ogni commit (solo SSD che lo supportano). Spento di default, come in ext4 e XFS: e' sincrono
 * e sotto il tree_lock, una richiesta per tratto, e con le riscritture casuali i tratti sono di un blocco. Resta FITRIM.
 */
static unsigned int discard;
module_param(discard, uint, 0644);
MODULE_PARM_DESC(discard, "1 = scarta (TRIM) i blocchi liberati a ogni commit sugli SSD che lo supportano; 0 = no, si usa fstrim (predefinito)");

static void hfs_media_init(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct block_device *bdev = sb->s_bdev;
	unsigned int m = READ_ONCE(media);

	sbi->media = m == 1 ? HFS_MEDIA_HDD : m == 2 ? HFS_MEDIA_SSD : bdev_nonrot(bdev) ? HFS_MEDIA_SSD : HFS_MEDIA_HDD;
	sbi->discard_on = false;
	sbi->discard_min = 1;
	if (bdev_max_discard_sectors(bdev)) {
		u32 gran = bdev_discard_granularity(bdev) >> HFS_BLOCK_SHIFT;

		sbi->discard_min = max_t(u32, gran, 1);
		sbi->discard_on = sbi->media == HFS_MEDIA_SSD && READ_ONCE(discard);
	}
	pr_info("hyperfs: supporto %s%s\n", sbi->media == HFS_MEDIA_SSD ? "SSD" : "rotante",
		sbi->discard_on ? ", discard attivo" : bdev_max_discard_sectors(bdev) ? ", discard disponibile (fstrim)" : ", senza discard");
}

/* Scarta [start, start+n) blocchi (tree_lock in scrittura: i blocchi sono "usati" e nessuno li riassegna nel frattempo). */
static int discard_run(struct super_block *sb, u64 start, u64 n)
{
	return blkdev_issue_discard(sb->s_bdev, start << (HFS_BLOCK_SHIFT - SECTOR_SHIFT), n << (HFS_BLOCK_SHIFT - SECTOR_SHIFT), GFP_NOFS);
}

/* Dopo un commit riuscito: i blocchi liberati nel commit vengono scartati (le run piu' corte della granularita' no). */
static void discard_pending(struct super_block *sb, const unsigned long *map)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u64 b = 0, e;

	if (!sbi->discard_on)
		return;
	while ((b = find_next_bit(map, sbi->total_blocks, b)) < sbi->total_blocks) {
		/* i blocchi raggiungibili da uno snapshot restano in uso: non si scartano */
		if (sbi->snap_map && test_bit(b, sbi->snap_map)) {
			b++;
			continue;
		}
		e = b + 1;
		while (e < sbi->total_blocks && test_bit(e, map) && !(sbi->snap_map && test_bit(e, sbi->snap_map)))
			e++;
		if (e - b >= sbi->discard_min) {
			int ret = discard_run(sb, b, e - b);

			if (ret == -EOPNOTSUPP) {
				sbi->discard_on = false;
				return;
			}
			if (ret)
				sbi->st_discard_fail++;
			else {
				sbi->st_discard_runs++;
				sbi->st_discard_blocks += e - b;
			}
		}
		b = e;
	}
}

/* FITRIM: scarta tutti i blocchi liberi (non quelli in attesa del commit, che risultano ancora usati). */
int hfs_trim_fs(struct super_block *sb, void __user *arg)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct fstrim_range r;
	u64 start, end, minb, trimmed = 0, b;

	if (!bdev_max_discard_sectors(sb->s_bdev))
		return -EOPNOTSUPP;
	if (copy_from_user(&r, arg, sizeof(r)))
		return -EFAULT;
	if (sb_rdonly(sb) || !sbi->rw_ready)
		return -EROFS;
	start = max_t(u64, r.start >> HFS_BLOCK_SHIFT, HFS_FIRST_DATA_BLOCK);
	end = r.len >= ((u64)sbi->total_blocks << HFS_BLOCK_SHIFT) ? sbi->total_blocks : min_t(u64, sbi->total_blocks, start + (r.len >> HFS_BLOCK_SHIFT));
	minb = max_t(u64, r.minlen >> HFS_BLOCK_SHIFT, sbi->discard_min);
	for (b = start; b < end;) {
		u64 stop = min_t(u64, end, b + 4096);		/* 16 MiB alla volta: il lock non resta tenuto a lungo */
		u64 s, e;

		down_write(&sbi->tree_lock);
		if (sbi->aborted) {
			up_write(&sbi->tree_lock);
			return -EROFS;
		}
		s = b;
		while ((s = find_next_zero_bit(sbi->used_map, stop, s)) < stop) {
			int ret;

			e = find_next_bit(sbi->used_map, stop, s);
			if (e - s >= minb) {
				ret = discard_run(sb, s, e - s);
				if (ret) {
					up_write(&sbi->tree_lock);
					return ret;
				}
				trimmed += e - s;
			}
			s = e;
		}
		up_write(&sbi->tree_lock);
		b = stop;
		if (fatal_signal_pending(current))
			return -EINTR;
		cond_resched();
	}
	sbi->st_trim_blocks += trimmed;
	r.len = trimmed << HFS_BLOCK_SHIFT;
	return copy_to_user(arg, &r, sizeof(r)) ? -EFAULT : 0;
}

/* Legge in anticipo n blocchi contigui: sotto plug le richieste si fondono in una sola. */
void hfs_breadahead_range(struct super_block *sb, u64 start, u32 n)
{
	struct blk_plug plug;
	u32 i;

	blk_start_plug(&plug);
	for (i = 0; i < n; i++)
		sb_breadahead(sb, start + i);
	blk_finish_plug(&plug);
}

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

/* Come hfs_alloc_block ma cercando da 'from' (circolare) e senza spostare il punto di partenza: copie dei metadati. */
u64 hfs_alloc_block_far(struct super_block *sb, u64 from)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u64 b;

	if (!sbi->rw_ready || !sbi->free_blocks)
		return 0;
	from %= sbi->total_blocks;
	b = find_next_zero_bit(sbi->used_map, sbi->total_blocks, max_t(u64, from, HFS_FIRST_DATA_BLOCK));
	if (b >= sbi->total_blocks)
		b = find_next_zero_bit(sbi->used_map, sbi->total_blocks, HFS_FIRST_DATA_BLOCK);
	if (b >= sbi->total_blocks)
		return 0;
	__set_bit(b, sbi->used_map);
	sbi->free_blocks--;
	sbi->txn_dirty = true;
	return b;
}

/*
 * Parametro align_runs (spento di default): le run lunghe almeno quanto l'I/O minimo del supporto (profilo scritto da
 * mkfs) iniziano su un suo multiplo. Se non c'e' spazio allineato si cerca come sempre: mai ENOSPC per l'allineamento.
 */
static bool align_runs;
module_param(align_runs, bool, 0644);
MODULE_PARM_DESC(align_runs, "allinea le run di blocchi all'I/O minimo del supporto (predefinito: si')");

static u32 run_align(struct hfs_sb_info *sbi)
{
	u32 a = le32_to_cpu(sbi->disk.profile.min_io_size) >> HFS_BLOCK_SHIFT;

	return READ_ONCE(align_runs) && a > 1 && a <= 256 && is_power_of_2(a) ? a : 1;
}

/* Prima run libera di almeno 'need' blocchi che inizia su un multiplo di 'al', da 'cur' in avanti. 0 = non c'e'. */
static u64 find_aligned_run(struct hfs_sb_info *sbi, u64 cur, u32 need, u32 max, u32 al, u64 *end)
{
	while (cur < sbi->total_blocks) {
		u64 start = find_next_zero_bit(sbi->used_map, sbi->total_blocks, cur);

		start = round_up(start, al);
		if (start >= sbi->total_blocks)
			break;
		*end = find_next_bit(sbi->used_map, min_t(u64, sbi->total_blocks, start + max), start);
		if (*end - start >= need)
			return start;
		cur = *end + 1;
	}
	return 0;
}

u64 hfs_alloc_run(struct super_block *sb, u32 min, u32 max, u32 *got)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u64 pos, start = 0, end;
	u32 al, n, i;
	int pass;

	if (!sbi->rw_ready || !min || min > max || sbi->free_blocks < min)
		return 0;
	pos = max_t(u64, sbi->alloc_hint, HFS_FIRST_DATA_BLOCK);
	al = run_align(sbi);
	if (al > 1 && max >= al) {
		u32 need = max_t(u32, min, al);

		start = find_aligned_run(sbi, pos, need, max, al, &end);
		if (!start)
			start = find_aligned_run(sbi, HFS_FIRST_DATA_BLOCK, need, max, al, &end);
		if (start)
			goto take;
	}
	for (pass = 0; pass < 2; pass++) {
		u64 stop = sbi->total_blocks;
		u64 cur = pass ? HFS_FIRST_DATA_BLOCK : pos;

		while (cur < stop) {
			start = find_next_zero_bit(sbi->used_map, stop, cur);
			if (start >= stop)
				break;
			/* non oltre 'max': su un volume vuoto la scansione fino in fondo costerebbe a ogni chiamata */
			end = find_next_bit(sbi->used_map, min_t(u64, sbi->total_blocks, start + max), start);
			if (end - start >= min)
				goto take;
			cur = end;
		}
	}
	return 0;
take:
	n = min_t(u64, end - start, max);
	for (i = 0; i < n; i++)
		__set_bit(start + i, sbi->used_map);
	sbi->free_blocks -= n;
	sbi->alloc_hint = start + n;
	sbi->txn_dirty = true;
	*got = n;
	return start;
}

void hfs_unalloc_run(struct super_block *sb, u64 start, u32 n)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u32 i;

	for (i = 0; i < n; i++)
		__clear_bit(start + i, sbi->used_map);
	sbi->free_blocks += n;
}

/*
 * Reflink: un blocco dati puo' appartenere a piu' estensioni. sbi->shared tiene i riferimenti IN PIU' (assente = uno solo);
 * come le mappe dello spazio non e' su disco, si ricostruisce al montaggio. tree_lock in scrittura.
 */
int hfs_share_block(struct super_block *sb, u64 b)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	void *v = xa_load(&sbi->shared, b);

	return xa_err(xa_store(&sbi->shared, b, xa_mk_value(v ? xa_to_value(v) + 1 : 1), GFP_NOFS));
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
	if (!xa_empty(&sbi->shared)) {
		void *v = xa_load(&sbi->shared, b);

		if (v) {		/* resta in uso: ne toglie solo un riferimento (nessuna allocazione) */
			if (xa_to_value(v) > 1)
				xa_store(&sbi->shared, b, xa_mk_value(xa_to_value(v) - 1), GFP_NOFS);
			else
				xa_erase(&sbi->shared, b);
			sbi->txn_dirty = true;
			return;
		}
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
	pr_crit("hyperfs: ABORT: liberi %llu, prenotati %lld, in attesa %u, altezza %u, snapshot %u\n",
		(unsigned long long)sbi->free_blocks, (long long)atomic64_read(&sbi->resv_blocks), (unsigned)sbi->pending_count,
		READ_ONCE(sbi->tree_height), sbi->snap_count);
	sb->s_flags |= SB_RDONLY;
}

/* ------------------------------------------------------------------ montaggio rw */
struct scan_ctx {
	struct super_block *sb;
	u64 used, nodes;
	u32 height;
	unsigned long *data_map;	/* blocchi di estensioni PLAIN (solo con reflink): gli unici che si possono ripetere */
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

/* Estensione PLAIN: con il reflink un blocco gia' visto in un'altra estensione PLAIN e' condiviso, non un errore. */
static int mark_data(struct scan_ctx *x, u64 b, u64 n)
{
	struct hfs_sb_info *sbi = HFS_SB(x->sb);
	u64 i;
	int ret;

	if (!x->data_map)
		return mark(x, b, n);
	if (b < HFS_FIRST_DATA_BLOCK || n == 0 || b + n > sbi->total_blocks || b + n < b)
		return -EUCLEAN;
	for (i = 0; i < n; i++) {
		if (test_bit(b + i, x->data_map)) {
			ret = hfs_share_block(x->sb, b + i);
		} else {
			ret = mark(x, b + i, 1);
			__set_bit(b + i, x->data_map);
		}
		if (ret)
			return ret;
	}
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
	ret = mark(x, HFS_BREF_BLK(blocknr), 1);
	if (!ret && HFS_BREF_MIRROR(blocknr))
		ret = mark(x, HFS_BREF_MIRROR(blocknr), 1);
	if (ret)
		return ret;
	bh = hfs_read_node(x->sb, blocknr, level);
	if (IS_ERR(bh))
		return PTR_ERR(bh);
	h = (struct hfs_node_header *)bh->b_data;
	x->nodes++;
	if (!depth)
		x->height = h->level + 1;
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
			if (it[i].key.type == HFS_QUOTA_ITEM && le64_to_cpu(it[i].key.objectid) == HFS_CHUNK_OBJ &&
			    sz == sizeof(struct hfs_quota_item)) {
				u64 k = le64_to_cpu(it[i].key.offset);

				ret = hfs_quota_load(x->sb, k >> 32, (u32)k, (void *)(bh->b_data + off));
			} else if (it[i].key.type == HFS_SEGMENT_ITEM && le64_to_cpu(it[i].key.objectid) == HFS_CHUNK_OBJ &&
			    sz == sizeof(struct hfs_segment_item)) {
				const struct hfs_segment_item *sg = (void *)(bh->b_data + off);

				ret = mark(x, le64_to_cpu(it[i].key.offset), le32_to_cpu(sg->nblocks));
			} else if (it[i].key.type == HFS_DICT_ITEM && le64_to_cpu(it[i].key.objectid) == HFS_CHUNK_OBJ &&
				   sz == sizeof(struct hfs_dict_item)) {
				const struct hfs_dict_item *di = (void *)(bh->b_data + off);

				ret = mark(x, le64_to_cpu(di->start), le32_to_cpu(di->nblocks));
				sbi->st_dicts++;
				sbi->st_dict_bytes += le32_to_cpu(di->size);
			} else if (it[i].key.type == HFS_SEQ_ITEM && le64_to_cpu(it[i].key.objectid) == HFS_CHUNK_OBJ &&
				   sz >= sizeof(struct hfs_seq_item)) {
				const struct hfs_seq_item *sq = (void *)(bh->b_data + off);

				sbi->st_seqs++;
				sbi->st_seq_refs += le32_to_cpu(sq->refs);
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
					ret = mark_data(x, le64_to_cpu(fe->phys_block), le64_to_cpu(fe->nblocks));
				else if (fe->kind == HFS_EXT_PREALLOC)
					ret = mark(x, le64_to_cpu(fe->phys_block), le64_to_cpu(fe->nblocks));
			} else if (it[i].key.type == HFS_INODE_ITEM && sz == sizeof(struct hfs_inode_item)) {
				const struct hfs_inode_item *in = (void *)(bh->b_data + off);

				if (in->leaf_type == HFS_LEAF_PACKED)
					sbi->st_packed_files++;
				if (!le32_to_cpu(in->nlink) && le64_to_cpu(it[i].key.objectid) != HFS_ROOT_INO)
					ret = add_orphan(sbi, le64_to_cpu(it[i].key.objectid));
				else
					hfs_quota_account(x->sb, le32_to_cpu(in->uid), le32_to_cpu(in->gid),
							  S_ISREG(le32_to_cpu(in->mode)) ? DIV_ROUND_UP_ULL(le64_to_cpu(in->size), HFS_BLOCK_SIZE) : 0, 1);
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
	sbi->flight_map = kvcalloc(longs, sizeof(long), GFP_KERNEL);
	if (!sbi->used_map || !sbi->pending_map || !sbi->flight_map) {
		ret = -ENOMEM;
		goto fail;
	}
	__set_bit(0, sbi->used_map);
	__set_bit(1, sbi->used_map);
	x.used = HFS_FIRST_DATA_BLOCK;
	xa_destroy(&sbi->shared);
	if (sbi->disk.feat_incompat & cpu_to_le32(HFS_INCOMPAT_REFLINK)) {
		x.data_map = kvcalloc(longs, sizeof(long), GFP_KERNEL);
		if (!x.data_map) {
			ret = -ENOMEM;
			goto fail;
		}
	}
	ret = scan_node(&x, sbi->root_blocknr, -1, 0);
	kvfree(x.data_map);
	if (ret) {
		pr_err("hyperfs: scansione del volume fallita (%d): montare in sola lettura e usare fsck\n", ret);
		goto fail;
	}
	sbi->free_blocks = sbi->total_blocks - x.used;
	sbi->tree_nodes = x.nodes;
	sbi->tree_height = x.height;
	ret = hfs_snap_prepare(sb);
	if (ret)
		goto fail;
	sbi->cur_gen = sbi->gen + 1;
	sbi->alloc_hint = HFS_FIRST_DATA_BLOCK;
	hfs_media_init(sb);
	sbi->pending_count = 0;
	sbi->txn_dirty = false;
	sbi->rw_ready = true;
	return 0;
fail:
	kvfree(sbi->used_map);
	kvfree(sbi->pending_map);
	kvfree(sbi->flight_map);
	sbi->used_map = sbi->pending_map = sbi->flight_map = NULL;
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
		sbi->drop_steps = true;
		ret = hfs_truncate_extents(sb, sbi->orphans[i], 0, &freed);
		if (!ret)
			ret = hfs_drop_aux_items(sb, sbi->orphans[i]);
		if (!ret)
			ret = hfs_item_delete(sb, &k);
		sbi->drop_steps = false;
		if (ret == -ENOSPC) {		/* spazio finito fra due passi: l'albero e' coerente, l'orfano resta per il prossimo montaggio */
			pr_warn("hyperfs: inode orfano %llu non eliminato per mancanza di spazio\n", (unsigned long long)sbi->orphans[i]);
			ret = 0;
		}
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

/*
 * Blocchi su cui una transazione puo' contare. Le operazioni normali lasciano le prenotazioni e la riserva dei metadati;
 * liberare spazio e aggiornare inode possono usare la riserva, ma NON i blocchi prenotati dalle pagine sporche (con uno
 * snapshot quelle operazioni non liberano niente, e li consumerebbero). La scrittura di una pagina prenotata usa tutto.
 */
static u64 begin_avail(struct hfs_sb_info *sbi, int mode)
{
	u64 free = sbi->free_blocks, resv = atomic64_read(&sbi->resv_blocks);

	if (mode == BEGIN_NORMAL)
		return hfs_avail_blocks(sbi);
	if (mode == BEGIN_WRITEBACK)
		return free;
	return free > resv ? free - resv : 0;
}

static int begin_locked(struct super_block *sb, int mode);

static int begin(struct super_block *sb, int mode)
{
	down_write(&HFS_SB(sb)->tree_lock);
	return begin_locked(sb, mode);
}

/* tree_lock gia' preso in scrittura; in caso di errore lo rilascia. */
static int begin_locked(struct super_block *sb, int mode)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	/* liberare richiede il percorso COW + divisioni: dipende dall'altezza dell'albero (24 e' il minimo storico) */
	u64 minf = max_t(u64, HFS_MIN_FREE_BLOCKS, 4 * (u64)READ_ONCE(sbi->tree_height) + 8);
	u64 min_free = mode == BEGIN_FREEING || mode == BEGIN_META ? minf * (sbi->dup ? 2 : 1) : HFS_RESERVE_BLOCKS;
	u64 avail;
	int ret;

	if (sbi->aborted || !sbi->rw_ready || sb_rdonly(sb)) {
		up_write(&sbi->tree_lock);
		return -EROFS;
	}
	ret = hfs_dirrm_flush(sb);		/* chi modifica trova l'albero senza i nomi cancellati */
	if (ret)
		hfs_abort(sb, "nomi cancellati", ret);
	ret = hfs_defer_check_room(sb);
	if (ret)
		hfs_abort(sb, "inode differiti", ret);	/* esce col controllo di aborted qui sotto */
	avail = begin_avail(sbi, mode);
	if (avail < HFS_RESERVE_BLOCKS && sbi->pending_count) {
		do_commit(sb);
		avail = begin_avail(sbi, mode);
	}
	/* scrivere una pagina prenotata chiede solo il suo percorso nell'albero (copia e divisioni): meno di quanto le altre
	 * operazioni devono lasciare, cosi' cio' che write() ha accettato arriva sempre su disco */
	if (mode == BEGIN_WRITEBACK)
		min_free = (2 * (u64)READ_ONCE(sbi->tree_height) + 4) * (sbi->dup ? 2 : 1);
	if (sbi->aborted || avail < min_free) {
		bool ab = sbi->aborted;

		if (!ab && mode == BEGIN_WRITEBACK)
			pr_warn_ratelimited("hyperfs: scrittura senza spazio: liberi %llu, prenotati %lld, in attesa %u, snapshot %u\n",
					    (unsigned long long)sbi->free_blocks, (long long)atomic64_read(&sbi->resv_blocks),
					    (unsigned)sbi->pending_count, sbi->snap_count);
		up_write(&sbi->tree_lock);
		return ab ? -EROFS : -ENOSPC;
	}
	return 0;
}

/* Chiamata a un punto in cui l'albero e' coerente: se i blocchi disponibili sono pochi e ce ne sono di liberati in attesa,
 * un commit li rende riutilizzabili (con tree_lock tenuto in scrittura). */
int hfs_make_room(struct super_block *sb, u64 blocks)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);

	blocks *= sbi->dup ? 2 : 1;
	if (begin_avail(sbi, BEGIN_META) < blocks && sbi->pending_count) {
		int ret = do_commit(sb);

		if (ret)
			return ret;
	}
	return begin_avail(sbi, BEGIN_META) < blocks ? -ENOSPC : 0;
}

int hfs_begin(struct super_block *sb)
{
	int ret = begin(sb, BEGIN_NORMAL);

	if (ret == -ENOSPC && hfs_reclaim_drain(HFS_SB(sb)))
		ret = begin(sb, BEGIN_NORMAL);
	return ret;
}

int hfs_begin_free(struct super_block *sb)
{
	return begin(sb, BEGIN_FREEING);
}

/* Come hfs_begin_free, ma solo se tree_lock e' libero adesso: -EBUSY altrimenti. */
int hfs_trybegin_free(struct super_block *sb)
{
	if (!down_write_trylock(&HFS_SB(sb)->tree_lock))
		return -EBUSY;
	return begin_locked(sb, BEGIN_FREEING);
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
	if (hfs_has_prealloc(folio->mapping->host, folio->index))
		return 0;		/* il blocco c'e' gia' */
	r = atomic64_inc_return(&sbi->resv_blocks);
	if (!force && (u64)READ_ONCE(sbi->free_blocks) < (u64)r + hfs_meta_resv(sbi, r) + HFS_RESERVE_BLOCKS) {
		/* i blocchi liberati nella transazione corrente tornano disponibili con un commit: si prova una volta */
		u64 rr;

		hfs_reclaim_drain(sbi);		/* i file cancellati ma non ancora eliminati */
		if (READ_ONCE(sbi->pending_count) && !hfs_commit(sb) &&
		    (rr = atomic64_read(&sbi->resv_blocks), (u64)READ_ONCE(sbi->free_blocks) >= rr + hfs_meta_resv(sbi, rr) + HFS_RESERVE_BLOCKS))
			goto ok;
		atomic64_dec(&sbi->resv_blocks);
		sbi->st_resv_fail++;
		return -ENOSPC;
	}
ok:
	{
		u64 m = hfs_meta_resv(sbi, r);

		if (m > READ_ONCE(sbi->st_meta_peak))
			WRITE_ONCE(sbi->st_meta_peak, m);
	}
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

/*
 * Commit. Tre passi: chiusura della transazione (tree_lock in scrittura), scrittura su disco, rilascio dei blocchi
 * liberati (di nuovo tree_lock). Con split_commit la scrittura avviene senza tree_lock e la transazione successiva
 * intanto lavora: un nodo si modifica sul posto solo se la sua generazione e' cur_gen, quindi basta incrementare
 * cur_gen perche' tutto cio' che il superblocco in scrittura raggiunge non venga piu' toccato. I blocchi liberati da
 * quella transazione restano in uso finche' il suo superblocco non e' durevole; pending_count li conta ancora, cosi' chi
 * cerca spazio sa che un commit ne liberera'.
 */

/* Chiude la transazione. tree_lock in scrittura, nessun'altra in volo. 1 = da scrivere, 0 = niente da fare. */
static int commit_freeze(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_flight *f = &sbi->flight;
	struct hfs_super_block *d = &sbi->disk;
	u64 b, kept = 0;
	int ret;

	if (sbi->aborted)
		return -EROFS;
	if (!sbi->rw_ready || !sbi->txn_dirty)
		return 0;

	ret = hfs_dirrm_flush(sb);			/* prima di tutto: modificano l'albero */
	if (ret) {
		hfs_abort(sb, "nomi cancellati", ret);
		return ret;
	}
	ret = hfs_lc_flush(sb);				/* dopo i cancellati: un nome puo' essere stato ricreato */
	if (ret) {
		hfs_abort(sb, "file creati", ret);
		return ret;
	}
	ret = hfs_defer_flush(sb);
	if (ret) {
		hfs_abort(sb, "inode differiti", ret);
		return ret;
	}
	ret = hfs_seg_close(sb);			/* restituisce la coda inutilizzata del segmento aperto */
	if (ret) {
		hfs_abort(sb, "chiusura del segmento", ret);
		return ret;
	}
	hfs_seal_flush(sb, true);		/* prima delle copie: copiano il nodo col suo checksum */
	ret = hfs_dup_flush(sb);		/* le copie dei nodi nuovi, prima di portare tutto su disco */
	if (ret) {
		hfs_abort(sb, "copie dei metadati", ret);
		return ret;
	}
	xa_destroy(&sbi->dup_new);

	/* i blocchi liberati ma raggiungibili da uno snapshot restano in uso */
	if (sbi->snap_map)
		for_each_set_bit(b, sbi->pending_map, sbi->total_blocks)
			if (test_bit(b, sbi->snap_map))
				kept++;
	sbi->commit_released = sbi->pending_count - kept;
	d->snap_table = cpu_to_le64(HFS_BREF(sbi->snap_table, sbi->snap_table_m));
	d->snap_count = cpu_to_le32(sbi->snap_count);
	d->total_blocks = cpu_to_le64(sbi->total_blocks);
	d->gen = cpu_to_le64(sbi->cur_gen);
	d->root_blocknr = cpu_to_le64(sbi->root_blocknr);
	d->root_gen = cpu_to_le64(sbi->cur_gen);
	d->next_ino = cpu_to_le64(sbi->next_ino);
	d->used_blocks = cpu_to_le64(sbi->commit_used ? sbi->commit_used :
				     sbi->total_blocks - (sbi->free_blocks + sbi->commit_released));
	d->csum = 0;

	f->sb = *d;
	f->gen = sbi->cur_gen;
	f->released = sbi->commit_released;
	f->count = sbi->pending_count;
	f->ret = 0;
	f->why = NULL;
	f->io = sbi->io;
	swap(sbi->io, sbi->io_spare);		/* i bio della transazione nuova si contano a parte */
	swap(sbi->pending_map, sbi->flight_map);
	reinit_completion(&f->done);
	f->active = true;
	WRITE_ONCE(sbi->cur_gen, sbi->cur_gen + 1);
	sbi->txn_dirty = false;
	return 1;
}

static int commit_write_disk(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_flight *f = &sbi->flight;
	struct buffer_head *bh;
	int ret;

	wait_event(f->io->wq, atomic_read(&f->io->inflight) == 0);
	f->why = "errore di scrittura dei dati";
	if (atomic_read(&sbi->io_error))
		return -EIO;
	f->why = "scrittura dei nodi";
	ret = sync_blockdev(sb->s_bdev);		/* tutti i nodi sporchi (anche quelli gia' nuovi: non nuoce) */
	if (!ret)
		ret = blkdev_issue_flush(sb->s_bdev);	/* dati e nodi durevoli prima del superblocco */
	if (ret)
		return ret;
	f->why = "volume gia' in errore";
	if (READ_ONCE(sbi->aborted))
		return -EROFS;
	f->why = "superblocco";
	bh = sb_getblk(sb, f->gen & 1);
	if (!bh)
		return -ENOMEM;
	lock_buffer(bh);
	memset(bh->b_data, 0, HFS_BLOCK_SIZE);
	memcpy(bh->b_data, &f->sb, sizeof(f->sb));
	((struct hfs_super_block *)bh->b_data)->csum =
		cpu_to_le32(crc32c(~0u, bh->b_data + 4, HFS_BLOCK_SIZE - 4));
	set_buffer_uptodate(bh);
	unlock_buffer(bh);
	mark_buffer_dirty(bh);
	ret = __sync_dirty_buffer(bh, REQ_SYNC | REQ_PREFLUSH | REQ_FUA);
	brelse(bh);
	return ret;
}

/* Scrive la transazione chiusa. Non usa tree_lock: chi lo tiene puo' aspettare 'done'. */
static void commit_write(struct super_block *sb)
{
	struct hfs_flight *f = &HFS_SB(sb)->flight;
	unsigned int nofs = memalloc_nofs_save();	/* il recupero di memoria non deve rientrare nel file system */

	f->ret = commit_write_disk(sb);
	memalloc_nofs_restore(nofs);
	complete_all(&f->done);
}

/* Esito della scrittura: i blocchi liberati diventano riusabili. tree_lock in scrittura. */
static int commit_finish(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_flight *f = &sbi->flight;
	u64 b;

	f->active = false;
	if (f->ret) {
		hfs_abort(sb, f->why, f->ret);
		return f->ret;
	}
	discard_pending(sb, sbi->flight_map);	/* prima si scartano, se il supporto lo vuole */
	for_each_set_bit(b, sbi->flight_map, sbi->total_blocks)
		if (!sbi->snap_map || !test_bit(b, sbi->snap_map))
			__clear_bit(b, sbi->used_map);
	sbi->free_blocks += f->released;
	bitmap_zero(sbi->flight_map, sbi->total_blocks);
	sbi->pending_count -= f->count;
	sbi->wr_fit = 1u << HFS_WIN_MAX_LOG;	/* i blocchi liberati possono aver riaperto run lunghe */
	smp_store_release(&sbi->gen, f->gen);	/* letto senza lock da hfs_commit_group */
	return 0;
}

/* Se c'e' una transazione in volo la si aspetta e la si conclude. tree_lock in scrittura. */
static void commit_reap(struct super_block *sb)
{
	struct hfs_flight *f = &HFS_SB(sb)->flight;

	if (!f->active)
		return;
	wait_for_completion(&f->done);
	commit_finish(sb);
}

/* Commit completo con tree_lock tenuto in scrittura: al ritorno tutto e' su disco. */
static int do_commit(struct super_block *sb)
{
	int ret;

	commit_reap(sb);
	ret = commit_freeze(sb);
	if (ret <= 0)
		return ret;
	commit_write(sb);
	return commit_finish(sb);
}

int hfs_commit_locked(struct super_block *sb)
{
	return do_commit(sb);
}

/*
 * Commit in due fasi (parametro split_commit, acceso di default): il disco si aspetta senza tree_lock. commit_lock tenuto,
 * cosi' c'e' una sola transazione in volo avviata da qui.
 */
static bool split_commit = true;
module_param(split_commit, bool, 0644);
MODULE_PARM_DESC(split_commit, "il commit scrive su disco senza il lock dell'albero (predefinito: no)");

static int commit_split(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	int ret;

	down_write(&sbi->tree_lock);
	commit_reap(sb);
	ret = commit_freeze(sb);
	up_write(&sbi->tree_lock);
	if (ret <= 0)
		return ret;
	commit_write(sb);
	down_write(&sbi->tree_lock);
	if (sbi->flight.active)
		ret = commit_finish(sb);
	else
		ret = sbi->flight.ret;		/* l'ha gia' conclusa un commit completo */
	up_write(&sbi->tree_lock);
	return ret;
}

static int commit_whole(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	int ret;

	down_write(&sbi->tree_lock);
	ret = do_commit(sb);
	up_write(&sbi->tree_lock);
	return ret;
}

/* Senza tree_lock. */
int hfs_commit(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	int ret;

	if (!READ_ONCE(split_commit))
		return commit_whole(sb);
	mutex_lock(&sbi->commit_lock);
	ret = commit_split(sb);
	mutex_unlock(&sbi->commit_lock);
	wake_up_all(&sbi->sync_wq);
	return ret;
}

/*
 * Ridimensionamento a caldo. Le mappe sono solo in memoria, quindi basta riallocarle e scrivere la nuova dimensione nel
 * superblocco: un crash lascia la vecchia o la nuova, entrambe coerenti (in riduzione i blocchi tolti erano liberi gia'
 * nel commit precedente, che si fa prima).
 */
int hfs_resize(struct super_block *sb, u64 *blocks)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	unsigned long *used = NULL, *pend = NULL, *snap = NULL, *fly = NULL;
	u64 dev = bdev_nr_bytes(sb->s_bdev) >> HFS_BLOCK_SHIFT, want = *blocks ?: dev, old;
	size_t longs;
	int ret;

	if (want > dev || want < HFS_FIRST_DATA_BLOCK + HFS_RESERVE_BLOCKS)
		return -EINVAL;
	if (sbi->dup && want > 0xffffffffULL)
		return -EFBIG;
	longs = BITS_TO_LONGS(want);
	used = kvcalloc(longs, sizeof(long), GFP_KERNEL);
	pend = kvcalloc(longs, sizeof(long), GFP_KERNEL);
	snap = kvcalloc(longs, sizeof(long), GFP_KERNEL);
	fly = kvcalloc(longs, sizeof(long), GFP_KERNEL);
	if (!used || !pend || !snap || !fly) {
		ret = -ENOMEM;
		goto out;
	}
	hfs_reclaim_drain(sbi);
	down_write(&sbi->tree_lock);
	if (sbi->aborted || !sbi->rw_ready || sb_rdonly(sb)) {
		ret = -EROFS;
		goto unlock;
	}
	ret = do_commit(sb);		/* niente blocchi in attesa */
	if (ret)
		goto unlock;
	old = sbi->total_blocks;
	if (want < old) {
		/* le prenotazioni delle pagine sporche devono continuare a starci */
		if (find_next_bit(sbi->used_map, old, want) < old ||
		    hfs_avail_blocks(sbi) < old - want + HFS_RESERVE_BLOCKS) {
			ret = -ENOSPC;
			goto unlock;
		}
	}
	bitmap_copy(used, sbi->used_map, min(old, want));
	if (want < old)
		bitmap_clear(used, want, longs * BITS_PER_LONG - want);
	swap(used, sbi->used_map);
	swap(pend, sbi->pending_map);
	swap(fly, sbi->flight_map);
	if (sbi->snap_map) {
		bitmap_copy(snap, sbi->snap_map, min(old, want));
		if (want < old)
			bitmap_clear(snap, want, longs * BITS_PER_LONG - want);
		swap(snap, sbi->snap_map);
	}
	/* bitmap_copy puo' copiare bit oltre 'old' dell'ultima parola: erano zero */
	sbi->total_blocks = want;
	sbi->free_blocks = sbi->free_blocks + want - old;
	if (sbi->alloc_hint >= want)
		sbi->alloc_hint = HFS_FIRST_DATA_BLOCK;
	sbi->txn_dirty = true;
	ret = do_commit(sb);
	if (!ret)
		pr_info("hyperfs: volume ridimensionato da %llu a %llu blocchi\n", old, want);
unlock:
	*blocks = sbi->total_blocks;
	up_write(&sbi->tree_lock);
out:
	kvfree(used);
	kvfree(pend);
	kvfree(snap);
	kvfree(fly);
	return ret;
}

/*
 * Commit di gruppo per fsync (parametro group_commit, acceso di default). Le modifiche del chiamante sono gia' nella
 * transazione cur_gen o in una precedente: se intanto un altro ha reso durevole quella generazione non c'e' nulla da
 * fare. I chiamanti aspettano senza tree_lock, cosi' gli scrittori avanzano e il commit ne raccoglie di piu'.
 *
 * Con commit_batch chi sta per fare il commit aspetta prima che tornino gli altri: quelli appena serviti stanno
 * scrivendo il blocco successivo e, partendo subito, resterebbero fuori. Se ne aspettano quanti ne ha serviti il commit
 * precedente piu' quelli gia' in coda, al massimo per la durata di un commit; un solo chiamante non aspetta mai.
 */
static bool group_commit = true;
module_param(group_commit, bool, 0644);
MODULE_PARM_DESC(group_commit, "fsync concorrenti condividono un commit (predefinito: si)");
static bool commit_batch = true;
module_param(commit_batch, bool, 0644);
MODULE_PARM_DESC(commit_batch, "il commit di gruppo aspetta gli altri fsync prima di chiudere (predefinito: si)");

#define HFS_BATCH_MAX_NS (20 * NSEC_PER_MSEC)

/* commit_lock tenuto */
static int commit_batched(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	unsigned int target = sbi->sync_target, served;
	u64 start;
	int ret;

	if (READ_ONCE(commit_batch) && target > 1 && atomic_read(&sbi->sync_joined) < target)
		wait_event_hrtimeout(sbi->batch_wq, atomic_read(&sbi->sync_joined) >= target,
				     ns_to_ktime(min_t(u64, sbi->sync_ns, HFS_BATCH_MAX_NS)));
	served = atomic_xchg(&sbi->sync_joined, 0);
	start = ktime_get_ns();
	ret = READ_ONCE(split_commit) ? commit_split(sb) : commit_whole(sb);
	sbi->sync_ns = ktime_get_ns() - start;
	sbi->sync_target = served + atomic_read(&sbi->sync_joined);
	return ret;
}

int hfs_commit_group(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u64 want;
	int ret = 0;

	if (!READ_ONCE(group_commit))
		return hfs_commit(sb);
	want = READ_ONCE(sbi->cur_gen);
	atomic_inc(&sbi->sync_joined);
	if (wq_has_sleeper(&sbi->batch_wq))
		wake_up(&sbi->batch_wq);
	while (smp_load_acquire(&sbi->gen) < want) {
		if (!mutex_trylock(&sbi->commit_lock)) {
			wait_event(sbi->sync_wq, smp_load_acquire(&sbi->gen) >= want ||
						 !mutex_is_locked(&sbi->commit_lock));
			continue;
		}
		if (smp_load_acquire(&sbi->gen) < want)
			ret = commit_batched(sb);
		mutex_unlock(&sbi->commit_lock);
		wake_up_all(&sbi->sync_wq);
		break;
	}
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

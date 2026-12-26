// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Scrubbing (F28): rilegge dal DISCO (non dalla cache) tutto cio' che ha un checksum e lo verifica. Meccanismo a passi
 * limitati e ripresa per chiave; quando e a che ritmo lo decide il demone. Rileva e riferisce, non ripara (manca una
 * seconda copia: F29).
 *
 * Coperto: superblocchi, tabella snapshot, nodi del B-tree, blocchi delle estensioni PLAIN (CSUM), chunk PACKED (crc dei
 * byte memorizzati), dizionari. Gli estensioni INLINE stanno nei nodi. Non sono verificati i nodi e i dati creati dopo
 * l'ultimo commit (contati come saltati): al giro dopo.
 */
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/bio.h>
#include <linux/crc32c.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/gfp.h>
#include "hyperfs.h"

#define SCRUB_RUN 32u		/* blocchi per lettura */

struct scrub {
	struct super_block *sb;
	struct hfs_ioc_scrub io;
	struct hfs_scrub_err *err;
	struct page *pg[SCRUB_RUN];
	u64 root;
	struct hfs_key from;
	bool live, stop;
};

static void report(struct scrub *s, u32 type, u64 block, u64 obj, u64 off)
{
	s->io.errors++;
	if (s->io.nerr < s->io.nerr_max) {
		struct hfs_scrub_err *e = &s->err[s->io.nerr++];

		e->type = type;
		e->pad = 0;
		e->block = block;
		e->obj = obj;
		e->off = off;
	}
	pr_err_ratelimited("hyperfs: scrub: errore tipo %u, blocco %llu, oggetto %llu, offset %llu\n", type, block, obj, off);
}

/* Legge n <= SCRUB_RUN blocchi dal dispositivo nelle pagine di lavoro. */
static int raw_read(struct scrub *s, u64 start, u32 n)
{
	struct bio *bio = bio_alloc(s->sb->s_bdev, n, REQ_OP_READ, GFP_NOFS);
	u32 i;
	int ret;

	bio->bi_iter.bi_sector = start << (HFS_BLOCK_SHIFT - 9);
	for (i = 0; i < n; i++)
		__bio_add_page(bio, s->pg[i], HFS_BLOCK_SIZE, 0);
	ret = submit_bio_wait(bio);
	bio_put(bio);
	s->io.blocks += n;
	return ret;
}

static const u8 *page_data(struct scrub *s, u32 i)
{
	return page_address(s->pg[i]);
}

static bool node_ok(struct scrub *s, const u8 *d, u64 blocknr, int level)
{
	const struct hfs_node_header *h = (const void *)d;

	return le32_to_cpu(h->magic) == HFS_NODE_MAGIC && le64_to_cpu(h->blocknr) == blocknr &&
	       le32_to_cpu(h->csum) == crc32c(~0u, d + 4, HFS_BLOCK_SIZE - 4) && h->level < HFS_MAX_LEVEL &&
	       (level < 0 || h->level == level);
}

/* Cerca 'key' nell'albero con radice s->root (in cache: la verifica del disco e' a parte). */
static int find_item(struct scrub *s, const struct hfs_key *key, void *buf, u32 max, u32 *len)
{
	u64 b = s->root;
	int level = -1;

	for (;;) {
		struct buffer_head *bh = hfs_read_node(s->sb, b, level);
		const struct hfs_node_header *h;
		u32 n, i;

		if (IS_ERR(bh))
			return PTR_ERR(bh);
		h = (const void *)bh->b_data;
		n = le32_to_cpu(h->nritems);
		if (h->level) {
			const struct hfs_node_ptr *p = (const void *)(bh->b_data + sizeof(*h));

			for (i = 1; i < n && hfs_key_cmp(&p[i].key, key) <= 0; i++)
				;
			b = le64_to_cpu(p[i - 1].blocknr);
			level = h->level - 1;
			brelse(bh);
			continue;
		} else {
			const struct hfs_leaf_item *it = (const void *)(bh->b_data + sizeof(*h));
			int ret = -ENOENT;

			for (i = 0; i < n; i++) {
				u32 off, sz;

				if (hfs_key_cmp(&it[i].key, key))
					continue;
				off = le32_to_cpu(it[i].data_off);
				sz = le32_to_cpu(it[i].data_size);
				if ((u64)off + sz > HFS_BLOCK_SIZE || sz > max) {
					ret = -EUCLEAN;
				} else {
					memcpy(buf, bh->b_data + off, sz);
					*len = sz;
					ret = 0;
				}
				break;
			}
			brelse(bh);
			return ret;
		}
	}
}

/* Dati di un'estensione PLAIN contro il suo elemento CSUM. */
static void check_extent(struct scrub *s, u64 ino, u64 off, const struct hfs_file_extent *fe)
{
	struct hfs_sb_info *sbi = HFS_SB(s->sb);
	u64 phys = le64_to_cpu(fe->phys_block), nblk = le64_to_cpu(fe->nblocks), done = 0;
	struct hfs_key ck = hfs_mkkey(ino, HFS_CSUM_ITEM, off);
	__le32 *cs;
	u32 len = 0, i;

	if (!nblk || nblk > HFS_MAX_EXTENT_BLOCKS || phys < HFS_FIRST_DATA_BLOCK || phys + nblk > sbi->total_blocks) {
		report(s, HFS_SCRUB_DATA, phys, ino, off);
		return;
	}
	cs = kmalloc_array(HFS_MAX_EXTENT_BLOCKS, sizeof(*cs), GFP_NOFS);
	if (!cs)
		return;
	if (find_item(s, &ck, cs, HFS_MAX_EXTENT_BLOCKS * 4, &len) || len != nblk * 4) {
		report(s, HFS_SCRUB_DATA, phys, ino, off);
		goto out;
	}
	while (done < nblk) {
		u32 n = min_t(u64, SCRUB_RUN, nblk - done);

		if (raw_read(s, phys + done, n)) {
			report(s, HFS_SCRUB_IO, phys + done, ino, off + (done << HFS_BLOCK_SHIFT));
		} else {
			for (i = 0; i < n; i++)
				if (crc32c(~0u, page_data(s, i), HFS_BLOCK_SIZE) != le32_to_cpu(cs[done + i]))
					report(s, HFS_SCRUB_DATA, phys + done + i, ino, off + ((done + i) << HFS_BLOCK_SHIFT));
		}
		s->io.data_blocks += n;
		done += n;
		cond_resched();
	}
out:
	kfree(cs);
}

/* Controlla il crc di 'bytes' byte che iniziano a 'start' blocchi + 'off' byte. */
static void check_range(struct scrub *s, u32 type, u64 start, u32 off, u32 bytes, u32 want, u64 obj)
{
	struct hfs_sb_info *sbi = HFS_SB(s->sb);
	u64 first = start + (off >> HFS_BLOCK_SHIFT), pos;
	u32 in = off & (HFS_BLOCK_SIZE - 1), left = bytes, crc = ~0u;
	u32 nblk = (in + bytes + HFS_BLOCK_SIZE - 1) >> HFS_BLOCK_SHIFT;

	if (!bytes || nblk > SCRUB_RUN * 64 || first < HFS_FIRST_DATA_BLOCK || first + nblk > sbi->total_blocks) {
		report(s, type, first, obj, 0);
		return;
	}
	for (pos = 0; pos < nblk; ) {
		u32 n = min_t(u64, SCRUB_RUN, nblk - pos), i;

		if (raw_read(s, first + pos, n)) {
			report(s, HFS_SCRUB_IO, first + pos, obj, 0);
			return;
		}
		for (i = 0; i < n && left; i++) {
			u32 skip = pos + i ? 0 : in, take = min_t(u32, HFS_BLOCK_SIZE - skip, left);

			crc = crc32c(crc, page_data(s, i) + skip, take);
			left -= take;
		}
		pos += n;
	}
	if (crc != want)
		report(s, type, first, obj, 0);
}

static void check_item(struct scrub *s, const struct hfs_key *k, const u8 *d, u32 sz)
{
	u64 obj = le64_to_cpu(k->objectid), off = le64_to_cpu(k->offset);

	if (k->type == HFS_FILE_EXTENT_ITEM && sz >= sizeof(struct hfs_file_extent)) {
		const struct hfs_file_extent *fe = (const void *)d;

		if (fe->kind == HFS_EXT_PLAIN)
			check_extent(s, obj, off, fe);
	} else if (obj == HFS_CHUNK_OBJ && k->type == HFS_CHUNK_ITEM && sz == sizeof(struct hfs_chunk_item)) {
		const struct hfs_chunk_item *ci = (const void *)d;

		check_range(s, HFS_SCRUB_CHUNK, le64_to_cpu(ci->seg_start), le32_to_cpu(ci->seg_off), le32_to_cpu(ci->comp_len),
			    le32_to_cpu(ci->crc), off);
		s->io.chunks++;
	} else if (obj == HFS_CHUNK_OBJ && k->type == HFS_DICT_ITEM && sz == sizeof(struct hfs_dict_item)) {
		const struct hfs_dict_item *di = (const void *)d;

		check_range(s, HFS_SCRUB_DICT, le64_to_cpu(di->start), 0, le32_to_cpu(di->size), le32_to_cpu(di->crc), off);
		s->io.dicts++;
	}
}

/* Visita il sottoalbero da s->from; s->stop quando il budget e' finito (s->from = prima chiave non fatta). */
static void walk(struct scrub *s, u64 blocknr, int level, int depth)
{
	struct hfs_sb_info *sbi = HFS_SB(s->sb);
	const struct hfs_node_header *h;
	struct buffer_head *bh;
	u64 blk = HFS_BREF_BLK(blocknr), mirror = HFS_BREF_MIRROR(blocknr);
	bool fresh, ok[2] = { false, false };
	u32 n, i;
	int io_err = 0;

	if (depth >= HFS_MAX_LEVEL || s->stop)
		return;
	/* prima il disco (due copie), poi la vista in cache: cosi' un primario rovinato e' visto e riparato qui */
	if (raw_read(s, blk, 1))
		io_err = 1;
	else
		ok[0] = node_ok(s, page_data(s, 0), blk, level);
	if (mirror) {
		struct page *tmp = s->pg[0];

		s->pg[0] = s->pg[1];		/* la seconda copia nella seconda pagina */
		s->pg[1] = tmp;
		ok[1] = !raw_read(s, mirror, 1) && node_ok(s, page_data(s, 0), blk, level);
		tmp = s->pg[0];
		s->pg[0] = s->pg[1];
		s->pg[1] = tmp;
	}
	{
		struct buffer_head *c = sb_find_get_block(s->sb, blk);

		fresh = s->live && c && buffer_uptodate(c) &&
			le64_to_cpu(((const struct hfs_node_header *)c->b_data)->gen) > READ_ONCE(sbi->gen);
		brelse(c);
	}
	if (fresh) {
		s->io.skipped++;
	} else {
		if (io_err)
			report(s, HFS_SCRUB_IO, blk, 0, 0);
		else if (!ok[0])
			report(s, HFS_SCRUB_NODE, blk, 0, 0);
		if (mirror && !ok[1])
			report(s, HFS_SCRUB_NODE, mirror, 1, 0);		/* obj = 1: e' la copia */
		if (mirror && (ok[0] != ok[1]) && !sb_rdonly(s->sb)) {
			const u8 *good = ok[0] ? page_data(s, 0) : page_data(s, 1);

			if (!hfs_dup_rewrite(s->sb, ok[0] ? mirror : blk, good))
				s->io.repaired++;
		}
		s->io.nodes++;
	}
	bh = hfs_read_node(s->sb, blocknr, level);
	if (IS_ERR(bh))
		return;
	h = (const void *)bh->b_data;
	n = le32_to_cpu(h->nritems);
	if (h->level) {
		const struct hfs_node_ptr *p = (const void *)(bh->b_data + sizeof(*h));

		for (i = 0; i < n && !s->stop; i++) {
			if (i + 1 < n && hfs_key_cmp(&p[i + 1].key, &s->from) <= 0)
				continue;
			walk(s, le64_to_cpu(p[i].blocknr), h->level - 1, depth + 1);
		}
	} else {
		const struct hfs_leaf_item *it = (const void *)(bh->b_data + sizeof(*h));

		for (i = 0; i < n; i++) {
			u32 off = le32_to_cpu(it[i].data_off), sz = le32_to_cpu(it[i].data_size);

			if (hfs_key_cmp(&it[i].key, &s->from) < 0)
				continue;
			/* il budget vale dal secondo passo in poi: ogni chiamata avanza di almeno un elemento */
			if (s->io.blocks >= s->io.max_blocks && s->io.items) {
				s->from = it[i].key;
				s->stop = true;
				break;
			}
			if (!fresh && (u64)off + sz <= HFS_BLOCK_SIZE) {
				check_item(s, &it[i].key, (const u8 *)bh->b_data + off, sz);
			}
			s->io.items++;
			if (fatal_signal_pending(current)) {
				s->from = it[i].key;
				s->stop = true;
				break;
			}
		}
	}
	brelse(bh);
	cond_resched();
}

/* Superblocchi (due slot) e tabella degli snapshot. */
static void check_fixed(struct scrub *s)
{
	struct hfs_sb_info *sbi = HFS_SB(s->sb);
	u32 slot;

	for (slot = 0; slot < 2; slot++) {
		const struct hfs_super_block *d;

		if (raw_read(s, slot, 1)) {
			report(s, HFS_SCRUB_IO, slot, 0, 0);
			continue;
		}
		d = (const void *)page_data(s, 0);
		if (le64_to_cpu(d->magic) &&
		    le32_to_cpu(d->csum) != crc32c(~0u, page_data(s, 0) + 4, HFS_BLOCK_SIZE - 4))
			report(s, HFS_SCRUB_SUPER, slot, 0, 0);
	}
	if (sbi->snap_table) {
		u64 where[2] = { sbi->snap_table, sbi->snap_table_m };
		bool ok[2] = { false, false };
		u32 c;

		for (c = 0; c < 2 && where[c]; c++) {
			if (raw_read(s, where[c], 1)) {
				report(s, HFS_SCRUB_IO, where[c], c, 0);
				continue;
			}
			ok[c] = le32_to_cpu(*(const __le32 *)page_data(s, 0)) ==
				crc32c(~0u, page_data(s, 0) + 4, HFS_BLOCK_SIZE - 4);
			if (!ok[c])
				report(s, HFS_SCRUB_SNAPTABLE, where[c], c, 0);
		}
		if (where[1] && ok[0] != ok[1] && !sb_rdonly(s->sb) && !raw_read(s, where[ok[0] ? 0 : 1], 1) &&
		    !hfs_dup_rewrite(s->sb, where[ok[0] ? 1 : 0], page_data(s, 0)))
			s->io.repaired++;
	}
}

long hfs_scrub_ioctl(struct super_block *sb, void __user *arg)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct scrub *s;
	bool first;
	u32 i;
	int ret = -ENOMEM;

	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->sb = sb;
	if (copy_from_user(&s->io, arg, sizeof(s->io))) {
		ret = -EFAULT;
		goto out_s;
	}
	if (!s->io.max_blocks || s->io.nerr_max > 256 || !sbi->rw_ready) {
		ret = !sbi->rw_ready ? -EROFS : -EINVAL;
		goto out_s;
	}
	s->err = kcalloc(s->io.nerr_max ?: 1, sizeof(*s->err), GFP_KERNEL);
	if (!s->err)
		goto out_s;
	for (i = 0; i < SCRUB_RUN; i++) {
		s->pg[i] = alloc_page(GFP_KERNEL);
		if (!s->pg[i])
			goto out;
	}
	first = !s->io.from_obj && !s->io.from_off && !s->io.from_type;
	s->from.objectid = cpu_to_le64(s->io.from_obj);
	s->from.offset = cpu_to_le64(s->io.from_off);
	s->from.type = s->io.from_type;
	s->io.blocks = s->io.nodes = s->io.data_blocks = s->io.chunks = s->io.dicts = s->io.errors = s->io.skipped = s->io.items = s->io.repaired = 0;
	s->io.nerr = 0;
	s->io.done = 0;
	s->live = !s->io.snap_id;
	if (s->live && !sb_rdonly(sb)) {
		ret = hfs_commit(sb);		/* cosi' quasi tutto e' su disco */
		if (ret)
			goto out;
	}
	down_read(&sbi->tree_lock);
	ret = 0;
	if (s->live) {
		s->root = sbi->root_blocknr;
	} else {
		ret = -ENOENT;
		for (i = 0; i < sbi->snap_count; i++)
			if (le32_to_cpu(sbi->snaps[i].id) == s->io.snap_id) {
				s->root = le64_to_cpu(sbi->snaps[i].root_blocknr);
				ret = 0;
				break;
			}
	}
	if (!ret) {
		if (first && s->live)
			check_fixed(s);
		walk(s, s->root, -1, 0);
		s->io.done = !s->stop;
	}
	up_read(&sbi->tree_lock);
	if (ret)
		goto out;
	s->io.next_obj = le64_to_cpu(s->from.objectid);
	s->io.next_off = le64_to_cpu(s->from.offset);
	s->io.next_type = s->from.type;
	sbi->st_scrub_errors += s->io.errors;
	if (copy_to_user(u64_to_user_ptr(s->io.errbuf), s->err, s->io.nerr * sizeof(*s->err)) ||
	    copy_to_user(arg, &s->io, sizeof(s->io)))
		ret = -EFAULT;
out:
	for (i = 0; i < SCRUB_RUN; i++)
		if (s->pg[i])
			__free_page(s->pg[i]);
	kfree(s->err);
out_s:
	kfree(s);
	return ret;
}

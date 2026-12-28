// SPDX-License-Identifier: GPL-2.0-or-later
/* HyperFS: mappa offset logico -> blocchi fisici (estensioni PLAIN + checksum per blocco). */
#include <linux/slab.h>
#include "hyperfs.h"

struct ext {
	u64 lblk, nblk, phys;
	u32 *cs;			/* nblk checksum (nessuno se pre) */
	bool pre;			/* PREALLOC */
};

static int put_ext(struct super_block *sb, u64 ino, const struct ext *e)
{
	struct hfs_file_extent fe = { .kind = e->pre ? HFS_EXT_PREALLOC : HFS_EXT_PLAIN };
	struct hfs_key k = hfs_mkkey(ino, HFS_FILE_EXTENT_ITEM, e->lblk << HFS_BLOCK_SHIFT);
	int ret;

	fe.len = cpu_to_le64(e->nblk << HFS_BLOCK_SHIFT);
	fe.phys_block = cpu_to_le64(e->phys);
	fe.nblocks = cpu_to_le64(e->nblk);
	ret = hfs_item_replace(sb, &k, &fe, sizeof(fe));
	if (ret || e->pre)
		return ret;
	k = hfs_mkkey(ino, HFS_CSUM_ITEM, e->lblk << HFS_BLOCK_SHIFT);
	return hfs_item_replace(sb, &k, e->cs, e->nblk * 4);
}

static int del_ext(struct super_block *sb, u64 ino, u64 lblk)
{
	struct hfs_key k = hfs_mkkey(ino, HFS_FILE_EXTENT_ITEM, lblk << HFS_BLOCK_SHIFT);
	int ret = hfs_item_delete(sb, &k);

	if (ret)
		return ret;
	k = hfs_mkkey(ino, HFS_CSUM_ITEM, lblk << HFS_BLOCK_SHIFT);
	ret = hfs_item_delete(sb, &k);
	return ret == -ENOENT ? 0 : ret;	/* le estensioni inline non hanno CSUM */
}

/* Ultima estensione con inizio <= off (byte). 0 trovata (PLAIN o INLINE in *inl), -ENOENT altrimenti. */
static int get_ext_le(struct super_block *sb, u64 ino, u64 off, struct ext *e, bool *inl)
{
	struct hfs_cursor c;
	struct hfs_key key, want = hfs_mkkey(ino, HFS_FILE_EXTENT_ITEM, off), ck;
	const struct hfs_file_extent *fe;
	const void *data;
	u32 len, clen;
	int ret;

	*inl = false;
	hfs_cursor_init(&c, sb);
	ret = hfs_cursor_seek_le(&c, &want);
	if (!ret)
		ret = hfs_cursor_item(&c, &key, &data, &len);
	if (ret)
		goto out;
	if (le64_to_cpu(key.objectid) != ino || key.type != HFS_FILE_EXTENT_ITEM || len < sizeof(*fe)) {
		ret = -ENOENT;
		goto out;
	}
	fe = data;
	if (fe->kind == HFS_EXT_INLINE) {
		*inl = true;
		e->lblk = le64_to_cpu(key.offset) >> HFS_BLOCK_SHIFT;
		e->nblk = 0;
		goto out;
	}
	if ((fe->kind != HFS_EXT_PLAIN && fe->kind != HFS_EXT_PREALLOC) || le64_to_cpu(fe->nblocks) == 0 ||
	    le64_to_cpu(fe->nblocks) > HFS_MAX_EXTENT_BLOCKS) {
		pr_crit("hyperfs: estensione inattesa: inode %llu, tipo %u, blocchi %llu, offset %llu\n", (unsigned long long)ino, fe->kind,
			(unsigned long long)le64_to_cpu(fe->nblocks), (unsigned long long)le64_to_cpu(key.offset));
		ret = -EUCLEAN;
		goto out;
	}
	e->lblk = le64_to_cpu(key.offset) >> HFS_BLOCK_SHIFT;
	e->nblk = le64_to_cpu(fe->nblocks);
	e->phys = le64_to_cpu(fe->phys_block);
	e->pre = fe->kind == HFS_EXT_PREALLOC;
	if (e->pre)
		goto out;
	ck = hfs_mkkey(ino, HFS_CSUM_ITEM, le64_to_cpu(key.offset));
	hfs_cursor_release(&c);
	ret = hfs_item_get(sb, &ck, e->cs, HFS_MAX_EXTENT_BLOCKS * 4, &clen);
	if (!ret && clen != e->nblk * 4)
		ret = -EUCLEAN;
	return ret == -ENOENT ? -EUCLEAN : ret;
out:
	hfs_cursor_release(&c);
	return ret;
}

/* Scrive n blocchi PLAIN in un tratto che non ha estensioni, unendoli all'estensione precedente se contigua. */
static int put_merge(struct super_block *sb, u64 ino, u64 lblk, u64 phys, u32 n, u32 *crc)
{
	struct ext p, m = { .lblk = lblk, .nblk = n, .phys = phys, .cs = crc };
	bool inl;
	int ret;

	if (!lblk)
		return put_ext(sb, ino, &m);
	p.cs = kmalloc_array(HFS_MAX_EXTENT_BLOCKS, sizeof(u32), GFP_NOFS);
	if (!p.cs)
		return -ENOMEM;
	ret = get_ext_le(sb, ino, (lblk - 1) << HFS_BLOCK_SHIFT, &p, &inl);
	if (!ret && !inl && !p.pre && p.lblk + p.nblk == lblk && p.phys + p.nblk == phys &&
	    p.nblk + n <= HFS_MAX_EXTENT_BLOCKS) {
		memcpy(p.cs + p.nblk, crc, n * sizeof(u32));
		p.nblk += n;
		ret = put_ext(sb, ino, &p);
	} else if (!ret || ret == -ENOENT) {
		ret = put_ext(sb, ino, &m);
	}
	kfree(p.cs);
	return ret;
}

/*
 * Mappa il blocco logico lblk sul blocco fisico phys (appena allocato, con checksum crc).
 * Il blocco fisico precedente, se c'era, viene liberato (copy-on-write dei dati).
 */
int hfs_map_block(struct super_block *sb, struct inode *inode, u64 lblk, u64 phys, u32 crc)
{
	u64 ino = inode->i_ino;
	struct ext e, n;
	u32 *buf;
	bool inl;
	int ret;

	buf = kmalloc_array(2, HFS_MAX_EXTENT_BLOCKS * sizeof(u32), GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	e.cs = buf;
	n.cs = buf + HFS_MAX_EXTENT_BLOCKS;

	ret = get_ext_le(sb, ino, lblk << HFS_BLOCK_SHIFT, &e, &inl);
	if (ret && ret != -ENOENT)
		goto out;
	if (!ret && inl) {
		ret = -EUCLEAN;		/* un file inline non ha blocchi */
		goto out;
	}
	if (!ret && lblk < e.lblk + e.nblk) {
		/* sovrascrittura di un blocco mappato: spezza l'estensione */
		u64 old = e.phys + (lblk - e.lblk);
		u64 i = lblk - e.lblk;			/* blocchi a sinistra */
		u64 r = e.nblk - i - 1;			/* blocchi a destra */
		struct ext l = e, m, rt;

		/* sinistra o parte nuova hanno la chiave di e e la riscrivono; solo un prealloc va tolto prima */
		ret = e.pre ? del_ext(sb, ino, e.lblk) : 0;
		if (ret)
			goto out;
		m = (struct ext){ .lblk = lblk, .nblk = 1, .phys = phys, .cs = &crc };
		if (i) {
			l.nblk = i;
			ret = put_ext(sb, ino, &l);
			if (ret)
				goto out;
		}
		ret = e.pre ? put_merge(sb, ino, lblk, phys, 1, &crc) : put_ext(sb, ino, &m);
		if (ret)
			goto out;
		if (r) {
			rt = (struct ext){ .lblk = lblk + 1, .nblk = r, .phys = e.phys + i + 1, .cs = e.cs + i + 1, .pre = e.pre };
			ret = put_ext(sb, ino, &rt);
			if (ret)
				goto out;
		}
		if (old != phys)		/* uguali: scrittura in un blocco preallocato */
			hfs_free_block(sb, old);
		goto out;
	}
	if (!ret && !e.pre && e.lblk + e.nblk == lblk && e.phys + e.nblk == phys && e.nblk < HFS_MAX_EXTENT_BLOCKS) {
		e.cs[e.nblk] = crc;			/* prolunga l'estensione */
		e.nblk++;
		ret = put_ext(sb, ino, &e);
	} else {
		n = (struct ext){ .lblk = lblk, .nblk = 1, .phys = phys, .cs = &crc };
		ret = put_ext(sb, ino, &n);
	}
	if (!ret)
		inode->i_blocks += HFS_BLOCK_SIZE >> 9;
out:
	kfree(buf);
	return ret;
}

/*
 * Come hfs_map_block per 'n' blocchi logici consecutivi su blocchi fisici consecutivi (writeback a lotti): un solo
 * aggiornamento per estensione invece di uno per blocco. 'crc' ha n elementi.
 */
int hfs_map_blocks(struct super_block *sb, struct inode *inode, u64 lblk, u64 phys, u32 n, u32 *crc)
{
	u64 ino = inode->i_ino;
	struct ext e;
	bool inl;
	int ret = 0;

	e.cs = kmalloc_array(HFS_MAX_EXTENT_BLOCKS, sizeof(u32), GFP_NOFS);
	if (!e.cs)
		return -ENOMEM;
	while (n) {
		u32 k = min_t(u32, n, HFS_MAX_EXTENT_BLOCKS), j;

		/* l'ultima estensione che inizia entro [lblk, lblk+k): se inizia dopo lblk, ci si ferma prima di lei */
		for (;;) {
			ret = get_ext_le(sb, ino, (lblk + k - 1) << HFS_BLOCK_SHIFT, &e, &inl);
			if (ret && ret != -ENOENT)
				goto out;
			if (ret || inl || e.lblk <= lblk)
				break;
			k = e.lblk - lblk;
		}
		if (!ret && inl) {
			ret = -EUCLEAN;
			goto out;
		}
		if (!ret && lblk < e.lblk + e.nblk) {
			/* sovrascrittura: sinistra, parte nuova, destra */
			u64 i = lblk - e.lblk, old = e.phys + i, r;
			struct ext l = e, m, rt;

			k = min_t(u64, k, e.nblk - i);
			r = e.nblk - i - k;
			ret = e.pre ? del_ext(sb, ino, e.lblk) : 0;	/* stessa chiave: si riscrive */
			if (ret)
				goto out;
			m = (struct ext){ .lblk = lblk, .nblk = k, .phys = phys, .cs = crc };
			if (i) {
				l.nblk = i;
				ret = put_ext(sb, ino, &l);
				if (ret)
					goto out;
			}
			ret = put_ext(sb, ino, &m);
			if (ret)
				goto out;
			if (r) {
				rt = (struct ext){ .lblk = lblk + k, .nblk = r, .phys = old + k, .cs = e.cs + i + k, .pre = e.pre };
				ret = put_ext(sb, ino, &rt);
				if (ret)
					goto out;
			}
			for (j = 0; j < k; j++)
				if (old + j != phys + j)
					hfs_free_block(sb, old + j);
		} else {
			if (!ret && !e.pre && e.lblk + e.nblk == lblk && e.phys + e.nblk == phys && e.nblk < HFS_MAX_EXTENT_BLOCKS) {
				k = min_t(u32, k, HFS_MAX_EXTENT_BLOCKS - e.nblk);
				memcpy(e.cs + e.nblk, crc, k * sizeof(u32));
				e.nblk += k;
				ret = put_ext(sb, ino, &e);
			} else {
				struct ext m = { .lblk = lblk, .nblk = k, .phys = phys, .cs = crc };

				ret = put_ext(sb, ino, &m);
			}
			if (ret)
				goto out;
			inode->i_blocks += (u64)k * (HFS_BLOCK_SIZE >> 9);
		}
		lblk += k;
		phys += k;
		crc += k;
		n -= k;
	}
out:
	kfree(e.cs);
	return ret;
}

/* Elimina i blocchi con indice >= first. Restituisce quanti blocchi ha liberato. */
int hfs_truncate_extents(struct super_block *sb, u64 ino, u64 first, u64 *freed)
{
	struct ext e;
	u32 *buf;
	u64 i;
	bool inl;
	int ret = 0;

	*freed = 0;
	if (first == 0) {			/* file PACKED: via gli elementi e i riferimenti ai chunk */
		bool had;

		ret = hfs_packed_drop(sb, ino, &had);
		if (ret || had)
			return ret;
	}
	buf = kmalloc_array(HFS_MAX_EXTENT_BLOCKS, sizeof(u32), GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	e.cs = buf;
	for (;;) {
		ret = get_ext_le(sb, ino, U64_MAX & ~(u64)(HFS_BLOCK_SIZE - 1), &e, &inl);
		if (ret == -ENOENT) {
			ret = 0;
			break;
		}
		if (ret)
			break;
		if (inl) {
			if (first == 0)
				ret = del_ext(sb, ino, e.lblk);
			break;
		}
		if (e.lblk + e.nblk <= first)
			break;
		if (e.lblk >= first) {
			if (HFS_SB(sb)->drop_steps && (ret = hfs_make_room(sb, 4 * (u64)READ_ONCE(HFS_SB(sb)->tree_height) + 8)))
				break;
			for (i = 0; i < e.nblk; i++)
				hfs_free_block(sb, e.phys + i);
			*freed += e.nblk;
			ret = del_ext(sb, ino, e.lblk);
			if (ret)
				break;
			continue;
		}
		/* a cavallo: tieni i primi (first - e.lblk) blocchi */
		{
			u64 keep = first - e.lblk;

			for (i = keep; i < e.nblk; i++)
				hfs_free_block(sb, e.phys + i);
			*freed += e.nblk - keep;
			e.nblk = keep;
			ret = put_ext(sb, ino, &e);
		}
		break;
	}
	kfree(buf);
	return ret;
}

/* Blocco fisico e checksum atteso per il blocco logico lblk. tree_lock in lettura o scrittura. */
int hfs_lookup_block(struct super_block *sb, u64 ino, u64 lblk, u64 *phys, u32 *crc)
{
	struct ext e;
	u32 *buf;
	bool inl;
	int ret;

	buf = kmalloc_array(HFS_MAX_EXTENT_BLOCKS, sizeof(u32), GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	e.cs = buf;
	ret = get_ext_le(sb, ino, lblk << HFS_BLOCK_SHIFT, &e, &inl);
	if (!ret && (inl || e.pre || lblk >= e.lblk + e.nblk))
		ret = -ENOENT;
	if (!ret) {
		if (e.phys + (lblk - e.lblk) < HFS_FIRST_DATA_BLOCK ||
		    e.phys + e.nblk > HFS_SB(sb)->total_blocks) {
			ret = -EUCLEAN;
		} else {
			*phys = e.phys + (lblk - e.lblk);
			*crc = e.cs[lblk - e.lblk];
		}
	}
	kfree(buf);
	return ret;
}

/*
 * Tratto contiguo a partire da lblk: fino a 'max' blocchi fisici consecutivi con i loro checksum, un solo lookup.
 * -ENOENT = lblk e' un buco. tree_lock in lettura.
 */
int hfs_lookup_run(struct super_block *sb, u64 ino, u64 lblk, u32 max, u64 *phys, u32 *crc, u32 *n)
{
	struct ext e;
	bool inl;
	int ret;

	e.cs = kmalloc_array(HFS_MAX_EXTENT_BLOCKS, sizeof(u32), GFP_NOFS);
	if (!e.cs)
		return -ENOMEM;
	ret = get_ext_le(sb, ino, lblk << HFS_BLOCK_SHIFT, &e, &inl);
	if (!ret && (inl || e.pre || lblk >= e.lblk + e.nblk))
		ret = -ENOENT;
	if (!ret) {
		if (e.phys < HFS_FIRST_DATA_BLOCK || e.phys + e.nblk > HFS_SB(sb)->total_blocks) {
			ret = -EUCLEAN;
		} else {
			*n = min_t(u64, max, e.lblk + e.nblk - lblk);
			*phys = e.phys + (lblk - e.lblk);
			memcpy(crc, e.cs + (lblk - e.lblk), *n * sizeof(u32));
		}
	}
	kfree(e.cs);
	return ret;
}

/* ---- fallocate ---- */

/* Blocco fisico preallocato (e scrivibile sul posto) per lblk, 0 se non ce n'e'. tree_lock in lettura o scrittura. */
u64 hfs_prealloc_phys(struct super_block *sb, u64 ino, u64 lblk)
{
	struct ext e;
	bool inl;
	u64 phys = 0;

	e.cs = kmalloc_array(HFS_MAX_EXTENT_BLOCKS, sizeof(u32), GFP_NOFS);
	if (!e.cs)
		return 0;
	if (!get_ext_le(sb, ino, lblk << HFS_BLOCK_SHIFT, &e, &inl) && !inl && e.pre && lblk < e.lblk + e.nblk &&
	    e.phys >= HFS_FIRST_DATA_BLOCK && e.phys + e.nblk <= HFS_SB(sb)->total_blocks)
		phys = e.phys + (lblk - e.lblk);
	kfree(e.cs);
	return phys;
}

/* Il tratto che inizia a lblk: se e' mappato o no, e quanto e' lungo (al massimo fino a 'end'). tree_lock tenuto. */
int hfs_extent_span(struct super_block *sb, u64 ino, u64 lblk, u64 end, bool *mapped, u64 *n)
{
	struct hfs_key want = hfs_mkkey(ino, HFS_FILE_EXTENT_ITEM, (lblk + 1) << HFS_BLOCK_SHIFT), key;
	struct hfs_cursor c;
	struct ext e;
	bool inl;
	int ret;

	e.cs = kmalloc_array(HFS_MAX_EXTENT_BLOCKS, sizeof(u32), GFP_NOFS);
	if (!e.cs)
		return -ENOMEM;
	ret = get_ext_le(sb, ino, lblk << HFS_BLOCK_SHIFT, &e, &inl);
	kfree(e.cs);
	if (ret && ret != -ENOENT)
		return ret;
	if (!ret && !inl && lblk < e.lblk + e.nblk) {
		*mapped = true;
		*n = min(e.lblk + e.nblk, end) - lblk;
		return 0;
	}
	*mapped = false;
	*n = end - lblk;
	hfs_cursor_init(&c, sb);
	ret = hfs_cursor_seek_ge(&c, &want);
	if (!ret)
		ret = hfs_cursor_item(&c, &key, NULL, NULL);
	if (!ret && le64_to_cpu(key.objectid) == ino && key.type == HFS_FILE_EXTENT_ITEM)
		*n = min(le64_to_cpu(key.offset) >> HFS_BLOCK_SHIFT, end) - lblk;
	hfs_cursor_release(&c);
	return ret == -ENOENT ? 0 : ret;
}

/* Nuova estensione PREALLOC in un tratto vuoto (n <= HFS_MAX_EXTENT_BLOCKS). */
int hfs_insert_prealloc(struct super_block *sb, u64 ino, u64 lblk, u64 phys, u32 n)
{
	struct ext e = { .lblk = lblk, .nblk = n, .phys = phys, .pre = true };

	return put_ext(sb, ino, &e);
}

/*
 * Toglie la mappatura dei blocchi [first, end), un'estensione per volta dall'ultima. *freed = blocchi tolti. Con
 * -ENOSPC l'albero e' coerente e il buco e' fatto solo in parte.
 */
int hfs_punch_extents(struct super_block *sb, u64 ino, u64 first, u64 end, u64 *freed)
{
	struct ext e;
	bool inl;
	int ret = 0;

	*freed = 0;
	if (first >= end)
		return 0;
	e.cs = kmalloc_array(HFS_MAX_EXTENT_BLOCKS, sizeof(u32), GFP_NOFS);
	if (!e.cs)
		return -ENOMEM;
	for (;;) {
		u64 a, b, i, stop;

		ret = hfs_make_room(sb, 6 * (u64)READ_ONCE(HFS_SB(sb)->tree_height) + 8);
		if (ret)
			break;
		ret = get_ext_le(sb, ino, (end - 1) << HFS_BLOCK_SHIFT, &e, &inl);
		if (ret == -ENOENT) {
			ret = 0;
			break;
		}
		if (ret || inl || e.lblk + e.nblk <= first)
			break;
		a = max(e.lblk, first);
		b = min(e.lblk + e.nblk, end);
		stop = e.lblk + e.nblk;
		ret = del_ext(sb, ino, e.lblk);
		if (ret)
			break;
		for (i = a; i < b; i++)
			hfs_free_block(sb, e.phys + (i - e.lblk));
		*freed += b - a;
		if (stop > b) {			/* coda a destra */
			struct ext r = { .lblk = b, .nblk = stop - b, .phys = e.phys + (b - e.lblk),
					 .cs = e.cs + (b - e.lblk), .pre = e.pre };

			ret = put_ext(sb, ino, &r);
			if (ret)
				break;
		}
		if (e.lblk < a) {		/* coda a sinistra: non c'e' altro prima di first */
			e.nblk = a - e.lblk;
			ret = put_ext(sb, ino, &e);
			break;
		}
		if (a == first)
			break;
		end = a;
	}
	kfree(e.cs);
	return ret;
}

/* ---- reflink ---- */

/*
 * Un passo di clonazione: il primo tratto omogeneo (al massimo un'estensione) di [slb, slb + max) del file src compare in
 * dst a partire da dlb. Le estensioni PLAIN si condividono (stessi blocchi, checksum copiati); buchi e PREALLOC leggono
 * zeri e diventano un buco. *done = blocchi fatti. tree_lock in scrittura.
 */
int hfs_clone_step(struct super_block *sb, u64 src, struct inode *dst, u64 slb, u64 dlb, u64 max, u64 *done)
{
	struct ext e;
	u64 k, i, phys = 0, freed;
	bool inl, mapped, data = false;
	int ret;

	e.cs = kmalloc_array(HFS_MAX_EXTENT_BLOCKS, sizeof(u32), GFP_NOFS);
	if (!e.cs)
		return -ENOMEM;
	ret = get_ext_le(sb, src, slb << HFS_BLOCK_SHIFT, &e, &inl);
	if (ret && ret != -ENOENT)
		goto out;
	if (!ret && inl) {
		ret = -EUCLEAN;
		goto out;
	}
	if (!ret && slb < e.lblk + e.nblk) {
		k = min(e.lblk + e.nblk - slb, max);
		if (!e.pre) {
			data = true;
			phys = e.phys + (slb - e.lblk);
			if (phys < HFS_FIRST_DATA_BLOCK || phys + k > HFS_SB(sb)->total_blocks) {
				ret = -EUCLEAN;
				goto out;
			}
		}
	} else {
		ret = hfs_extent_span(sb, src, slb, slb + max, &mapped, &k);
		if (ret)
			goto out;
	}
	ret = hfs_punch_extents(sb, dst->i_ino, dlb, dlb + k, &freed);
	dst->i_blocks -= freed * (HFS_BLOCK_SIZE >> 9);
	if (ret)
		goto out;
	if (data) {
		for (i = 0; i < k && !ret; i++)
			ret = hfs_share_block(sb, phys + i);
		if (ret) {		/* l'ultimo e' fallito: si restituiscono quelli presi prima */
			for (i--; i-- > 0;)
				hfs_free_block(sb, phys + i);
			goto out;
		}
		ret = put_merge(sb, dst->i_ino, dlb, phys, k, e.cs + (slb - e.lblk));
		if (!ret)
			dst->i_blocks += k * (HFS_BLOCK_SIZE >> 9);
	}
	*done = k;
out:
	kfree(e.cs);
	return ret;
}

/* ---- scambio delle estensioni fra due inode ---- */

struct xitem {
	u8 type;
	u64 off;
	u32 len;
	u8 *data;
};

#define SWAP_MAX_ITEMS	8192

static void free_items(struct xitem *v, u32 n)
{
	while (n--)
		kfree(v[n].data);
	kvfree(v);
}

/* Legge tutti gli elementi FILE_EXTENT e CSUM di un inode. */
static int collect_items(struct super_block *sb, u64 ino, struct xitem **out, u32 *nout)
{
	struct hfs_cursor c;
	struct hfs_key key, want = hfs_mkkey(ino, HFS_FILE_EXTENT_ITEM, 0);
	struct xitem *v;
	u32 n = 0;
	int ret;

	v = kvcalloc(SWAP_MAX_ITEMS, sizeof(*v), GFP_NOFS);
	if (!v)
		return -ENOMEM;
	hfs_cursor_init(&c, sb);
	ret = hfs_cursor_seek_ge(&c, &want);
	while (!ret) {
		const void *data;
		u32 len;

		ret = hfs_cursor_item(&c, &key, &data, &len);
		if (ret)
			break;
		if (le64_to_cpu(key.objectid) != ino || key.type < HFS_FILE_EXTENT_ITEM || key.type > HFS_CSUM_ITEM)
			break;
		if (n >= SWAP_MAX_ITEMS || len > HFS_MAX_ITEM_DATA + 32) {
			ret = -EFBIG;
			break;
		}
		v[n].data = kmemdup(data, len, GFP_NOFS);
		if (!v[n].data) {
			ret = -ENOMEM;
			break;
		}
		v[n].type = key.type;
		v[n].off = le64_to_cpu(key.offset);
		v[n].len = len;
		n++;
		ret = hfs_cursor_next(&c);
	}
	hfs_cursor_release(&c);
	if (ret == -ENOENT)
		ret = 0;
	if (ret) {
		free_items(v, n);
		return ret;
	}
	*out = v;
	*nout = n;
	return 0;
}

static int put_items(struct super_block *sb, u64 ino, struct xitem *v, u32 n)
{
	u32 i;
	int ret;

	for (i = 0; i < n; i++) {
		struct hfs_key k = hfs_mkkey(ino, v[i].type, v[i].off);

		ret = hfs_item_insert(sb, &k, v[i].data, v[i].len);
		if (ret)
			return ret;
	}
	return 0;
}

static int del_items(struct super_block *sb, u64 ino, struct xitem *v, u32 n)
{
	u32 i;
	int ret;

	for (i = 0; i < n; i++) {
		struct hfs_key k = hfs_mkkey(ino, v[i].type, v[i].off);

		ret = hfs_item_delete(sb, &k);
		if (ret)
			return ret;
	}
	return 0;
}

int hfs_swap_extents(struct super_block *sb, u64 a, u64 b)
{
	struct xitem *va = NULL, *vb = NULL;
	u32 na = 0, nb = 0;
	int ret;

	if (hfs_avail_blocks(HFS_SB(sb)) < HFS_RESERVE_BLOCKS + 64)
		return -ENOSPC;
	ret = collect_items(sb, a, &va, &na);
	if (ret)
		return ret;
	ret = collect_items(sb, b, &vb, &nb);
	if (ret)
		goto out;
	ret = del_items(sb, a, va, na);
	if (!ret)
		ret = del_items(sb, b, vb, nb);
	if (!ret)
		ret = put_items(sb, a, vb, nb);
	if (!ret)
		ret = put_items(sb, b, va, na);
out:
	if (vb)
		free_items(vb, nb);
	free_items(va, na);
	return ret;
}

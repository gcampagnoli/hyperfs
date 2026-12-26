// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HyperFS: snapshot.
 *
 * Uno snapshot e' la radice del B-tree di un commit, tenuta in vita. Il B-tree e' COW: ogni modifica scrive nodi nuovi e
 * libera i vecchi solo dopo il commit, quindi basta NON liberare i blocchi raggiungibili da uno snapshot perche' il suo
 * stato resti intatto. snap_map = unione dei blocchi raggiungibili dagli snapshot (nodi, segmenti dei chunk, dizionari,
 * dati PLAIN); il commit libera un blocco solo se non e' in snap_map. La mappa non e' su disco: si ricostruisce al
 * montaggio visitando le radici (i sottoalberi condivisi, gia' marcati, si saltano).
 *
 * La tabella degli snapshot sta in un blocco proprio, fuori dall'albero, riscritto per intero a ogni modifica e puntato dal
 * superblocco: l'atto atomico e' la scrittura del superblocco. Creare e cancellare si fanno a volume sincronizzato.
 */
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/bitmap.h>
#include <linux/ktime.h>
#include <linux/writeback.h>
#include "hyperfs.h"

/* ------------------------------------------------------------------ montaggi di snapshot (impediscono l'eliminazione) */
static DEFINE_MUTEX(snap_mnt_lock);
static LIST_HEAD(snap_mounts);

void hfs_snap_mount_add(struct hfs_sb_info *sbi)
{
	mutex_lock(&snap_mnt_lock);
	list_add(&sbi->snap_node, &snap_mounts);
	mutex_unlock(&snap_mnt_lock);
}

void hfs_snap_mount_del(struct hfs_sb_info *sbi)
{
	mutex_lock(&snap_mnt_lock);
	if (!list_empty(&sbi->snap_node))
		list_del_init(&sbi->snap_node);
	mutex_unlock(&snap_mnt_lock);
}

static bool snap_mounted(struct super_block *sb, u32 id)
{
	struct hfs_sb_info *o;
	bool busy = false;

	mutex_lock(&snap_mnt_lock);
	list_for_each_entry(o, &snap_mounts, snap_node)
		if (o->snap_id == id && o->snap_dev == sb->s_bdev->bd_dev)
			busy = true;
	mutex_unlock(&snap_mnt_lock);
	return busy;
}

/* ------------------------------------------------------------------ tabella */
int hfs_snap_load(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct buffer_head *bh;
	struct hfs_snap_table *t;
	u64 ref = le64_to_cpu(sbi->disk.snap_table), blk = HFS_BREF_BLK(ref), mirror = HFS_BREF_MIRROR(ref);
	bool tried = false;
	u32 i, j, n;

	sbi->snap_table = 0;
	sbi->snap_table_m = 0;
	sbi->snap_count = 0;
	sbi->snap_next_id = 1;
	if (!blk) {
		return le32_to_cpu(sbi->disk.snap_count) ? -EUCLEAN : 0;
	}
	if (blk < HFS_FIRST_DATA_BLOCK || blk >= sbi->total_blocks || mirror >= sbi->total_blocks)
		return -EUCLEAN;
again:
	bh = sb_bread(sb, blk);
	if (!bh)
		return -EIO;
	t = (struct hfs_snap_table *)bh->b_data;
	n = le32_to_cpu(t->count);
	if (le32_to_cpu(t->magic) != HFS_SNAP_MAGIC || n > HFS_SNAP_MAX || n != le32_to_cpu(sbi->disk.snap_count) ||
	    le32_to_cpu(t->csum) != crc32c(~0u, bh->b_data + 4, HFS_BLOCK_SIZE - 4)) {
		brelse(bh);
		if (mirror && !tried) {		/* la copia: se e' buona la si riscrive sul primario */
			struct buffer_head *m = sb_bread(sb, mirror);
			const struct hfs_snap_table *mt = m ? (const void *)m->b_data : NULL;

			tried = true;
			if (mt && le32_to_cpu(mt->magic) == HFS_SNAP_MAGIC &&
			    le32_to_cpu(mt->csum) == crc32c(~0u, m->b_data + 4, HFS_BLOCK_SIZE - 4) &&
			    !hfs_dup_rewrite(sb, blk, m->b_data)) {
				brelse(m);
				atomic64_inc(&sbi->st_repaired);
				pr_warn("hyperfs: tabella degli snapshot riparata dalla copia\n");
				goto again;
			}
			brelse(m);
		}
		pr_err("hyperfs: tabella degli snapshot non valida (blocco %llu)\n", blk);
		return -EUCLEAN;
	}
	for (i = 0; i < n; i++) {
		struct hfs_snap_entry *e = &t->e[i];
		u64 root = le64_to_cpu(e->root_blocknr);

		if (HFS_BREF_BLK(root) < HFS_FIRST_DATA_BLOCK || HFS_BREF_BLK(root) >= sbi->total_blocks || e->name[HFS_SNAP_NAME - 1] ||
		    le32_to_cpu(e->id) >= le32_to_cpu(t->next_id) || !le32_to_cpu(e->id)) {
			brelse(bh);
			return -EUCLEAN;
		}
		for (j = 0; j < i; j++)
			if (t->e[j].id == e->id) {
				brelse(bh);
				return -EUCLEAN;
			}
		sbi->snaps[i] = *e;
	}
	sbi->snap_table = blk;
	sbi->snap_table_m = mirror;
	sbi->snap_count = n;
	sbi->snap_next_id = le32_to_cpu(t->next_id);
	brelse(bh);
	return 0;
}

static void snap_put_table(struct super_block *sb, u64 blk, u64 mirror)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct buffer_head *bh = sb_getblk(sb, blk);
	struct hfs_snap_table *t;

	if (!bh)
		return;
	lock_buffer(bh);
	memset(bh->b_data, 0, HFS_BLOCK_SIZE);
	t = (struct hfs_snap_table *)bh->b_data;
	t->magic = cpu_to_le32(HFS_SNAP_MAGIC);
	t->gen = cpu_to_le64(sbi->cur_gen);
	t->count = cpu_to_le32(sbi->snap_count);
	t->next_id = cpu_to_le32(sbi->snap_next_id);
	memcpy(t->e, sbi->snaps, sbi->snap_count * sizeof(t->e[0]));
	t->csum = cpu_to_le32(crc32c(~0u, bh->b_data + 4, HFS_BLOCK_SIZE - 4));
	set_buffer_uptodate(bh);
	unlock_buffer(bh);
	mark_buffer_dirty(bh);
	if (mirror) {
		struct buffer_head *m = sb_getblk(sb, mirror);

		if (m) {
			lock_buffer(m);
			memcpy(m->b_data, bh->b_data, HFS_BLOCK_SIZE);
			set_buffer_uptodate(m);
			unlock_buffer(m);
			mark_buffer_dirty(m);
			brelse(m);
		}
	}		/* il commit scrive tutti i buffer sporchi prima del superblocco */
	brelse(bh);
}

int hfs_snap_select(struct super_block *sb, const char *arg)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	unsigned long id;
	bool numeric = !kstrtoul(arg, 10, &id);
	u32 i;

	for (i = 0; i < sbi->snap_count; i++) {
		struct hfs_snap_entry *e = &sbi->snaps[i];

		if ((numeric && le32_to_cpu(e->id) == id) || (!numeric && !strcmp((char *)e->name, arg))) {
			sbi->snap_id = le32_to_cpu(e->id);
			sbi->root_blocknr = le64_to_cpu(e->root_blocknr);
			sbi->gen = le64_to_cpu(e->root_gen);
			return 0;
		}
	}
	return -ENOENT;
}

/* ------------------------------------------------------------------ blocchi raggiungibili */
static int map_range(struct super_block *sb, unsigned long *map, u64 b, u64 n)
{
	if (b < HFS_FIRST_DATA_BLOCK || !n || b + n > HFS_SB(sb)->total_blocks || b + n < b)
		return -EUCLEAN;
	bitmap_set(map, b, n);
	return 0;
}

/* Marca in map i blocchi raggiungibili da blocknr. Un nodo gia' marcato e' un sottoalbero condiviso gia' visitato. */
static int scan_snap_node(struct super_block *sb, unsigned long *map, u64 blocknr, int level, int depth)
{
	struct buffer_head *bh;
	struct hfs_node_header *h;
	u32 n, i;
	int ret = 0;

	if (depth >= HFS_MAX_LEVEL || HFS_BREF_BLK(blocknr) < HFS_FIRST_DATA_BLOCK || HFS_BREF_BLK(blocknr) >= HFS_SB(sb)->total_blocks ||
	    HFS_BREF_MIRROR(blocknr) >= HFS_SB(sb)->total_blocks)
		return -EUCLEAN;
	if (__test_and_set_bit(HFS_BREF_BLK(blocknr), map))
		return 0;
	if (HFS_BREF_MIRROR(blocknr))
		__set_bit(HFS_BREF_MIRROR(blocknr), map);
	bh = hfs_read_node(sb, blocknr, level);
	if (IS_ERR(bh))
		return PTR_ERR(bh);
	h = (struct hfs_node_header *)bh->b_data;
	n = le32_to_cpu(h->nritems);
	if (h->level) {
		struct hfs_node_ptr *p = (struct hfs_node_ptr *)(bh->b_data + sizeof(*h));

		for (i = 0; i < n && !ret; i++)
			ret = scan_snap_node(sb, map, le64_to_cpu(p[i].blocknr), h->level - 1, depth + 1);
	} else {
		struct hfs_leaf_item *it = (struct hfs_leaf_item *)(bh->b_data + sizeof(*h));

		for (i = 0; i < n && !ret; i++) {
			u32 off = le32_to_cpu(it[i].data_off), sz = le32_to_cpu(it[i].data_size);
			bool chunkobj = le64_to_cpu(it[i].key.objectid) == HFS_CHUNK_OBJ;

			if (off < sizeof(*h) + n * sizeof(*it) || (u64)off + sz > HFS_BLOCK_SIZE) {
				ret = -EUCLEAN;
				break;
			}
			if (it[i].key.type == HFS_SEGMENT_ITEM && chunkobj && sz == sizeof(struct hfs_segment_item)) {
				const struct hfs_segment_item *sg = (void *)(bh->b_data + off);

				ret = map_range(sb, map, le64_to_cpu(it[i].key.offset), le32_to_cpu(sg->nblocks));
			} else if (it[i].key.type == HFS_DICT_ITEM && chunkobj && sz == sizeof(struct hfs_dict_item)) {
				const struct hfs_dict_item *di = (void *)(bh->b_data + off);

				ret = map_range(sb, map, le64_to_cpu(di->start), le32_to_cpu(di->nblocks));
			} else if (it[i].key.type == HFS_FILE_EXTENT_ITEM && sz >= sizeof(struct hfs_file_extent)) {
				const struct hfs_file_extent *fe = (void *)(bh->b_data + off);

				if (fe->kind == HFS_EXT_PLAIN || fe->kind == HFS_EXT_PREALLOC)
					ret = map_range(sb, map, le64_to_cpu(fe->phys_block), le64_to_cpu(fe->nblocks));
			}
		}
	}
	brelse(bh);
	return ret;
}

static int scan_snaps_into(struct super_block *sb, unsigned long *map)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u32 i;
	int ret = 0;

	for (i = 0; i < sbi->snap_count && !ret; i++)
		ret = scan_snap_node(sb, map, le64_to_cpu(sbi->snaps[i].root_blocknr), -1, 0);
	return ret;
}

/* Al montaggio rw (dopo la scansione dell'albero vivo): snap_map, tabella e blocchi degli snapshot in used_map. */
int hfs_snap_prepare(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	int ret;

	if (!sbi->snap_count && !sbi->snap_table)
		return 0;
	sbi->snap_map = kvcalloc(BITS_TO_LONGS(sbi->total_blocks), sizeof(long), GFP_KERNEL);
	if (!sbi->snap_map)
		return -ENOMEM;
	ret = scan_snaps_into(sb, sbi->snap_map);
	if (ret) {
		pr_err("hyperfs: scansione degli snapshot fallita (%d)\n", ret);
		goto fail;
	}
	if (sbi->snap_table) {
		if (test_and_set_bit(sbi->snap_table, sbi->used_map) || test_bit(sbi->snap_table, sbi->snap_map) ||
		    (sbi->snap_table_m && test_and_set_bit(sbi->snap_table_m, sbi->used_map))) {
			ret = -EUCLEAN;
			goto fail;
		}
	}
	bitmap_or(sbi->used_map, sbi->used_map, sbi->snap_map, sbi->total_blocks);
	sbi->free_blocks = sbi->total_blocks - bitmap_weight(sbi->used_map, sbi->total_blocks);
	return 0;
fail:
	kvfree(sbi->snap_map);
	sbi->snap_map = NULL;
	return ret;
}

/* ------------------------------------------------------------------ operazioni */
static int snap_name_ok(const char *n)
{
	size_t l = strnlen(n, HFS_SNAP_NAME);

	if (!l || l >= HFS_SNAP_NAME)
		return 0;
	for (; *n; n++)
		if (*n == '/' || (unsigned char)*n < 0x20)
			return 0;
	return 1;
}

static void sync_before(struct super_block *sb)
{
	down_read(&sb->s_umount);
	sync_filesystem(sb);			/* pagine sporche scritte, albero committato */
	up_read(&sb->s_umount);
}

static int do_snap_create(struct super_block *sb, void __user *arg)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_ioc_snap s;
	struct hfs_snap_entry *e;
	u64 newb, oldb, newm, oldm;
	u32 i;
	int ret;

	if (copy_from_user(&s, arg, sizeof(s)))
		return -EFAULT;
	s.name[HFS_SNAP_NAME - 1] = 0;
	if (!snap_name_ok((char *)s.name))
		return -EINVAL;
	if (sb_rdonly(sb) || !sbi->rw_ready)
		return -EROFS;
	sync_before(sb);
	ret = hfs_begin_meta(sb);
	if (ret)
		return ret;
	ret = hfs_commit_locked(sb);		/* stato corrente tutto su disco: used_map = blocchi raggiungibili dall'albero */
	if (ret)
		goto out;
	ret = -EEXIST;
	for (i = 0; i < sbi->snap_count; i++)
		if (!strcmp((char *)sbi->snaps[i].name, (char *)s.name))
			goto out;
	ret = -EMFILE;
	if (sbi->snap_count >= HFS_SNAP_MAX)
		goto out;
	if (!sbi->snap_map) {
		ret = -ENOMEM;
		sbi->snap_map = kvcalloc(BITS_TO_LONGS(sbi->total_blocks), sizeof(long), GFP_KERNEL);
		if (!sbi->snap_map)
			goto out;
	}
	oldb = sbi->snap_table;
	oldm = sbi->snap_table_m;
	newb = hfs_alloc_block(sb);
	ret = -ENOSPC;
	if (!newb)
		goto out;
	newm = 0;
	if (sbi->dup) {
		newm = hfs_alloc_block_far(sb, newb + sbi->total_blocks / 2);
		if (!newm) {
			hfs_unalloc_run(sb, newb, 1);
			goto out;
		}
	}
	/* tutto cio' che l'albero raggiunge ora: e' used_map, meno i blocchi della tabella (nuova e vecchia), che non sono nell'albero */
	bitmap_or(sbi->snap_map, sbi->snap_map, sbi->used_map, sbi->total_blocks);
	__clear_bit(newb, sbi->snap_map);
	if (oldb)
		__clear_bit(oldb, sbi->snap_map);
	if (newm)
		__clear_bit(newm, sbi->snap_map);
	if (oldm)
		__clear_bit(oldm, sbi->snap_map);
	e = &sbi->snaps[sbi->snap_count];
	memset(e, 0, sizeof(*e));
	e->id = cpu_to_le32(sbi->snap_next_id);
	e->root_blocknr = cpu_to_le64(sbi->root_blocknr);
	e->root_gen = cpu_to_le64(sbi->gen);
	e->created_ns = cpu_to_le64(ktime_get_real_ns());
	memcpy(e->name, s.name, HFS_SNAP_NAME - 1);
	sbi->snap_count++;
	sbi->snap_next_id++;
	if (oldb)
		hfs_free_block(sb, oldb);
	if (oldm)
		hfs_free_block(sb, oldm);
	sbi->snap_table = newb;
	sbi->snap_table_m = newm;
	sbi->disk.feat_incompat |= cpu_to_le32(HFS_INCOMPAT_SNAPSHOT);
	snap_put_table(sb, newb, newm);
	ret = hfs_commit_locked(sb);		/* la scrittura del superblocco rende lo snapshot reale */
	if (ret)
		goto out;
	s.id = le32_to_cpu(e->id);
	s.root_blocknr = HFS_BREF_BLK(le64_to_cpu(e->root_blocknr));
	s.root_gen = le64_to_cpu(e->root_gen);
	s.created_ns = le64_to_cpu(e->created_ns);
out:
	hfs_end(sb);
	if (!ret && copy_to_user(arg, &s, sizeof(s)))
		ret = -EFAULT;
	return ret;
}

static int do_snap_delete(struct super_block *sb, void __user *arg)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	unsigned long *new_snap = NULL, *new_used = NULL;
	u64 newb = 0, oldb, newm, oldm;
	u32 id, i, idx = ~0u;
	int ret;

	if (get_user(id, (u32 __user *)arg))
		return -EFAULT;
	if (sb_rdonly(sb) || !sbi->rw_ready)
		return -EROFS;
	if (snap_mounted(sb, id))
		return -EBUSY;
	sync_before(sb);
	ret = hfs_begin_meta(sb);
	if (ret)
		return ret;
	ret = hfs_commit_locked(sb);
	if (ret)
		goto out;
	for (i = 0; i < sbi->snap_count; i++)
		if (le32_to_cpu(sbi->snaps[i].id) == id)
			idx = i;
	ret = -ENOENT;
	if (idx == ~0u)
		goto out;
	if (snap_mounted(sb, id)) {		/* montato mentre si sincronizzava */
		ret = -EBUSY;
		goto out;
	}
	/* mappe nuove calcolate PRIMA di cambiare lo stato: se la scansione fallisce non e' successo niente */
	ret = -ENOMEM;
	new_snap = kvcalloc(BITS_TO_LONGS(sbi->total_blocks), sizeof(long), GFP_KERNEL);
	new_used = kvcalloc(BITS_TO_LONGS(sbi->total_blocks), sizeof(long), GFP_KERNEL);
	if (!new_snap || !new_used)
		goto out;
	{
		u32 saved = sbi->snap_count;

		memmove(&sbi->snaps[idx], &sbi->snaps[idx + 1], (saved - idx - 1) * sizeof(sbi->snaps[0]));
		memset(&sbi->snaps[saved - 1], 0, sizeof(sbi->snaps[0]));
		sbi->snap_count = saved - 1;
		ret = scan_snaps_into(sb, new_snap);
		if (!ret) {
			bitmap_copy(new_used, new_snap, sbi->total_blocks);
			__set_bit(0, new_used);
			__set_bit(1, new_used);
			ret = scan_snap_node(sb, new_used, sbi->root_blocknr, -1, 0);
		}
		if (ret) {			/* l'elemento tolto e' sparito dall'array: la tabella (immutata) si rilegge dal disco */
			if (hfs_snap_load(sb))
				hfs_abort(sb, "tabella snapshot", ret);
			goto out;
		}
	}
	oldb = sbi->snap_table;
	oldm = sbi->snap_table_m;
	newm = 0;
	if (sbi->snap_count) {
		newb = hfs_alloc_block(sb);
		if (newb && sbi->dup) {
			newm = hfs_alloc_block_far(sb, newb + sbi->total_blocks / 2);
			if (!newm) {
				hfs_unalloc_run(sb, newb, 1);
				newb = 0;
			}
		}
		if (!newb) {
			ret = -ENOSPC;
			if (hfs_snap_load(sb))
				hfs_abort(sb, "tabella snapshot", ret);
			goto out;
		}
		snap_put_table(sb, newb, newm);
		__set_bit(newb, new_used);
		if (newm)
			__set_bit(newm, new_used);
	}
	if (oldb)
		hfs_free_block(sb, oldb);
	if (oldm)
		hfs_free_block(sb, oldm);
	sbi->snap_table = newb;
	sbi->snap_table_m = newm;
	sbi->txn_dirty = true;
	/* il superblocco che toglie lo snapshot deve gia' contare i soli blocchi che restano: un crash subito dopo non
	 * deve trovare used_blocks piu' alto di quanto gli alberi referenziano */
	sbi->commit_used = bitmap_weight(new_used, sbi->total_blocks);
	ret = hfs_commit_locked(sb);		/* da qui lo snapshot non esiste piu' su disco */
	sbi->commit_used = 0;
	if (ret)
		goto out;
	/* i blocchi raggiungibili solo da quello snapshot tornano liberi */
	bitmap_copy(sbi->used_map, new_used, sbi->total_blocks);
	sbi->free_blocks = sbi->total_blocks - bitmap_weight(sbi->used_map, sbi->total_blocks);
	kvfree(sbi->snap_map);
	sbi->snap_map = new_snap;
	new_snap = NULL;
	if (!sbi->snap_count) {
		kvfree(sbi->snap_map);
		sbi->snap_map = NULL;
	}
out:
	hfs_end(sb);
	kvfree(new_snap);
	kvfree(new_used);
	return ret;
}

static int do_snap_list(struct super_block *sb, void __user *arg)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_ioc_snap_list l;
	struct hfs_ioc_snap *out;
	u32 i, n;
	int ret = 0;

	if (copy_from_user(&l, arg, sizeof(l)))
		return -EFAULT;
	if (l.max > HFS_SNAP_MAX)
		l.max = HFS_SNAP_MAX;
	out = kcalloc(HFS_SNAP_MAX, sizeof(*out), GFP_KERNEL);
	if (!out)
		return -ENOMEM;
	down_read(&sbi->tree_lock);
	l.total = sbi->snap_count;
	n = min(l.max, sbi->snap_count);
	for (i = 0; i < n; i++) {
		struct hfs_snap_entry *e = &sbi->snaps[i];

		out[i].id = le32_to_cpu(e->id);
		out[i].root_blocknr = HFS_BREF_BLK(le64_to_cpu(e->root_blocknr));
		out[i].root_gen = le64_to_cpu(e->root_gen);
		out[i].created_ns = le64_to_cpu(e->created_ns);
		memcpy(out[i].name, e->name, HFS_SNAP_NAME);
	}
	up_read(&sbi->tree_lock);
	l.nret = n;
	if ((n && copy_to_user(u64_to_user_ptr(l.buf), out, n * sizeof(*out))) || copy_to_user(arg, &l, sizeof(l)))
		ret = -EFAULT;
	kfree(out);
	return ret;
}

long hfs_snap_ioctl(struct super_block *sb, unsigned int cmd, void __user *arg)
{
	switch (cmd) {
	case HYPERFS_IOC_SNAP_CREATE:
		return do_snap_create(sb, arg);
	case HYPERFS_IOC_SNAP_DELETE:
		return do_snap_delete(sb, arg);
	case HYPERFS_IOC_SNAP_LIST:
		return do_snap_list(sb, arg);
	}
	return -ENOTTY;
}

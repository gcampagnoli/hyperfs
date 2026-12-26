// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Disposizione fisica dei nodi foglia del B-tree (F26).
 *
 * Il B-tree e' COW: una modifica porta la foglia in un blocco nuovo (next-fit), quindi dopo molte transazioni scorrere le
 * chiavi in ordine significa saltare fra blocchi lontani. Su disco rotante ogni salto e' una ricerca. Qui si misura la
 * frammentazione e si riportano le foglie, in ordine di chiave, in una zona libera contigua. Il kernel non decide
 * quando: e' un meccanismo a passi limitati; la politica (soglia, ora, ritmo) e' del demone.
 *
 * Il passo riusa la normale copia dei nodi (cow_seek): impostando il punto di partenza dell'allocatore su una zona
 * libera, le foglie copiate in ordine di chiave vi finiscono una dopo l'altra (e i nodi interni del percorso, prima del
 * primo figlio che li tocca). Tutto avviene in una transazione ordinaria: un arresto a meta' lascia l'ultimo commit.
 */
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/sched/signal.h>
#include "hyperfs.h"

static void key_succ(struct hfs_key *k)
{
	u64 off = le64_to_cpu(k->offset) + 1;

	if (off) {
		k->offset = cpu_to_le64(off);
		return;
	}
	k->offset = 0;
	if (++k->type) /* 8 bit: si e' azzerato solo se era 255 */
		return;
	k->objectid = cpu_to_le64(le64_to_cpu(k->objectid) + 1);
}

/* Zona libera: la prima di almeno 'want' blocchi, altrimenti la piu' lunga trovata. */
static u64 find_region(struct hfs_sb_info *sbi, u64 want, u64 *len)
{
	u64 pos = HFS_FIRST_DATA_BLOCK, best = 0, bestlen = 0;

	while (pos < sbi->total_blocks) {
		u64 s = find_next_zero_bit(sbi->used_map, sbi->total_blocks, pos), e;

		if (s >= sbi->total_blocks)
			break;
		e = find_next_bit(sbi->used_map, sbi->total_blocks, s);
		if (e - s > bestlen) {
			best = s;
			bestlen = e - s;
			if (bestlen >= want)
				break;
		}
		pos = e;
	}
	*len = bestlen;
	return best;
}

long hfs_tree_ioctl(struct super_block *sb, void __user *arg)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_ioc_tree_layout io;
	struct hfs_cursor c;
	struct hfs_key from, last;
	u64 blk, prev, rstart = 0, rlen = 0, rend = 0;
	bool measure, cur;
	u32 limit = 0;
	int ret = 0;

	if (copy_from_user(&io, arg, sizeof(io)))
		return -EFAULT;
	measure = io.flags & HFS_TREE_MEASURE;
	if (io.flags & ~HFS_TREE_MEASURE)
		return -EINVAL;
	memset(&from, 0, sizeof(from));
	from.objectid = cpu_to_le64(io.from_obj);
	from.offset = cpu_to_le64(io.from_off);
	from.type = io.from_type;
	prev = io.prev_blk;
	io.leaves = io.runs = io.seek_blocks = io.moved = io.kept = io.region_start = io.region_len = 0;
	io.done = 0;
	if (measure) {
		down_read(&sbi->tree_lock);
	} else {
		if (!io.max_moves)
			return -EINVAL;
		if (sb_rdonly(sb) || !sbi->rw_ready)
			return -EROFS;
		ret = hfs_begin(sb);
		if (ret)
			return ret;
		/* spazio: una foglia per spostamento piu' i nodi interni dei percorsi, entro cio' che resta oltre le riserve */
		limit = io.max_moves;
		if (hfs_avail_blocks(sbi) < HFS_RESERVE_BLOCKS + 16) {
			ret = -ENOSPC;
			goto out;
		}
		limit = min_t(u64, limit, (hfs_avail_blocks(sbi) - HFS_RESERVE_BLOCKS) / 2);
		rstart = find_region(sbi, (u64)limit + limit / 16 + 8, &rlen);
		if (rlen < 16) {
			ret = -ENOSPC;
			goto out;
		}
		limit = min_t(u64, limit, (rlen - 8) * 16 / 17);
		rend = rstart + rlen;
		sbi->alloc_hint = rstart;
		io.region_start = rstart;
		io.region_len = rlen;
	}
	hfs_cursor_init(&c, sb);
	for (;;) {
		ret = hfs_leaf_at(&c, &from, &blk, &last, &cur);
		if (ret == -ENOENT) {
			ret = 0;
			io.done = 1;
			break;
		}
		if (ret)
			break;
		hfs_cursor_release(&c);
		if (!measure && !cur && blk != prev + 1) {
			/* una foglia che inizia una sequenza gia' contigua (la successiva e' nel blocco dopo) resta dov'e':
			 * spostarla romperebbe una sequenza buona e il riordino non sarebbe idempotente */
			struct hfs_key nk = last, nlast;
			u64 nblk;
			bool ncur;

			key_succ(&nk);
			if (!hfs_leaf_at(&c, &nk, &nblk, &nlast, &ncur)) {
				hfs_cursor_release(&c);
				if (nblk == blk + 1)
					goto keep;
			}

			if (io.moved >= limit || sbi->alloc_hint + 8 > rend)
				break;		/* batch pieno: si riprende da 'from' (la foglia non e' ancora stata vista) */
			ret = hfs_leaf_touch(&c, &last);
			if (ret)
				break;
			ret = hfs_leaf_at(&c, &last, &blk, &last, &cur);	/* nuova posizione */
			if (ret)
				break;
			hfs_cursor_release(&c);
			io.moved++;
		} else if (!measure) {
keep:
			io.kept++;
		}
		io.leaves++;
		if (prev && blk != prev + 1)
			io.runs++;
		else if (!prev)
			io.runs++;
		if (prev)
			io.seek_blocks += blk > prev ? blk - prev : prev - blk;
		prev = blk;
		from = last;
		key_succ(&from);
		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			break;
		}
		cond_resched();
	}
	hfs_cursor_release(&c);
out:
	io.prev_blk = prev;
	io.next_obj = le64_to_cpu(from.objectid);
	io.next_off = le64_to_cpu(from.offset);
	io.next_type = from.type;
	io.nodes = sbi->tree_nodes;
	if (measure) {
		up_read(&sbi->tree_lock);
	} else {
		hfs_end(sb);
		if (!ret)
			ret = hfs_commit(sb);
	}
	if (!ret && copy_to_user(arg, &io, sizeof(io)))
		ret = -EFAULT;
	return ret;
}

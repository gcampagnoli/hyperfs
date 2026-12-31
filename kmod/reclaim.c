// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Cancellazione differita (parametro lazy_delete, acceso di default). L'unlink toglie la voce e azzera nlink; alla
 * chiusura dell'ultimo riferimento l'inode non viene eliminato subito ma messo in coda, e un lavoro in background
 * elimina estensioni, riferimenti ai chunk ed elemento inode in ordine di numero: quando le voci di piu' inode stanno
 * nella stessa foglia si tolgono con una sola discesa.
 * Sul disco l'inode in coda e' un normale orfano: dopo un crash lo recupera il montaggio successivo.
 * Il lavoro aspetta che le cancellazioni si fermino, per non contendere loro tree_lock: parte lo stesso se la coda e'
 * a meta' o la voce piu' vecchia aspetta da troppo.
 * sync, smontaggio e mancanza di spazio aspettano che la coda sia svuotata.
 */
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/workqueue.h>
#include "hyperfs.h"

#define HFS_RECLAIM_PASSES	8		/* foglie (o inode non in blocco) per presa di tree_lock */
#define HFS_RECLAIM_MAX		(1 << 19)	/* oltre, si torna a eliminare subito: coda limitata */
#define HFS_RECLAIM_DELAY	(HZ / 20)	/* quiete richiesta dopo l'ultima cancellazione */
#define HFS_RECLAIM_AGE		(5 * HZ)	/* oltre, si elimina anche senza quiete */

static bool lazy_delete = true;
module_param(lazy_delete, bool, 0644);
MODULE_PARM_DESC(lazy_delete, "elimina in background gli inode cancellati (predefinito: si)");

struct hfs_reclaim_ent {
	struct llist_node node;
	u64 ino;
};

/* Elimina gli elementi di un inode senza piu' nomi. tree_lock in scrittura, preso con hfs_begin_free. */
int hfs_destroy_inode_items(struct super_block *sb, u64 ino)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_key key = hfs_mkkey(ino, HFS_INODE_ITEM, 0);
	u64 freed;
	bool fresh;
	int ret;

	fresh = hfs_defer_forget(sb, ino);
	ret = hfs_drop_objects_leaf(sb, &ino, 1);
	if (ret)
		return ret < 0 ? ret : 0;
	sbi->drop_steps = true;
	ret = hfs_stage_drop(sb, ino);		/* archiviazione a campate lasciata a meta' */
	if (!ret)
		ret = hfs_truncate_extents(sb, ino, 0, &freed);
	if (!ret)
		ret = hfs_make_room(sb, 4 * (u64)READ_ONCE(sbi->tree_height) + 8);
	if (!ret)
		ret = hfs_drop_aux_items(sb, ino);
	if (!ret)
		ret = hfs_item_delete(sb, &key);
	sbi->drop_steps = false;
	if (ret == -ENOENT && fresh)	/* cancellato prima di entrare nell'albero */
		ret = 0;
	return ret;
}

static int cmp_ino(const void *a, const void *b)
{
	u64 x = *(const u64 *)a, y = *(const u64 *)b;

	return x < y ? -1 : x > y;
}

/*
 * Elimina gli inode di un elenco ordinato: una discesa per foglia per quelli che si prestano, gli altri uno per volta.
 * tree_lock si rilascia ogni HFS_RECLAIM_PASSES passi.
 */
static void reclaim_sorted(struct hfs_sb_info *sbi, const u64 *inos, u32 nr)
{
	struct super_block *sb = sbi->sb;
	bool locked = false;
	u32 i = 0, k;
	int pass = 0, ret;

	while (i < nr) {
		if (!locked) {
			locked = !hfs_begin_free(sb);
			if (!locked)		/* gli inode restano orfani sul disco */
				break;
		}
		ret = hfs_drop_objects_leaf(sb, inos + i, nr - i);
		if (ret > 0) {
			for (k = 0; k < ret; k++)
				hfs_defer_forget(sb, inos[i + k]);
		} else {
			if (!ret)
				ret = hfs_destroy_inode_items(sb, inos[i]);
			if (ret == -ENOSPC)
				pr_warn("hyperfs: inode %llu non eliminato per mancanza di spazio, resta orfano\n",
					(unsigned long long)inos[i]);
			else if (ret && ret != -ENOENT)
				hfs_abort(sb, "eliminazione differita", ret);
			ret = 1;
		}
		i += ret;
		atomic_sub(ret, &sbi->reclaim_pending);
		if (++pass % HFS_RECLAIM_PASSES == 0) {
			hfs_end(sb);
			locked = false;
			cond_resched();
		}
	}
	if (locked)
		hfs_end(sb);
	atomic_sub(nr - i, &sbi->reclaim_pending);
}

static void hfs_reclaim_work(struct work_struct *w)
{
	struct hfs_sb_info *sbi = container_of(to_delayed_work(w), struct hfs_sb_info, reclaim_work);
	struct llist_node *list;
	struct hfs_reclaim_ent *e, *tmp;
	u32 nr = 0, i = 0;
	u64 *inos;

	if (!atomic_read(&sbi->reclaim_urgent) && atomic_read(&sbi->reclaim_pending) < HFS_RECLAIM_MAX / 2 &&
	    time_before(jiffies, READ_ONCE(sbi->reclaim_last) + HFS_RECLAIM_DELAY) &&
	    time_before(jiffies, READ_ONCE(sbi->reclaim_first) + HFS_RECLAIM_AGE)) {
		queue_delayed_work(system_unbound_wq, &sbi->reclaim_work, HFS_RECLAIM_DELAY);
		return;
	}
	list = llist_reverse_order(llist_del_all(&sbi->reclaim_list));
	llist_for_each_entry(e, list, node)
		nr++;
	if (!nr)
		return;
	/* ordinati per numero: i file creati insieme stanno nelle stesse foglie */
	inos = kvmalloc_array(nr, sizeof(*inos), GFP_NOFS);
	llist_for_each_entry_safe(e, tmp, list, node) {
		if (inos)
			inos[i++] = e->ino;
		else
			reclaim_sorted(sbi, &e->ino, 1);	/* senza memoria per l'elenco: uno per volta */
		kfree(e);
	}
	if (inos) {
		sort(inos, nr, sizeof(*inos), cmp_ino, NULL);
		reclaim_sorted(sbi, inos, nr);
		kvfree(inos);
	}
}

/* Vero se l'eliminazione e' stata presa in carico; falso: il chiamante elimina subito. */
bool hfs_reclaim_queue(struct super_block *sb, u64 ino)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_reclaim_ent *e;

	if (!READ_ONCE(lazy_delete) || atomic_read(&sbi->reclaim_pending) >= HFS_RECLAIM_MAX)
		return false;
	e = kmalloc(sizeof(*e), GFP_NOFS);
	if (!e)
		return false;
	e->ino = ino;
	atomic_inc(&sbi->reclaim_pending);
	WRITE_ONCE(sbi->reclaim_last, jiffies);
	if (llist_add(&e->node, &sbi->reclaim_list))	/* la coda era vuota */
		WRITE_ONCE(sbi->reclaim_first, jiffies);
	queue_delayed_work(system_unbound_wq, &sbi->reclaim_work, HFS_RECLAIM_DELAY);
	return true;
}

/* Aspetta l'eliminazione di quanto e' in coda. Senza tree_lock. Vero se c'era qualcosa. */
bool hfs_reclaim_drain(struct hfs_sb_info *sbi)
{
	if (!atomic_read(&sbi->reclaim_pending))
		return false;
	atomic_inc(&sbi->reclaim_urgent);
	mod_delayed_work(system_unbound_wq, &sbi->reclaim_work, 0);
	flush_delayed_work(&sbi->reclaim_work);
	atomic_dec(&sbi->reclaim_urgent);
	return true;
}

void hfs_reclaim_init(struct hfs_sb_info *sbi)
{
	init_llist_head(&sbi->reclaim_list);
	atomic_set(&sbi->reclaim_pending, 0);
	atomic_set(&sbi->reclaim_urgent, 0);
	INIT_DELAYED_WORK(&sbi->reclaim_work, hfs_reclaim_work);
}

/* Solo in chiusura: cio' che resta (montaggio fallito) rimane orfano sul disco. */
void hfs_reclaim_exit(struct hfs_sb_info *sbi)
{
	struct hfs_reclaim_ent *e, *tmp;

	cancel_delayed_work_sync(&sbi->reclaim_work);
	llist_for_each_entry_safe(e, tmp, llist_del_all(&sbi->reclaim_list), node)
		kfree(e);
}

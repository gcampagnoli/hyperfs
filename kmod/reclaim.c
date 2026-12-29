// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Cancellazione differita (parametro lazy_delete, acceso di default). L'unlink toglie la voce e azzera nlink; alla
 * chiusura dell'ultimo riferimento l'inode non viene eliminato subito ma messo in coda, e un lavoro in background
 * elimina estensioni, riferimenti ai chunk ed elemento inode a lotti, con una sola presa di tree_lock per lotto.
 * Sul disco l'inode in coda e' un normale orfano: dopo un crash lo recupera il montaggio successivo.
 * Il lavoro aspetta che le cancellazioni si fermino, per non contendere loro tree_lock: parte lo stesso se la coda e'
 * a meta' o la voce piu' vecchia aspetta da troppo.
 * sync, smontaggio e mancanza di spazio aspettano che la coda sia svuotata.
 */
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include "hyperfs.h"

#define HFS_RECLAIM_BATCH	32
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
	int ret;

	hfs_defer_forget(sb, ino);
	ret = hfs_drop_object_leaf(sb, ino);
	if (ret <= 0)
		return ret;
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
	return ret;
}

static void hfs_reclaim_work(struct work_struct *w)
{
	struct hfs_sb_info *sbi = container_of(to_delayed_work(w), struct hfs_sb_info, reclaim_work);
	struct super_block *sb = sbi->sb;
	struct llist_node *list;
	struct hfs_reclaim_ent *e, *tmp;
	bool locked = false;
	int n = 0;

	if (!atomic_read(&sbi->reclaim_urgent) && atomic_read(&sbi->reclaim_pending) < HFS_RECLAIM_MAX / 2 &&
	    time_before(jiffies, READ_ONCE(sbi->reclaim_last) + HFS_RECLAIM_DELAY) &&
	    time_before(jiffies, READ_ONCE(sbi->reclaim_first) + HFS_RECLAIM_AGE)) {
		queue_delayed_work(system_unbound_wq, &sbi->reclaim_work, HFS_RECLAIM_DELAY);
		return;
	}
	list = llist_reverse_order(llist_del_all(&sbi->reclaim_list));
	llist_for_each_entry_safe(e, tmp, list, node) {
		int ret;

		if (!locked)
			locked = !hfs_begin_free(sb);	/* se fallisce l'inode resta orfano sul disco */
		if (locked) {
			ret = hfs_destroy_inode_items(sb, e->ino);
			if (ret == -ENOSPC)
				pr_warn("hyperfs: inode %llu non eliminato per mancanza di spazio, resta orfano\n",
					(unsigned long long)e->ino);
			else if (ret && ret != -ENOENT)
				hfs_abort(sb, "eliminazione differita", ret);
			if (++n % HFS_RECLAIM_BATCH == 0) {
				hfs_end(sb);
				locked = false;
				cond_resched();
			}
		}
		kfree(e);
		atomic_dec(&sbi->reclaim_pending);
	}
	if (locked)
		hfs_end(sb);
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

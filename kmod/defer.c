// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Inode differiti (parametro lazy_inode, acceso di default). L'aggiornamento del contenuto di un inode che nell'albero
 * esiste gia' (cartella genitore di una modifica, write_inode) non scende nell'albero: l'elemento nuovo resta in memoria,
 * uno per inode, e il commit lo scrive prima di chiudere la transazione. Il commit e' atomico, quindi su disco va lo
 * stato finale; fill_inode legge prima da qui.
 * Regole: chi scrive subito l'elemento INODE, o elimina l'inode, toglie la voce in attesa (tree_lock in scrittura).
 * Con poco spazio non si differisce, e le voci in attesa si scaricano mentre di spazio ce n'e' ancora.
 */
#include <linux/module.h>
#include <linux/slab.h>
#include "hyperfs.h"

#define HFS_DEFER_MAX	262144		/* oltre, si scrive subito: memoria e durata dello scarico limitate */

static bool lazy_inode = true;
module_param(lazy_inode, bool, 0644);
MODULE_PARM_DESC(lazy_inode, "scrive al commit gli inode di cartelle e write_inode (predefinito: si)");

struct hfs_deferred {
	spinlock_t lock;	/* item e stats: con tree_lock in lettura possono scrivere in due (unlink e writeback) */
	bool has_item, has_stats;
	bool fresh;		/* l'elemento INODE non e' ancora nell'albero: va inserito, non aggiornato */
	struct hfs_inode_item item;
	struct hfs_stats_item stats;
};

/* Spazio per scaricare tutte le voci piu' una: al piu' il percorso di ognuna, mai piu' dei nodi dell'albero. */
static bool defer_room(struct hfs_sb_info *sbi)
{
	u64 n = atomic_read(&sbi->defer_count) + atomic_read(&sbi->rm_count) + atomic_read(&sbi->lc_count) + 1, h = READ_ONCE(sbi->tree_height) ?: 4;
	u64 need = 2 * min(n * h, READ_ONCE(sbi->tree_nodes) + h) + 1024;

	return hfs_avail_blocks(sbi) > (sbi->dup ? 2 : 1) * need + HFS_RESERVE_BLOCKS;
}

static struct hfs_deferred *defer_find(struct hfs_sb_info *sbi, u64 ino)
{
	return xa_load(&sbi->deferred, ino);
}

/* La voce dell'inode, creata se serve. NULL: il chiamante scrive subito. */
static struct hfs_deferred *defer_entry(struct super_block *sb, u64 ino)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_deferred *d = defer_find(sbi, ino), *old;

	if (!READ_ONCE(lazy_inode) || !defer_room(sbi))
		return NULL;
	if (d)
		return d;
	if (atomic_read(&sbi->defer_count) >= HFS_DEFER_MAX)
		return NULL;
	d = kzalloc(sizeof(*d), GFP_NOFS);
	if (!d)
		return NULL;
	spin_lock_init(&d->lock);
	old = xa_cmpxchg(&sbi->deferred, ino, NULL, d, GFP_NOFS);
	if (old) {
		kfree(d);
		return xa_is_err(old) ? NULL : old;
	}
	atomic_inc(&sbi->defer_count);
	return d;
}

static void defer_drop(struct hfs_sb_info *sbi, u64 ino)
{
	struct hfs_deferred *d = xa_erase(&sbi->deferred, ino);

	if (d) {
		atomic_dec(&sbi->defer_count);
		kfree(d);
	}
}

/* L'elemento INODE si sta scrivendo adesso: quello in attesa e' superato. tree_lock in scrittura. */
bool hfs_defer_forget_item(struct super_block *sb, u64 ino)
{
	struct hfs_deferred *d = defer_find(HFS_SB(sb), ino);
	bool fresh;

	if (!d)
		return false;
	fresh = d->fresh;
	d->has_item = false;
	d->fresh = false;
	if (!d->has_stats)
		defer_drop(HFS_SB(sb), ino);
	return fresh;
}

void hfs_defer_forget_stats(struct super_block *sb, u64 ino)
{
	struct hfs_deferred *d = defer_find(HFS_SB(sb), ino);

	if (!d)
		return;
	d->has_stats = false;
	if (!d->has_item)
		defer_drop(HFS_SB(sb), ino);
}

/* L'inode viene eliminato. tree_lock in scrittura. */
bool hfs_defer_forget(struct super_block *sb, u64 ino)
{
	struct hfs_deferred *d = defer_find(HFS_SB(sb), ino);
	bool fresh = d && d->fresh;

	defer_drop(HFS_SB(sb), ino);
	return fresh;
}

/* C'e' qualcosa che il prossimo commit deve scrivere. */
static void defer_dirty(struct super_block *sb)
{
	WRITE_ONCE(HFS_SB(sb)->txn_dirty, true);
	schedule_delayed_work(&HFS_SB(sb)->commit_work, HFS_COMMIT_DELAY);
}

/* Come hfs_update_inode, per un inode il cui elemento esiste gia'. tree_lock in scrittura. */
int hfs_update_inode_later(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct hfs_deferred *d = defer_entry(sb, inode->i_ino);

	if (!d)
		return hfs_update_inode(inode);
	hfs_defer_set_item(inode, d);
	return 0;
}

/* La voce dell'inode, per riempirla poi con hfs_defer_set_item sotto lo stesso tree_lock. NULL: non si puo' differire. */
struct hfs_deferred *hfs_defer_reserve(struct super_block *sb, u64 ino)
{
	return defer_entry(sb, ino);
}

void hfs_defer_set_item(struct inode *inode, struct hfs_deferred *d)
{
	hfs_quota_sync(inode);
	spin_lock(&d->lock);
	hfs_inode_to_item(inode, &d->item);
	d->has_item = true;
	spin_unlock(&d->lock);
	defer_dirty(inode->i_sb);
}

/* Inode appena creato in lazy_create: l'elemento entra nell'albero allo scarico. tree_lock in lettura. */
void hfs_defer_set_new(struct inode *inode, struct hfs_deferred *d)
{
	d->fresh = true;
	hfs_defer_set_item(inode, d);
}

/*
 * write_inode senza modificare l'albero: basta tree_lock in lettura (nessuno scrittore a meta' di una modifica, e il
 * commit non puo' chiudere la transazione nel frattempo). Falso: il chiamante scrive subito.
 */
bool hfs_defer_write_inode(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_deferred *d = NULL;

	down_read(&sbi->tree_lock);
	if (!sbi->aborted && sbi->rw_ready)
		d = defer_entry(sb, inode->i_ino);
	if (d) {
		spin_lock(&d->lock);
		hfs_inode_to_item(inode, &d->item);
		d->has_item = true;
		if (inode->i_nlink && hfs_stats_take(inode, &d->stats))
			d->has_stats = true;
		spin_unlock(&d->lock);
		defer_dirty(sb);
	}
	up_read(&sbi->tree_lock);
	return d;
}

/* tree_lock (lettura o scrittura). */
bool hfs_defer_get_item(struct super_block *sb, u64 ino, struct hfs_inode_item *it)
{
	struct hfs_deferred *d = defer_find(HFS_SB(sb), ino);

	if (!d || !d->has_item)
		return false;
	spin_lock(&d->lock);
	*it = d->item;
	spin_unlock(&d->lock);
	return true;
}

bool hfs_defer_get_stats(struct super_block *sb, u64 ino, struct hfs_stats_item *st)
{
	struct hfs_deferred *d = defer_find(HFS_SB(sb), ino);

	if (!d || !d->has_stats)
		return false;
	*st = d->stats;
	return true;
}

/* Scrive nell'albero la voce di un inode e la toglie. tree_lock in scrittura. */
static int defer_write_one(struct super_block *sb, u64 ino, struct hfs_deferred *d)
{
	struct hfs_key k = hfs_mkkey(ino, HFS_INODE_ITEM, 0);
	int ret = 0;

	if (d->has_item)
		ret = d->fresh ? hfs_item_replace(sb, &k, &d->item, sizeof(d->item)) :
				 hfs_item_update(sb, &k, &d->item, sizeof(d->item));
	if (!ret && d->has_stats) {
		k = hfs_mkkey(ino, HFS_STATS_ITEM, 0);
		ret = hfs_item_replace(sb, &k, &d->stats, sizeof(d->stats));
	}
	if (ret == -ENOENT)	/* l'inode non c'e' piu' */
		ret = 0;
	if (ret)
		return ret;
	defer_drop(HFS_SB(sb), ino);
	return 0;
}

/* Scrive nell'albero le voci in attesa, in ordine di inode. tree_lock in scrittura. */
int hfs_defer_flush(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_deferred *d;
	unsigned long ino;
	int ret = 0;

	xa_for_each(&sbi->deferred, ino, d) {
		ret = defer_write_one(sb, ino, d);
		if (ret)
			return ret;
	}
	return 0;
}

/* L'elemento INODE di ino non e' ancora nell'albero (lazy_create). */
bool hfs_defer_is_fresh(struct super_block *sb, u64 ino)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_deferred *d;
	bool fresh;

	down_read(&sbi->tree_lock);	/* le voci si liberano solo con tree_lock in scrittura */
	d = defer_find(sbi, ino);
	fresh = d && d->fresh;
	up_read(&sbi->tree_lock);
	return fresh;
}

/*
 * Inserisce gli elementi INODE nuovi con numero in [*from, end), al piu' max, in ordine: finiscono in coda all'albero.
 * *from avanza; end quando non ne restano. tree_lock in scrittura.
 */
int hfs_defer_flush_fresh(struct super_block *sb, unsigned long *from, unsigned long end, u32 max)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_deferred *d;
	unsigned long ino;

	xa_for_each_range(&sbi->deferred, ino, d, *from, end - 1) {
		int ret;

		if (!d->fresh)
			continue;
		if (!max--) {
			*from = ino;
			return 0;
		}
		ret = defer_write_one(sb, ino, d);
		if (ret)
			return ret;
	}
	*from = end;
	return 0;
}

/* Lo spazio sta per finire: meglio scaricare ora. tree_lock in scrittura. */
int hfs_defer_check_room(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);

	if (!atomic_read(&sbi->defer_count) || defer_room(sbi))
		return 0;
	return hfs_defer_flush(sb);
}

void hfs_defer_init(struct hfs_sb_info *sbi)
{
	xa_init(&sbi->deferred);
	atomic_set(&sbi->defer_count, 0);
}

/* Alla chiusura: resta qualcosa solo dopo un errore. */
void hfs_defer_exit(struct hfs_sb_info *sbi)
{
	struct hfs_deferred *d;
	unsigned long ino;

	xa_for_each(&sbi->deferred, ino, d)
		defer_drop(sbi, ino);
	xa_destroy(&sbi->deferred);
}

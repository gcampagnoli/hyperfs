// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HyperFS: indice in memoria dei nomi di una cartella.
 *
 * Tabella hash (indirizzamento aperto) delle chiavi DIR_ENTRY presenti, cioe' degli hash dei nomi. Se l'indice di una
 * cartella esiste, le contiene TUTTE: un hash assente vuol dire che il nome non c'e', e la ricerca risponde senza prendere
 * tree_lock. Un hash presente non prova niente (collisioni): si passa dall'albero come sempre.
 *
 * Concorrenza: nessun lock proprio. Chi legge (lookup) tiene i_rwsem della cartella almeno in lettura; chi modifica
 * (add, del) lo tiene in scrittura. Il caricamento costruisce una tabella privata e la pubblica con cmpxchg.
 *
 * Una cartella nuova nasce con l'indice vuoto; per le altre si carica alla prima ricerca fatta per creare. Vive quanto
 * l'inode in memoria.
 */
#include <linux/hash.h>
#include <linux/slab.h>
#include "hyperfs.h"

static bool dirindex = true;
module_param(dirindex, bool, 0644);
/* oltre tante voci la cartella resta senza indice (memoria: da 12 a 24 byte per voce) */
static uint dirindex_max = 1U << 20;
module_param(dirindex_max, uint, 0644);
/* prova: ogni "assente" si verifica anche sull'albero */
static bool dirindex_check;
module_param(dirindex_check, bool, 0644);

#define DIDX_MIN_BITS	3
#define DIDX_LOAD_BATCH	64

struct hfs_dirindex {
	u64 *slot;		/* hash + 1; 0 = libero. NULL = indice rinunciato (troppo grande o senza memoria) */
	u32 bits, used;
};

static u32 didx_probe(const struct hfs_dirindex *x, u64 v)
{
	u32 mask = (1U << x->bits) - 1, i = hash_64(v, x->bits);

	while (x->slot[i] && x->slot[i] != v)
		i = (i + 1) & mask;
	return i;
}

static void didx_give_up(struct hfs_dirindex *x)
{
	kvfree(x->slot);
	x->slot = NULL;
}

static bool didx_grow(struct hfs_dirindex *x)
{
	u64 *old = x->slot, *slot;
	u32 i, n = 1U << x->bits;

	slot = kvcalloc(2UL * n, sizeof(*slot), GFP_KERNEL_ACCOUNT);
	if (!slot)
		return false;
	x->slot = slot;
	x->bits++;
	for (i = 0; i < n; i++)
		if (old[i])
			slot[didx_probe(x, old[i])] = old[i];
	kvfree(old);
	return true;
}

static void didx_insert(struct hfs_dirindex *x, u64 hash)
{
	u32 i;

	if (!x->slot)
		return;
	i = didx_probe(x, hash + 1);
	if (x->slot[i])
		return;
	/* mai piena oltre i 2/3 */
	if (x->used >= READ_ONCE(dirindex_max) || (3ULL * (x->used + 1) > 2ULL << x->bits && !didx_grow(x))) {
		didx_give_up(x);
		return;
	}
	x->slot[didx_probe(x, hash + 1)] = hash + 1;
	x->used++;
}

struct hfs_dirindex *hfs_didx_new(void)
{
	struct hfs_dirindex *x;

	if (!READ_ONCE(dirindex))
		return NULL;
	x = kzalloc(sizeof(*x), GFP_KERNEL_ACCOUNT);
	if (!x)
		return NULL;
	x->bits = DIDX_MIN_BITS;
	x->slot = kvcalloc(1U << x->bits, sizeof(*x->slot), GFP_KERNEL_ACCOUNT);
	if (!x->slot) {
		kfree(x);
		return NULL;
	}
	return x;
}

void hfs_didx_free(struct hfs_dirindex *x)
{
	if (!x)
		return;
	kvfree(x->slot);
	kfree(x);
}

void hfs_didx_attach(struct inode *dir, struct hfs_dirindex *x)
{
	if (x && cmpxchg_release(&HFS_I(dir)->didx, NULL, x))
		hfs_didx_free(x);
}

/* Legge dall'albero le chiavi della cartella, a gruppi per non tenere a lungo tree_lock. */
static void didx_add_pending(void *x, u64 hash)
{
	didx_insert(x, hash);
}

static void didx_load(struct inode *dir)
{
	struct hfs_sb_info *sbi = HFS_SB(dir->i_sb);
	struct hfs_dirindex *x = hfs_didx_new();
	u64 from = 0, batch[DIDX_LOAD_BATCH];
	int ret = 0, n, i;

	if (!x)
		return;
	/* prima la coda e poi l'albero: una voce si sposta solo in quel verso */
	hfs_lc_hashes(dir->i_sb, dir->i_ino, didx_add_pending, x);
	do {
		struct hfs_key key, want = hfs_mkkey(dir->i_ino, HFS_DIR_ENTRY_ITEM, from);
		struct hfs_cursor c;

		n = 0;
		down_read(&sbi->tree_lock);
		hfs_cursor_init(&c, dir->i_sb);
		ret = hfs_cursor_seek_ge(&c, &want);
		while (!ret && n < DIDX_LOAD_BATCH) {
			ret = hfs_cursor_item(&c, &key, NULL, NULL);
			if (!ret && (le64_to_cpu(key.objectid) != dir->i_ino || key.type != HFS_DIR_ENTRY_ITEM))
				ret = -ENOENT;
			if (ret)
				break;
			batch[n++] = le64_to_cpu(key.offset);
			if (n < DIDX_LOAD_BATCH)
				ret = hfs_cursor_next(&c);
		}
		hfs_cursor_release(&c);
		up_read(&sbi->tree_lock);
		for (i = 0; i < n; i++)
			didx_insert(x, batch[i]);
		if (n)
			from = batch[n - 1] + 1;
		cond_resched();
	} while (!ret && x->slot);
	if (ret && ret != -ENOENT) {	/* lettura fallita: niente indice */
		hfs_didx_free(x);
		return;
	}
	hfs_didx_attach(dir, x);	/* anche se rinunciato: non si ritenta a ogni creazione */
}

/* true = il nome con questo hash di sicuro non c'e'. load: ricerca per creare. */
bool hfs_didx_absent(struct inode *dir, u64 hash, bool load)
{
	struct hfs_dirindex *x;

	if (!READ_ONCE(dirindex))
		return false;
	lockdep_assert_held(&dir->i_rwsem);
	x = smp_load_acquire(&HFS_I(dir)->didx);
	if (!x && load) {
		didx_load(dir);
		x = smp_load_acquire(&HFS_I(dir)->didx);
	}
	return x && x->slot && !x->slot[didx_probe(x, hash + 1)];
}

bool hfs_didx_checking(void)
{
	return READ_ONCE(dirindex_check);
}

/* Dopo aver aggiunto una voce (anche con dirindex=0: una tabella esistente resta completa). */
void hfs_didx_add(struct inode *dir, u64 hash)
{
	struct hfs_dirindex *x = HFS_I(dir)->didx;

	lockdep_assert_held_write(&dir->i_rwsem);
	if (x)
		didx_insert(x, hash);
}

/* Solo quando dall'albero e' sparito l'intero elemento (nessun altro nome con lo stesso hash). */
void hfs_didx_del(struct inode *dir, u64 hash)
{
	struct hfs_dirindex *x = HFS_I(dir)->didx;
	u32 mask, i, j, home;

	lockdep_assert_held_write(&dir->i_rwsem);
	if (!x || !x->slot)
		return;
	mask = (1U << x->bits) - 1;
	i = didx_probe(x, hash + 1);
	if (!x->slot[i])
		return;
	/* niente lapidi: si arretrano le voci che il buco separerebbe dalla loro posizione */
	for (j = (i + 1) & mask; x->slot[j]; j = (j + 1) & mask) {
		home = hash_64(x->slot[j], x->bits);
		if (((j - home) & mask) >= ((j - i) & mask)) {
			x->slot[i] = x->slot[j];
			i = j;
		}
	}
	x->slot[i] = 0;
	x->used--;
}

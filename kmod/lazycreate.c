// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HyperFS: file creati ma ancora senza voce nell'albero (parametro lazy_create, spento di default; docs/19, paragrafo 12).
 *
 * Con lazy_create la creazione di un file regolare non modifica l'albero: annota qui (cartella, hash, nome, inode) e mette
 * l'inode nuovo e la cartella fra gli inode differiti, con tree_lock in LETTURA. Le voci entrano nell'albero al commit,
 * quando la coda e' piena, o prima di un'operazione che legge o modifica le voci di quella cartella (readdir, rmdir,
 * rename, unlink per la via diretta).
 *
 * Differenza da dirrm.c: begin() NON svuota la coda. Chi ha tree_lock in scrittura puo' quindi trovare voci non ancora
 * nell'albero e, se le tocca, le scarica prima. Le ricerche guardano prima qui e poi l'albero: lo scarico sposta una voce
 * solo nel verso coda -> albero, con tree_lock in scrittura, quindi non c'e' finestra in cui non sia da nessuna parte.
 */
#include <linux/module.h>
#include <linux/slab.h>
#include "hyperfs.h"

#define HFS_LC_MAX	16384		/* oltre, chi crea scarica una sezione prima di aggiungere */
#define HFS_LC_SECTION	256

static bool lazy_create;
module_param(lazy_create, bool, 0644);
MODULE_PARM_DESC(lazy_create, "creazione dei file regolari con la voce di cartella scritta dopo (predefinito: no)");

static unsigned long lazy_created;	/* per le prove: quante sono passate di qui */
module_param(lazy_created, ulong, 0444);

struct hfs_lc {
	struct rb_node node;
	u64 dir, hash, ino;
	u16 len;
	u8 ftype;
	char name[];
};

bool hfs_lc_on(void)
{
	return READ_ONCE(lazy_create);
}

static int lc_cmp(const struct hfs_lc *e, u64 dir, u64 hash, const char *name, unsigned int len)
{
	if (dir != e->dir)
		return dir < e->dir ? -1 : 1;
	if (hash != e->hash)
		return hash < e->hash ? -1 : 1;
	if (len != e->len)
		return len < e->len ? -1 : 1;
	return memcmp(name, e->name, len);
}

/* Con lc_lock. */
static struct hfs_lc *lc_lookup(struct hfs_sb_info *sbi, u64 dir, u64 hash, const char *name, unsigned int len)
{
	struct rb_node *p = sbi->lc_tree.rb_node;

	while (p) {
		struct hfs_lc *e = rb_entry(p, struct hfs_lc, node);
		int c = lc_cmp(e, dir, hash, name, len);

		if (!c)
			return e;
		p = c < 0 ? p->rb_left : p->rb_right;
	}
	return NULL;
}

/* Con lc_lock. La prima voce con (cartella, hash) non minori di quelli dati. */
static struct hfs_lc *lc_from(struct hfs_sb_info *sbi, u64 dir, u64 hash)
{
	struct rb_node *p = sbi->lc_tree.rb_node;
	struct hfs_lc *best = NULL;

	while (p) {
		struct hfs_lc *e = rb_entry(p, struct hfs_lc, node);

		if (e->dir > dir || (e->dir == dir && e->hash >= hash)) {
			best = e;
			p = p->rb_left;
		} else {
			p = p->rb_right;
		}
	}
	return best;
}

struct hfs_lc *hfs_lc_new(u64 dir, const char *name, unsigned int len)
{
	struct hfs_lc *e = kmalloc(struct_size(e, name, len), GFP_KERNEL);

	if (!e)
		return NULL;
	e->dir = dir;
	e->hash = hfs_name_hash(name, len);
	e->len = len;
	memcpy(e->name, name, len);
	return e;
}

/* tree_lock in lettura. Il nome non c'e' ancora: i_rwsem della cartella e la ricerca del VFS lo garantiscono. */
void hfs_lc_add(struct super_block *sb, struct hfs_lc *e, u64 ino, u8 ftype)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct rb_node **p, *up = NULL;

	e->ino = ino;
	e->ftype = ftype;
	spin_lock(&sbi->lc_lock);
	p = &sbi->lc_tree.rb_node;
	while (*p) {
		up = *p;
		p = lc_cmp(rb_entry(up, struct hfs_lc, node), e->dir, e->hash, e->name, e->len) < 0 ? &up->rb_left : &up->rb_right;
	}
	rb_link_node(&e->node, up, p);
	rb_insert_color(&e->node, &sbi->lc_tree);
	atomic_inc(&sbi->lc_count);
	lazy_created++;
	spin_unlock(&sbi->lc_lock);
}

bool hfs_lc_full(struct super_block *sb)
{
	return atomic_read(&HFS_SB(sb)->lc_count) >= HFS_LC_MAX;
}

bool hfs_lc_any(struct super_block *sb)
{
	return atomic_read(&HFS_SB(sb)->lc_count);
}

/* tree_lock (lettura o scrittura). */
bool hfs_lc_find(struct super_block *sb, u64 dir, const char *name, unsigned int len, u64 *ino)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_lc *e;

	if (!atomic_read(&sbi->lc_count))
		return false;
	spin_lock(&sbi->lc_lock);
	e = lc_lookup(sbi, dir, hfs_name_hash(name, len), name, len);
	if (e)
		*ino = e->ino;
	spin_unlock(&sbi->lc_lock);
	return e;
}

/* Toglie il nome dalla coda (unlink prima dello scarico). *hash_left: ne restano altri con lo stesso hash. */
bool hfs_lc_remove(struct super_block *sb, u64 dir, const char *name, unsigned int len, bool *hash_left)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u64 hash = hfs_name_hash(name, len);
	struct hfs_lc *e, *o;

	spin_lock(&sbi->lc_lock);
	e = lc_lookup(sbi, dir, hash, name, len);
	if (e) {
		rb_erase(&e->node, &sbi->lc_tree);
		atomic_dec(&sbi->lc_count);
		o = lc_from(sbi, dir, hash);
		*hash_left = o && o->dir == dir && o->hash == hash;
	}
	spin_unlock(&sbi->lc_lock);
	kfree(e);
	return e;
}

/* Gli hash in attesa di una cartella, per l'indice in memoria che si sta caricando. */
void hfs_lc_hashes(struct super_block *sb, u64 dir, void (*add)(void *arg, u64 hash), void *arg)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u64 batch[32], from = 0;
	int n, i;

	if (!atomic_read(&sbi->lc_count))
		return;
	do {
		struct hfs_lc *e;
		struct rb_node *node;

		n = 0;
		spin_lock(&sbi->lc_lock);
		e = lc_from(sbi, dir, from);
		while (e && e->dir == dir && n < ARRAY_SIZE(batch)) {
			if (!n || batch[n - 1] != e->hash)
				batch[n++] = e->hash;
			node = rb_next(&e->node);
			e = node ? rb_entry(node, struct hfs_lc, node) : NULL;
		}
		spin_unlock(&sbi->lc_lock);
		for (i = 0; i < n; i++)		/* fuori dallo spinlock: l'indice puo' allocare */
			add(arg, batch[i]);
		if (n)
			from = batch[n - 1] + 1;
	} while (n == ARRAY_SIZE(batch));
}

bool hfs_lc_has_dir(struct super_block *sb, u64 dir)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_lc *e;
	bool found;

	if (!atomic_read(&sbi->lc_count))
		return false;
	spin_lock(&sbi->lc_lock);
	e = lc_from(sbi, dir, 0);
	found = e && e->dir == dir;
	spin_unlock(&sbi->lc_lock);
	return found;
}

/* Scrive nell'albero al piu' max voci: di una cartella (dir != 0) o di tutte. tree_lock in scrittura. */
static int lc_flush(struct super_block *sb, u64 dir, u32 max)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);

	while (max-- && atomic_read(&sbi->lc_count)) {
		struct hfs_lc *e;
		struct rb_node *n;
		int ret;

		spin_lock(&sbi->lc_lock);
		if (dir) {
			e = lc_from(sbi, dir, 0);
		} else {
			n = rb_first(&sbi->lc_tree);
			e = n ? rb_entry(n, struct hfs_lc, node) : NULL;
		}
		spin_unlock(&sbi->lc_lock);	/* con tree_lock in scrittura nessun altro tocca la coda */
		if (!e || (dir && e->dir != dir))
			break;
		ret = hfs_dirent_add(sb, e->dir, (const unsigned char *)e->name, e->len, e->ino, e->ftype);
		if (ret)
			return ret == -EEXIST ? -EUCLEAN : ret;
		spin_lock(&sbi->lc_lock);
		rb_erase(&e->node, &sbi->lc_tree);
		atomic_dec(&sbi->lc_count);
		spin_unlock(&sbi->lc_lock);
		kfree(e);
		cond_resched();
	}
	return 0;
}

int hfs_lc_flush(struct super_block *sb)
{
	return lc_flush(sb, 0, U32_MAX);
}

int hfs_lc_flush_dir(struct super_block *sb, u64 dir)
{
	return lc_flush(sb, dir, U32_MAX);
}

int hfs_lc_flush_section(struct super_block *sb)
{
	return lc_flush(sb, 0, HFS_LC_SECTION);
}

/*
 * Prima di scrivere le pagine di un file nuovo si scaricano le voci e gli elementi INODE di tutti i file in attesa, a
 * sezioni. Inserendoli durante la scrittura, i nodi nuovi dell'albero si allocherebbero in mezzo ai blocchi di dati, che
 * non sarebbero piu' contigui sul disco (misurato: l'invio al disco costava cinque volte tanto). Se non si puo' (spazio,
 * errore) si prosegue: lo fara' il commit.
 */
void hfs_lc_before_writeback(struct super_block *sb, u64 ino)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	unsigned long from = 0, end;
	u32 names;
	int ret = 0;

	if (!(hfs_lc_on() || hfs_lc_any(sb)) || !hfs_defer_is_fresh(sb, ino))
		return;
	end = READ_ONCE(sbi->next_ino);		/* chi nasce dopo aspetta il giro successivo */
	names = atomic_read(&sbi->lc_count);
	while (!ret && (from < end || names)) {
		if (hfs_begin_meta(sb))
			return;
		if (names) {
			ret = hfs_lc_flush_section(sb);
			names -= min_t(u32, names, HFS_LC_SECTION);
		}
		if (!ret)
			ret = hfs_defer_flush_fresh(sb, &from, end, HFS_LC_SECTION);
		if (ret)
			hfs_abort(sb, "file creati", ret);
		hfs_end(sb);
		cond_resched();
	}
}

void hfs_lc_init(struct hfs_sb_info *sbi)
{
	sbi->lc_tree = RB_ROOT;
	spin_lock_init(&sbi->lc_lock);
	atomic_set(&sbi->lc_count, 0);
}

/* Alla chiusura: resta qualcosa solo dopo un errore. */
void hfs_lc_exit(struct hfs_sb_info *sbi)
{
	struct hfs_lc *e, *t;

	rbtree_postorder_for_each_entry_safe(e, t, &sbi->lc_tree, node)
		kfree(e);
	sbi->lc_tree = RB_ROOT;
}

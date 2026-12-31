// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HyperFS: nomi cancellati ma ancora nell'albero (parametro lazy_unlink).
 *
 * unlink di solito toglie la voce subito. Se tree_lock e' occupato, o se la coda delle voci annotate e' lunga (chi prende il
 * lock in scrittura la scarica tutta, dentro la chiamata), non modifica l'albero: annota qui (cartella, hash, nome) e mette l'inode e la cartella fra gli inode differiti,
 * tutto con tree_lock in LETTURA, cosi' cancellazioni in cartelle diverse procedono insieme. Le voci si tolgono
 * dall'albero, in ordine di chiave, quando qualcuno apre una modifica (begin) e al commit, prima di chiudere la
 * transazione: su disco va quindi lo stesso stato di prima.
 *
 * Regole: chi ha tree_lock in scrittura trova l'insieme vuoto (begin l'ha scaricato). Chi legge le voci con tree_lock in
 * lettura (ricerca, readdir) salta quelle annotate. L'indice in memoria della cartella (dirindex.c) puo' solo averne in
 * piu', mai in meno.
 */
#include <linux/module.h>
#include <linux/slab.h>
#include "hyperfs.h"

#define HFS_DIRRM_MAX	131072		/* oltre, unlink passa per la via diretta, che prima scarica tutto */

/* rinviare costa piu' lavoro in tutto (una lettura in piu' per voce): rende solo se ci si contende il lock */
static uint lazy_unlink = 1;
module_param(lazy_unlink, uint, 0644);
MODULE_PARM_DESC(lazy_unlink, "rinvio della voce di cartella in unlink: 0 mai, 1 se tree_lock e' occupato (predefinito), 2 sempre");

/* chi prende il lock in scrittura scarica tutta la coda: in unlink conviene solo se e' corta */
#define HFS_DIRRM_SHORT	64

bool hfs_dirrm_short(struct super_block *sb)
{
	return atomic_read(&HFS_SB(sb)->rm_count) <= HFS_DIRRM_SHORT;
}

uint hfs_dirrm_mode(void)
{
	return READ_ONCE(lazy_unlink);
}

struct hfs_dirrm {
	struct rb_node node;
	u64 dir, hash;
	u16 len;
	char name[];
};

static int dirrm_cmp(const struct hfs_dirrm *e, u64 dir, u64 hash, const char *name, unsigned int len)
{
	if (dir != e->dir)
		return dir < e->dir ? -1 : 1;
	if (hash != e->hash)
		return hash < e->hash ? -1 : 1;
	if (len != e->len)
		return len < e->len ? -1 : 1;
	return memcmp(name, e->name, len);
}

/* Con rm_lock. link e parent: dove inserire se non c'e'. */
static struct hfs_dirrm *dirrm_find(struct hfs_sb_info *sbi, u64 dir, u64 hash, const char *name, unsigned int len,
				    struct rb_node ***link, struct rb_node **parent)
{
	struct rb_node **p = &sbi->rm_tree.rb_node, *up = NULL;

	while (*p) {
		struct hfs_dirrm *e = rb_entry(*p, struct hfs_dirrm, node);
		int c = dirrm_cmp(e, dir, hash, name, len);

		up = *p;
		if (!c)
			return e;
		p = c < 0 ? &up->rb_left : &up->rb_right;
	}
	if (link) {
		*link = p;
		*parent = up;
	}
	return NULL;
}

/* true: il nome e' stato cancellato e la voce nell'albero non conta piu'. tree_lock (lettura o scrittura). */
bool hfs_dirrm_hidden(struct super_block *sb, u64 dir, const char *name, unsigned int len)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	bool found;

	if (!atomic_read(&sbi->rm_count))
		return false;
	spin_lock(&sbi->rm_lock);
	found = dirrm_find(sbi, dir, hfs_name_hash(name, len), name, len, NULL, NULL);
	spin_unlock(&sbi->rm_lock);
	return found;
}

struct hfs_dirrm *hfs_dirrm_new(u64 dir, const char *name, unsigned int len)
{
	struct hfs_dirrm *e;

	e = kmalloc(struct_size(e, name, len), GFP_KERNEL);
	if (!e)
		return NULL;
	e->dir = dir;
	e->hash = hfs_name_hash(name, len);
	e->len = len;
	memcpy(e->name, name, len);
	return e;
}

/* tree_lock in lettura. false: insieme pieno (la voce resta del chiamante). */
bool hfs_dirrm_add(struct super_block *sb, struct hfs_dirrm *e)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct rb_node **link, *parent;
	bool ok = false;

	spin_lock(&sbi->rm_lock);
	if (atomic_read(&sbi->rm_count) < HFS_DIRRM_MAX && !dirrm_find(sbi, e->dir, e->hash, e->name, e->len, &link, &parent)) {
		rb_link_node(&e->node, parent, link);
		rb_insert_color(&e->node, &sbi->rm_tree);
		atomic_inc(&sbi->rm_count);
		ok = true;
	}
	spin_unlock(&sbi->rm_lock);
	return ok;
}

/* Toglie dall'albero tutte le voci annotate. tree_lock in scrittura. */
int hfs_dirrm_flush(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct rb_node *n;

	while ((n = rb_first(&sbi->rm_tree))) {
		struct hfs_dirrm *e = rb_entry(n, struct hfs_dirrm, node);
		bool gone;
		int ret = hfs_dirent_del(sb, e->dir, (const unsigned char *)e->name, e->len, &gone);

		if (ret)
			return ret == -ENOENT ? -EUCLEAN : ret;
		rb_erase(n, &sbi->rm_tree);	/* nessun lettore: tree_lock e' in scrittura */
		atomic_dec(&sbi->rm_count);
		kfree(e);
		cond_resched();
	}
	return 0;
}

void hfs_dirrm_init(struct hfs_sb_info *sbi)
{
	sbi->rm_tree = RB_ROOT;
	spin_lock_init(&sbi->rm_lock);
	atomic_set(&sbi->rm_count, 0);
}

/* Alla chiusura: resta qualcosa solo dopo un errore. */
void hfs_dirrm_exit(struct hfs_sb_info *sbi)
{
	struct hfs_dirrm *e, *t;

	rbtree_postorder_for_each_entry_safe(e, t, &sbi->rm_tree, node)
		kfree(e);
	sbi->rm_tree = RB_ROOT;
}

// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * B+tree HyperFS: lettura e modifica copy-on-write.
 * Tutto cio' che arriva dal disco e' ostile: si controlla.
 *
 * Invarianti delle foglie (come btrfs): gli elementi sono ordinati, i dati sono impacchettati
 * dal fondo del blocco nello stesso ordine: off[i] + size[i] == off[i-1] (off[-1] = 4096).
 * Ogni nodo viene "sigillato" (checksum ricalcolato, buffer sporco) dopo ogni modifica, cosi'
 * che qualunque nodo in cache o su disco abbia sempre un checksum valido.
 */
#include <linux/hash.h>
#include <linux/moduleparam.h>
#include <linux/slab.h>
#include "hyperfs.h"

#define HDR_SZ		sizeof(struct hfs_node_header)

static inline struct hfs_node_header *NH(struct buffer_head *bh)
{
	return (struct hfs_node_header *)bh->b_data;
}
static inline u32 node_nritems(const struct buffer_head *bh)
{
	return le32_to_cpu(((const struct hfs_node_header *)bh->b_data)->nritems);
}
static inline void set_nritems(struct buffer_head *bh, u32 n)
{
	NH(bh)->nritems = cpu_to_le32(n);
}
static inline u8 node_level(const struct buffer_head *bh)
{
	return ((const struct hfs_node_header *)bh->b_data)->level;
}
static inline struct hfs_leaf_item *leaf_item(struct buffer_head *bh, u32 i)
{
	return (struct hfs_leaf_item *)(bh->b_data + HDR_SZ) + i;
}
static inline struct hfs_node_ptr *node_ptr(struct buffer_head *bh, u32 i)
{
	return (struct hfs_node_ptr *)(bh->b_data + HDR_SZ) + i;
}

/*
 * Parametro lazy_seal (acceso di default): il checksum di un nodo modificato non si calcola a ogni modifica ma una volta
 * sola al commit. Finche' non e' calcolato il buffer resta agganciato (elenco sbi->unsealed, riferimento tenuto, quindi
 * la memoria non lo libera) e hfs_read_node non lo verifica. Il flusher puo' scriverlo col checksum vecchio: non importa,
 * e' un blocco nuovo che il superblocco su disco non raggiunge, e al commit viene riscritto.
 */
static bool lazy_seal = true;
module_param(lazy_seal, bool, 0644);
MODULE_PARM_DESC(lazy_seal, "checksum dei nodi calcolato al commit invece che a ogni modifica (predefinito: si)");

#define HFS_MAX_UNSEALED	65536u		/* oltre si calcola subito: la memoria agganciata resta limitata */

static void node_csum(struct buffer_head *bh)
{
	NH(bh)->csum = cpu_to_le32(crc32c(~0u, bh->b_data + 4, HFS_BLOCK_SIZE - 4));
}

enum { BH_HfsVerified = BH_PrivateStart, BH_HfsUnsealed };
BUFFER_FNS(HfsVerified, hfs_verified)
BUFFER_FNS(HfsUnsealed, hfs_unsealed)

/* sotto tree_lock in scrittura */
static void hfs_seal(struct super_block *sb, struct buffer_head *bh)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);

	set_buffer_uptodate(bh);
	if (buffer_hfs_unsealed(bh)) {
		mark_buffer_dirty(bh);
		return;
	}
	if (READ_ONCE(lazy_seal) && sbi->nunsealed < HFS_MAX_UNSEALED &&
	    !xa_insert(&sbi->unsealed, bh->b_blocknr, bh, GFP_NOFS)) {
		get_bh(bh);
		set_buffer_hfs_unsealed(bh);
		sbi->nunsealed++;
	} else {
		node_csum(bh);
	}
	mark_buffer_dirty(bh);
}

/* Al commit (csum = true) calcola i checksum rimasti; allo smontaggio dopo un abort li lascia e basta. */
void hfs_seal_flush(struct super_block *sb, bool csum)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct buffer_head *bh;
	unsigned long blk;

	xa_for_each(&sbi->unsealed, blk, bh) {
		if (csum) {
			node_csum(bh);
			mark_buffer_dirty(bh);
		}
		clear_buffer_hfs_unsealed(bh);
		brelse(bh);
	}
	xa_destroy(&sbi->unsealed);
	sbi->nunsealed = 0;
}

/* Il primario e' rovinato o illeggibile: se la copia e' buona la si riscrive sopra. */
static int repair_node(struct super_block *sb, u64 blocknr, u64 mirror, int want_level)
{
	struct buffer_head *m = sb_bread(sb, mirror);
	struct hfs_node_header *h;
	int ret = -EUCLEAN;

	if (!m)
		return -EIO;
	h = (struct hfs_node_header *)m->b_data;
	if (le32_to_cpu(h->magic) == HFS_NODE_MAGIC && le64_to_cpu(h->blocknr) == blocknr &&
	    le32_to_cpu(h->csum) == crc32c(~0u, m->b_data + 4, HFS_BLOCK_SIZE - 4) &&
	    (want_level < 0 || h->level == want_level))
		ret = hfs_dup_rewrite(sb, blocknr, m->b_data);
	brelse(m);
	if (!ret) {
		atomic64_inc(&HFS_SB(sb)->st_repaired);
		pr_warn("hyperfs: nodo %llu riparato dalla copia nel blocco %llu\n", blocknr, mirror);
	}
	return ret;
}

/*
 * Parametro verify_once (spento di default): il crc32c di un nodo si controlla solo alla prima lettura di quel buffer;
 * finche' resta in cache non si ricalcola, quindi una corruzione avvenuta in RAM dopo il controllo non si vede piu'.
 * Il bit vive nel buffer_head: se la memoria viene liberata e il blocco riletto dal disco, si controlla di nuovo.
 */
static bool verify_once;
module_param(verify_once, bool, 0644);
MODULE_PARM_DESC(verify_once, "checksum dei nodi solo alla prima lettura (predefinito: no)");


/*
 * Parametro node_cache (acceso di default, letto al montaggio): i buffer dei nodi letti si tengono in una tabella, cosi'
 * ritrovarli non passa dalla cache dei buffer del kernel. Il contenuto e' lo stesso buffer: cambia solo il costo della
 * ricerca, che si paga con tree_lock preso. Il checksum si controlla come senza la tabella.
 */
static bool node_cache = true;
module_param(node_cache, bool, 0644);
MODULE_PARM_DESC(node_cache, "tiene i buffer dei nodi gia' letti, vale dal montaggio successivo (predefinito: si)");

void hfs_ncache_init(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	int i;

	for (i = 0; i < HFS_NCACHE_LOCKS; i++)
		spin_lock_init(&sbi->nodes_lock[i]);
	if (READ_ONCE(node_cache))	/* se manca la memoria si va avanti senza */
		sbi->nodes_cache = kvcalloc(1 << HFS_NCACHE_BITS, sizeof(*sbi->nodes_cache), GFP_KERNEL);
}

void hfs_ncache_release(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u32 i;

	if (!sbi->nodes_cache)
		return;
	for (i = 0; i < 1 << HFS_NCACHE_BITS; i++)
		brelse(sbi->nodes_cache[i]);
	kvfree(sbi->nodes_cache);
	sbi->nodes_cache = NULL;
}

/* mette bh (o niente) nel posto di blocknr e lascia andare quello che c'era */
static void ncache_put(struct hfs_sb_info *sbi, u64 blocknr, struct buffer_head *bh)
{
	u32 slot = hash_64(blocknr, HFS_NCACHE_BITS);
	spinlock_t *lock = &sbi->nodes_lock[slot % HFS_NCACHE_LOCKS];
	struct buffer_head *old;

	if (bh)
		get_bh(bh);
	spin_lock(lock);
	old = sbi->nodes_cache[slot];
	sbi->nodes_cache[slot] = bh;
	spin_unlock(lock);
	brelse(old);
}

static struct buffer_head *node_bread(struct super_block *sb, u64 blocknr)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct buffer_head *bh;
	spinlock_t *lock;
	u32 slot;

	if (!sbi->nodes_cache)
		return sb_bread(sb, blocknr);
	slot = hash_64(blocknr, HFS_NCACHE_BITS);
	lock = &sbi->nodes_lock[slot % HFS_NCACHE_LOCKS];
	spin_lock(lock);
	bh = sbi->nodes_cache[slot];
	if (bh && bh->b_blocknr == blocknr && buffer_mapped(bh) && buffer_uptodate(bh)) {
		get_bh(bh);
		spin_unlock(lock);
		return bh;
	}
	spin_unlock(lock);
	bh = sb_bread(sb, blocknr);
	if (bh)
		ncache_put(sbi, blocknr, bh);
	return bh;
}

/* Legge un nodo (bref) e ne verifica magic, posizione, checksum, livello e numero di elementi. */
struct buffer_head *hfs_read_node(struct super_block *sb, u64 blocknr, int want_level)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_node_header *h;
	struct buffer_head *bh;
	u32 n, csum;

	u64 mirror = HFS_BREF_MIRROR(blocknr);
	bool tried = false;

	hfs_dup_note(sbi, blocknr);
	blocknr = HFS_BREF_BLK(blocknr);
	if (blocknr < HFS_FIRST_DATA_BLOCK || blocknr >= sbi->total_blocks || mirror >= sbi->total_blocks) {
		pr_err_ratelimited("hyperfs: nodo %llu fuori dal volume\n", blocknr);
		return ERR_PTR(-EUCLEAN);
	}
	if (!mirror && sbi->dup)
		mirror = HFS_BREF_MIRROR(hfs_node_ref(sbi, blocknr));
again:
	bh = node_bread(sb, blocknr);
	if (!bh) {
		if (mirror && !tried && !repair_node(sb, blocknr, mirror, want_level)) {
			tried = true;
			goto again;
		}
		return ERR_PTR(-EIO);
	}
	h = (struct hfs_node_header *)bh->b_data;
	n = le32_to_cpu(h->nritems);
	if (buffer_hfs_unsealed(bh) || (READ_ONCE(verify_once) && buffer_hfs_verified(bh)))
		csum = le32_to_cpu(h->csum);
	else
		csum = crc32c(~0u, bh->b_data + 4, HFS_BLOCK_SIZE - 4);
	if (le32_to_cpu(h->magic) != HFS_NODE_MAGIC || le64_to_cpu(h->blocknr) != blocknr ||
	    le32_to_cpu(h->csum) != csum || h->level >= HFS_MAX_LEVEL ||
	    (want_level >= 0 && h->level != want_level) ||
	    HDR_SZ + (u64)n * (h->level ? sizeof(struct hfs_node_ptr) : sizeof(struct hfs_leaf_item)) > HFS_BLOCK_SIZE ||
	    n == 0) {
		clear_buffer_hfs_verified(bh);
		if (HFS_SB(sb)->nodes_cache)
			ncache_put(HFS_SB(sb), blocknr, NULL);
		brelse(bh);
		if (mirror && !tried && !repair_node(sb, blocknr, mirror, want_level)) {
			tried = true;
			goto again;
		}
		pr_err_ratelimited("hyperfs: nodo %llu corrotto\n", blocknr);
		return ERR_PTR(-EUCLEAN);
	}
	if (!buffer_hfs_verified(bh))
		set_buffer_hfs_verified(bh);
	return bh;
}

void hfs_cursor_init(struct hfs_cursor *c, struct super_block *sb)
{
	memset(c, 0, sizeof(*c));
	c->sb = sb;
}

void hfs_cursor_release(struct hfs_cursor *c)
{
	int i;

	for (i = 0; i < c->nlevels; i++) {
		brelse(c->bh[i]);
		c->bh[i] = NULL;
	}
	c->nlevels = 0;
}

/* ------------------------------------------------------------------ lettura */

/* Discende dal livello 'from' (il cui idx e' gia' impostato) fino alla foglia. */
static int descend(struct hfs_cursor *c, int from, bool rightmost)
{
	int m;

	for (m = from; m > 0; m--) {
		struct buffer_head *child;
		struct hfs_node_ptr *p = node_ptr(c->bh[m], c->idx[m]);

		child = hfs_read_node(c->sb, le64_to_cpu(p->blocknr), m - 1);
		if (IS_ERR(child))
			return PTR_ERR(child);
		brelse(c->bh[m - 1]);
		c->bh[m - 1] = child;
		c->idx[m - 1] = rightmost ? node_nritems(child) - 1 : 0;
	}
	return 0;
}

static int next_leaf(struct hfs_cursor *c)
{
	int l;

	for (l = 1; l < c->nlevels; l++) {
		if (c->idx[l] + 1 < node_nritems(c->bh[l])) {
			int ret;

			c->idx[l]++;
			ret = descend(c, l, false);
			if (ret)
				return ret;
			c->idx[0] = 0;
			return 0;
		}
	}
	return -ENOENT;
}

static int prev_leaf(struct hfs_cursor *c)
{
	int l;

	for (l = 1; l < c->nlevels; l++) {
		if (c->idx[l] > 0) {
			c->idx[l]--;
			return descend(c, l, true);
		}
	}
	return -ENOENT;
}

/* indice dell'ultimo figlio con chiave <= key (0 se nessuno) */
static int node_find_child(struct buffer_head *bh, const struct hfs_key *key)
{
	int lo = 0, hi = node_nritems(bh) - 1;

	while (lo < hi) {
		int mid = (lo + hi + 1) / 2;

		if (hfs_key_cmp(&node_ptr(bh, mid)->key, key) <= 0)
			lo = mid;
		else
			hi = mid - 1;
	}
	return lo;
}

/* primo elemento >= key (n se tutti sono minori) */
static int leaf_find(struct buffer_head *bh, const struct hfs_key *key)
{
	int lo = 0, hi = node_nritems(bh);

	while (lo < hi) {
		int mid = (lo + hi) / 2;

		if (hfs_key_cmp(&leaf_item(bh, mid)->key, key) < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

static int seek_leaf(struct hfs_cursor *c, const struct hfs_key *key)
{
	struct hfs_sb_info *sbi = HFS_SB(c->sb);
	struct buffer_head *bh;
	u64 blocknr = sbi->root_blocknr;
	int level = -1;

	hfs_cursor_release(c);
	for (;;) {
		bh = hfs_read_node(c->sb, blocknr, level);
		if (IS_ERR(bh)) {
			int err = PTR_ERR(bh);

			hfs_cursor_release(c);
			return err;
		}
		level = node_level(bh);
		if (c->nlevels == 0)
			c->nlevels = level + 1;
		c->bh[level] = bh;
		if (level == 0)
			break;
		c->idx[level] = node_find_child(bh, key);
		blocknr = le64_to_cpu(node_ptr(bh, c->idx[level])->blocknr);
		level--;
	}
	c->idx[0] = leaf_find(bh, key);
	return 0;
}

/*
 * Lancia la lettura della foglia che conterrebbe 'key', senza aspettarla: i nodi interni (pochi, quasi sempre in cache)
 * si leggono normalmente. Solo un anticipo: gli errori si ignorano, li segnalera' la lettura vera. tree_lock tenuto.
 */
void hfs_leaf_readahead(struct super_block *sb, const struct hfs_key *key)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u64 blocknr = sbi->root_blocknr;
	int level = -1;

	for (;;) {
		struct buffer_head *bh = hfs_read_node(sb, blocknr, level);
		u64 child;

		if (IS_ERR(bh))
			return;
		level = node_level(bh);
		if (!level) {
			brelse(bh);
			return;
		}
		child = le64_to_cpu(node_ptr(bh, node_find_child(bh, key))->blocknr);
		brelse(bh);
		if (level == 1) {
			child = HFS_BREF_BLK(child);
			if (child >= HFS_FIRST_DATA_BLOCK && child < sbi->total_blocks)
				sb_breadahead(sb, child);
			return;
		}
		blocknr = child;
		level--;
	}
}

int hfs_cursor_seek_ge(struct hfs_cursor *c, const struct hfs_key *key)
{
	int ret = seek_leaf(c, key);

	if (ret)
		return ret;
	if (c->idx[0] >= node_nritems(c->bh[0])) {
		ret = next_leaf(c);
		if (ret)
			hfs_cursor_release(c);
		return ret;
	}
	return 0;
}

int hfs_cursor_seek_le(struct hfs_cursor *c, const struct hfs_key *key)
{
	int ret = seek_leaf(c, key);

	if (ret)
		return ret;
	if (c->idx[0] < node_nritems(c->bh[0]) &&
	    hfs_key_cmp(&leaf_item(c->bh[0], c->idx[0])->key, key) == 0)
		return 0;
	if (c->idx[0] > 0) {
		c->idx[0]--;
		return 0;
	}
	ret = prev_leaf(c);
	if (ret) {
		hfs_cursor_release(c);
		return ret;
	}
	c->idx[0] = node_nritems(c->bh[0]) - 1;
	return 0;
}

int hfs_cursor_next(struct hfs_cursor *c)
{
	int ret;

	if (c->idx[0] + 1 < node_nritems(c->bh[0])) {
		c->idx[0]++;
		return 0;
	}
	ret = next_leaf(c);
	if (ret)
		hfs_cursor_release(c);
	return ret;
}

int hfs_cursor_item(struct hfs_cursor *c, struct hfs_key *key, const void **data, u32 *len)
{
	struct buffer_head *bh = c->bh[0];
	struct hfs_leaf_item *it;
	u32 off, size, n;

	if (!bh || c->idx[0] >= node_nritems(bh))
		return -ENOENT;
	n = node_nritems(bh);
	it = leaf_item(bh, c->idx[0]);
	off = le32_to_cpu(it->data_off);
	size = le32_to_cpu(it->data_size);
	if (off < HDR_SZ + n * sizeof(*it) || (u64)off + size > HFS_BLOCK_SIZE) {
		pr_err_ratelimited("hyperfs: elemento fuori dalla foglia\n");
		return -EUCLEAN;
	}
	if (key)
		*key = it->key;
	if (data)
		*data = bh->b_data + off;
	if (len)
		*len = size;
	return 0;
}

int hfs_item_get(struct super_block *sb, const struct hfs_key *key, void *buf, u32 bufsz, u32 *len)
{
	struct hfs_cursor c;
	struct hfs_key k;
	const void *data;
	u32 l;
	int ret;

	hfs_cursor_init(&c, sb);
	ret = hfs_cursor_seek_ge(&c, key);
	if (!ret)
		ret = hfs_cursor_item(&c, &k, &data, &l);
	if (!ret && hfs_key_cmp(&k, key))
		ret = -ENOENT;
	if (!ret) {
		if (l > bufsz)
			ret = -EOVERFLOW;
		else {
			memcpy(buf, data, l);
			if (len)
				*len = l;
		}
	}
	hfs_cursor_release(&c);
	return ret;
}

/* ------------------------------------------------------------------ modifica */

static struct buffer_head *new_node(struct super_block *sb, u8 level)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct buffer_head *bh;
	struct hfs_node_header *h;
	u64 b = hfs_alloc_node(sb);

	if (!b)
		return ERR_PTR(-ENOSPC);
	bh = sb_getblk(sb, b);
	if (!bh)
		return ERR_PTR(-ENOMEM);
	sbi->tree_nodes++;
	lock_buffer(bh);
	memset(bh->b_data, 0, HFS_BLOCK_SIZE);
	h = NH(bh);
	h->magic = cpu_to_le32(HFS_NODE_MAGIC);
	h->blocknr = cpu_to_le64(b);
	h->gen = cpu_to_le64(sbi->cur_gen);
	h->level = level;
	set_buffer_uptodate(bh);
	unlock_buffer(bh);
	return bh;
}

static void free_node(struct super_block *sb, struct buffer_head *bh)
{
	if (HFS_SB(sb)->tree_nodes)
		HFS_SB(sb)->tree_nodes--;
	/* mai scrivere un nodo ormai libero; ma solo se e' nato in questa transazione: quello di una precedente puo' essere
	 * ancora in attesa di andare su disco, e il superblocco di quella lo raggiunge */
	if (le64_to_cpu(NH(bh)->gen) == HFS_SB(sb)->cur_gen)
		clear_buffer_dirty(bh);
	if (buffer_hfs_unsealed(bh)) {	/* ...e nemmeno al commit */
		xa_erase(&HFS_SB(sb)->unsealed, bh->b_blocknr);
		clear_buffer_hfs_unsealed(bh);
		HFS_SB(sb)->nunsealed--;
		put_bh(bh);
	}
	hfs_free_node_block(sb, bh->b_blocknr);
}

static void first_key(struct buffer_head *bh, struct hfs_key *k)
{
	*k = node_level(bh) ? node_ptr(bh, 0)->key : leaf_item(bh, 0)->key;
}

/* COW del nodo al livello l del cursore (il genitore e' gia' stato copiato). */
static int cow_level(struct hfs_cursor *c, int l)
{
	struct super_block *sb = c->sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct buffer_head *old = c->bh[l], *nbh;
	u64 old_nr = old->b_blocknr;
	u64 nb;

	if (le64_to_cpu(NH(old)->gen) == sbi->cur_gen)
		return 0;
	nb = hfs_alloc_node(sb);
	if (!nb)
		return -ENOSPC;
	nbh = sb_getblk(sb, nb);
	if (!nbh)
		return -ENOMEM;
	lock_buffer(nbh);
	memcpy(nbh->b_data, old->b_data, HFS_BLOCK_SIZE);
	NH(nbh)->blocknr = cpu_to_le64(nb);
	NH(nbh)->gen = cpu_to_le64(sbi->cur_gen);
	set_buffer_uptodate(nbh);
	unlock_buffer(nbh);
	hfs_seal(sb, nbh);
	if (l == c->nlevels - 1) {
		sbi->root_blocknr = hfs_node_ref(sbi, nb);
	} else {
		struct hfs_node_ptr *p = node_ptr(c->bh[l + 1], c->idx[l + 1]);

		p->blocknr = cpu_to_le64(hfs_node_ref(sbi, nb));
		p->gen = cpu_to_le64(sbi->cur_gen);
		hfs_seal(sb, c->bh[l + 1]);
	}
	hfs_free_node_block(sb, old_nr);
	brelse(old);
	c->bh[l] = nbh;
	return 0;
}

/* ---- operazioni su foglia ---- */
static inline u32 leaf_data_end(struct buffer_head *bh)
{
	u32 n = node_nritems(bh);

	return n ? le32_to_cpu(leaf_item(bh, n - 1)->data_off) : HFS_BLOCK_SIZE;
}

static inline int leaf_free(struct buffer_head *bh)
{
	return (int)leaf_data_end(bh) - (int)(HDR_SZ + node_nritems(bh) * sizeof(struct hfs_leaf_item));
}

static int leaf_check_packed(struct buffer_head *bh)
{
	u32 n = node_nritems(bh), i, prev = HFS_BLOCK_SIZE;

	for (i = 0; i < n; i++) {
		struct hfs_leaf_item *it = leaf_item(bh, i);
		u32 off = le32_to_cpu(it->data_off), size = le32_to_cpu(it->data_size);

		if (off + size != prev || off < HDR_SZ + n * sizeof(*it))
			return -EUCLEAN;
		prev = off;
	}
	return 0;
}

static void leaf_insert(struct buffer_head *bh, u32 pos, const struct hfs_key *key, const void *data, u32 len)
{
	u32 n = node_nritems(bh), i;
	u32 data_end = leaf_data_end(bh);
	u32 hi = pos ? le32_to_cpu(leaf_item(bh, pos - 1)->data_off) : HFS_BLOCK_SIZE;
	struct hfs_leaf_item *it;

	if (hi > data_end)	/* sposta in basso i dati degli elementi pos..n-1 */
		memmove(bh->b_data + data_end - len, bh->b_data + data_end, hi - data_end);
	for (i = pos; i < n; i++) {
		it = leaf_item(bh, i);
		it->data_off = cpu_to_le32(le32_to_cpu(it->data_off) - len);
	}
	memmove(leaf_item(bh, pos + 1), leaf_item(bh, pos), (n - pos) * sizeof(*it));
	it = leaf_item(bh, pos);
	it->key = *key;
	it->data_off = cpu_to_le32(hi - len);
	it->data_size = cpu_to_le32(len);
	if (len)
		memcpy(bh->b_data + hi - len, data, len);
	set_nritems(bh, n + 1);
}

static void leaf_delete(struct buffer_head *bh, u32 pos)
{
	u32 n = node_nritems(bh), i;
	struct hfs_leaf_item *it = leaf_item(bh, pos);
	u32 off = le32_to_cpu(it->data_off), size = le32_to_cpu(it->data_size);
	u32 data_end = leaf_data_end(bh);

	if (off > data_end)
		memmove(bh->b_data + data_end + size, bh->b_data + data_end, off - data_end);
	for (i = pos + 1; i < n; i++) {
		struct hfs_leaf_item *o = leaf_item(bh, i);

		o->data_off = cpu_to_le32(le32_to_cpu(o->data_off) + size);
	}
	memmove(leaf_item(bh, pos), leaf_item(bh, pos + 1), (n - pos - 1) * sizeof(*it));
	set_nritems(bh, n - 1);
}

static void node_insert_ptr(struct buffer_head *bh, u32 pos, const struct hfs_key *key, u64 blocknr, u64 gen)
{
	u32 n = node_nritems(bh);
	struct hfs_node_ptr *p;

	memmove(node_ptr(bh, pos + 1), node_ptr(bh, pos), (n - pos) * sizeof(*p));
	p = node_ptr(bh, pos);
	p->key = *key;
	p->blocknr = cpu_to_le64(blocknr);
	p->gen = cpu_to_le64(gen);
	set_nritems(bh, n + 1);
}

static void node_remove_ptr(struct buffer_head *bh, u32 pos)
{
	u32 n = node_nritems(bh);

	memmove(node_ptr(bh, pos), node_ptr(bh, pos + 1), (n - pos - 1) * sizeof(struct hfs_node_ptr));
	set_nritems(bh, n - 1);
}

/* Dopo che la prima chiave di un nodo e' cambiata, aggiorna i genitori. */
static void update_first_keys(struct hfs_cursor *c, int from)
{
	int l;

	for (l = from; l + 1 < c->nlevels; l++) {
		struct hfs_key k;

		first_key(c->bh[l], &k);
		node_ptr(c->bh[l + 1], c->idx[l + 1])->key = k;
		hfs_seal(c->sb, c->bh[l + 1]);
		if (c->idx[l + 1] != 0)
			break;
	}
}

/* Crea una nuova radice sopra l'attuale. */
static int make_root(struct hfs_cursor *c)
{
	struct hfs_sb_info *sbi = HFS_SB(c->sb);
	int top = c->nlevels - 1;
	struct buffer_head *r;
	struct hfs_key k;

	if (c->nlevels >= HFS_MAX_LEVEL)
		return -EUCLEAN;
	r = new_node(c->sb, top + 1);
	if (IS_ERR(r))
		return PTR_ERR(r);
	first_key(c->bh[top], &k);
	node_insert_ptr(r, 0, &k, hfs_node_ref(sbi, c->bh[top]->b_blocknr), sbi->cur_gen);
	hfs_seal(c->sb, r);
	sbi->root_blocknr = hfs_node_ref(sbi, r->b_blocknr);
	sbi->tree_height = c->nlevels + 1;
	c->bh[top + 1] = r;
	c->idx[top + 1] = 0;
	c->nlevels++;
	return 0;
}

static int split_internal(struct hfs_cursor *c, int level, const struct hfs_key *key)
{
	struct hfs_sb_info *sbi = HFS_SB(c->sb);
	struct buffer_head *n1 = c->bh[level], *n2, *p;
	u32 n = node_nritems(n1), half = n / 2, pi;
	struct hfs_key k2;
	int ret;

	if (level == c->nlevels - 1) {
		ret = make_root(c);
		if (ret)
			return ret;
	}
	p = c->bh[level + 1];
	pi = c->idx[level + 1];
	n2 = new_node(c->sb, level);
	if (IS_ERR(n2))
		return PTR_ERR(n2);
	memcpy(node_ptr(n2, 0), node_ptr(n1, half), (n - half) * sizeof(struct hfs_node_ptr));
	set_nritems(n2, n - half);
	set_nritems(n1, half);
	first_key(n2, &k2);
	node_insert_ptr(p, pi + 1, &k2, hfs_node_ref(sbi, n2->b_blocknr), sbi->cur_gen);
	hfs_seal(c->sb, n1);
	hfs_seal(c->sb, n2);
	hfs_seal(c->sb, p);
	if (hfs_key_cmp(key, &k2) >= 0) {
		brelse(n1);
		c->bh[level] = n2;
		c->idx[level + 1] = pi + 1;
	} else {
		brelse(n2);
	}
	return 0;
}

static int split_leaf(struct hfs_cursor *c, const struct hfs_key *key)
{
	struct hfs_sb_info *sbi = HFS_SB(c->sb);
	struct buffer_head *l1 = c->bh[0], *l2, *p;
	u32 n = node_nritems(l1), i, s = 0, acc = 0, total = 0, pi, moved, shift, hi;
	struct hfs_key k2;
	int ret;

	if (n < 2)
		return -EUCLEAN;
	if (c->nlevels == 1) {
		ret = make_root(c);
		if (ret)
			return ret;
	}
	p = c->bh[1];
	pi = c->idx[1];
	for (i = 0; i < n; i++)
		total += sizeof(struct hfs_leaf_item) + le32_to_cpu(leaf_item(l1, i)->data_size);
	for (i = 0; i < n; i++) {
		acc += sizeof(struct hfs_leaf_item) + le32_to_cpu(leaf_item(l1, i)->data_size);
		if (acc >= total / 2) {
			s = i + 1;
			break;
		}
	}
	if (s < 1)
		s = 1;
	if (s > n - 1)
		s = n - 1;
	l2 = new_node(c->sb, 0);
	if (IS_ERR(l2))
		return PTR_ERR(l2);
	/* gli elementi s..n-1 occupano [data_end, off[s-1]) */
	hi = le32_to_cpu(leaf_item(l1, s - 1)->data_off);
	moved = hi - leaf_data_end(l1);
	memcpy(l2->b_data + HFS_BLOCK_SIZE - moved, l1->b_data + leaf_data_end(l1), moved);
	shift = HFS_BLOCK_SIZE - hi;
	memcpy(leaf_item(l2, 0), leaf_item(l1, s), (n - s) * sizeof(struct hfs_leaf_item));
	for (i = 0; i < n - s; i++) {
		struct hfs_leaf_item *it = leaf_item(l2, i);

		it->data_off = cpu_to_le32(le32_to_cpu(it->data_off) + shift);
	}
	set_nritems(l2, n - s);
	set_nritems(l1, s);
	memset(l1->b_data + HDR_SZ + s * sizeof(struct hfs_leaf_item), 0,
	       leaf_data_end(l1) - (HDR_SZ + s * sizeof(struct hfs_leaf_item)) + 0);	/* niente residui */
	first_key(l2, &k2);
	node_insert_ptr(p, pi + 1, &k2, hfs_node_ref(sbi, l2->b_blocknr), sbi->cur_gen);
	hfs_seal(c->sb, l1);
	hfs_seal(c->sb, l2);
	hfs_seal(c->sb, p);
	if (hfs_key_cmp(key, &k2) >= 0) {
		brelse(l1);
		c->bh[0] = l2;
		c->idx[1] = pi + 1;
	} else {
		brelse(l2);
	}
	return 0;
}

/*
 * Discesa con copia di ogni nodo del percorso. Se ins_len > 0 garantisce che la foglia
 * abbia spazio per un elemento di ins_len byte (dividendo nodi se serve). Alla fine
 * idx[0] e' il primo elemento >= key.
 */
static int cow_seek(struct hfs_cursor *c, const struct hfs_key *key, u32 ins_len)
{
	struct hfs_sb_info *sbi = HFS_SB(c->sb);
	struct buffer_head *bh;
	u64 blocknr = sbi->root_blocknr;
	int level = -1, ret;

	hfs_cursor_release(c);
	for (;;) {
		bh = hfs_read_node(c->sb, blocknr, level);
		if (IS_ERR(bh)) {
			ret = PTR_ERR(bh);
			goto err;
		}
		level = node_level(bh);
		if (c->nlevels == 0)
			c->nlevels = level + 1;
		c->bh[level] = bh;
		ret = cow_level(c, level);
		if (ret)
			goto err;
		if (level == 0)
			break;
		if (ins_len && node_nritems(c->bh[level]) >= HFS_NODE_MAX_PTRS - 1) {
			ret = split_internal(c, level, key);
			if (ret)
				goto err;
		}
		bh = c->bh[level];
		c->idx[level] = node_find_child(bh, key);
		blocknr = le64_to_cpu(node_ptr(bh, c->idx[level])->blocknr);
		level--;
	}
	ret = leaf_check_packed(c->bh[0]);
	if (ret)
		goto err;
	for (;;) {
		c->idx[0] = leaf_find(c->bh[0], key);
		if (!ins_len || leaf_free(c->bh[0]) >= (int)(ins_len + sizeof(struct hfs_leaf_item)))
			break;
		ret = split_leaf(c, key);
		if (ret)
			goto err;
	}
	return 0;
err:
	hfs_cursor_release(c);
	return ret;
}

static void collapse_root(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);

	for (;;) {
		struct buffer_head *r = hfs_read_node(sb, sbi->root_blocknr, -1);
		u64 child;

		if (IS_ERR(r))
			return;
		if (node_level(r) == 0 || node_nritems(r) != 1) {
			brelse(r);
			return;
		}
		child = le64_to_cpu(node_ptr(r, 0)->blocknr);
		free_node(sb, r);
		brelse(r);
		sbi->root_blocknr = child;
		if (sbi->tree_height > 1)
			sbi->tree_height--;
	}
}

/*
 * Foglia che contiene (o segue) la chiave 'from': blocco, ultima chiave e se e' gia' stata copiata in questa generazione.
 * Lettura (tree_lock in lettura o scrittura). -ENOENT oltre l'ultima.
 */
int hfs_leaf_at(struct hfs_cursor *c, const struct hfs_key *from, u64 *blk, struct hfs_key *last, bool *cur)
{
	struct hfs_sb_info *sbi = HFS_SB(c->sb);
	int ret = seek_leaf(c, from), n;

	if (ret)
		return ret;
	if (c->idx[0] >= node_nritems(c->bh[0])) {
		ret = next_leaf(c);
		if (ret) {
			hfs_cursor_release(c);
			return ret;
		}
	}
	n = node_nritems(c->bh[0]);
	if (!n) {
		hfs_cursor_release(c);
		return -ENOENT;
	}
	*blk = c->bh[0]->b_blocknr;
	*last = leaf_item(c->bh[0], n - 1)->key;
	*cur = le64_to_cpu(NH(c->bh[0])->gen) == sbi->cur_gen;
	return 0;
}

/* Copia (COW) il percorso fino alla foglia che contiene 'key', senza modificare nulla (tree_lock in scrittura). */
int hfs_leaf_touch(struct hfs_cursor *c, const struct hfs_key *key)
{
	int ret = cow_seek(c, key, 0);

	if (!ret)
		hfs_cursor_release(c);
	return ret;
}

/* Toglie il nodo vuoto al livello l dal suo genitore, a cascata. */
static int remove_empty(struct hfs_cursor *c, int l)
{
	struct buffer_head *p;
	u32 pi;

	free_node(c->sb, c->bh[l]);
	if (l + 1 >= c->nlevels)
		return -EUCLEAN;		/* l'albero non puo' restare vuoto */
	p = c->bh[l + 1];
	pi = c->idx[l + 1];
	node_remove_ptr(p, pi);
	hfs_seal(c->sb, p);
	if (node_nritems(p) == 0)
		return remove_empty(c, l + 1);
	if (pi == 0)
		update_first_keys(c, l + 1);
	return 0;
}

int hfs_item_insert(struct super_block *sb, const struct hfs_key *key, const void *data, u32 len)
{
	struct hfs_cursor c;
	int ret;

	if (len > HFS_MAX_ITEM_DATA)
		return -EINVAL;
	hfs_cursor_init(&c, sb);
	ret = cow_seek(&c, key, len);
	if (ret)
		return ret;
	if (c.idx[0] < node_nritems(c.bh[0]) && !hfs_key_cmp(&leaf_item(c.bh[0], c.idx[0])->key, key)) {
		ret = -EEXIST;
		goto out;
	}
	leaf_insert(c.bh[0], c.idx[0], key, data, len);
	hfs_seal(sb, c.bh[0]);
	if (c.idx[0] == 0)
		update_first_keys(&c, 0);
out:
	hfs_cursor_release(&c);
	return ret;
}

int hfs_item_delete(struct super_block *sb, const struct hfs_key *key)
{
	struct hfs_cursor c;
	int ret = 0;

	hfs_cursor_init(&c, sb);
	ret = cow_seek(&c, key, 0);
	if (ret)
		return ret;
	if (c.idx[0] >= node_nritems(c.bh[0]) || hfs_key_cmp(&leaf_item(c.bh[0], c.idx[0])->key, key)) {
		ret = -ENOENT;
		goto out;
	}
	leaf_delete(c.bh[0], c.idx[0]);
	if (node_nritems(c.bh[0]) == 0 && c.nlevels > 1) {
		ret = remove_empty(&c, 0);
	} else {
		hfs_seal(sb, c.bh[0]);
		if (c.idx[0] == 0)
			update_first_keys(&c, 0);
	}
out:
	hfs_cursor_release(&c);
	if (!ret)
		collapse_root(sb);
	return ret;
}

/*
 * Scrive l'elemento con una sola discesa quando sta nella foglia: stessa dimensione (sul posto), dimensione diversa
 * (tolto e rimesso nella stessa posizione) o, con create, elemento nuovo. Se non ci sta si passa da cancellazione e
 * inserimento, che dividono la foglia.
 */
static int item_put(struct super_block *sb, const struct hfs_key *key, const void *data, u32 len, bool create)
{
	struct hfs_cursor c;
	struct hfs_leaf_item *it = NULL;
	struct buffer_head *bh;
	int ret, have = 0;
	bool found;
	u32 pos;

	if (len > HFS_MAX_ITEM_DATA)
		return -EINVAL;
	hfs_cursor_init(&c, sb);
	ret = cow_seek(&c, key, 0);
	if (ret)
		return ret;
	bh = c.bh[0];
	pos = c.idx[0];
	found = pos < node_nritems(bh) && !hfs_key_cmp(&leaf_item(bh, pos)->key, key);
	if (!found && !create) {
		hfs_cursor_release(&c);
		return -ENOENT;
	}
	if (found) {
		it = leaf_item(bh, pos);
		if (le32_to_cpu(it->data_size) == len) {
			memcpy(bh->b_data + le32_to_cpu(it->data_off), data, len);
			goto done;
		}
		have = le32_to_cpu(it->data_size) + sizeof(*it);
	}
	if (leaf_free(bh) + have >= (int)(len + sizeof(*it))) {
		if (found)
			leaf_delete(bh, pos);
		leaf_insert(bh, pos, key, data, len);
		if (!found && pos == 0) {
			hfs_seal(sb, bh);
			update_first_keys(&c, 0);
			hfs_cursor_release(&c);
			return 0;
		}
		goto done;
	}
	hfs_cursor_release(&c);
	if (found) {
		ret = hfs_item_delete(sb, key);
		if (ret)
			return ret;
	}
	return hfs_item_insert(sb, key, data, len);
done:
	hfs_seal(sb, bh);
	hfs_cursor_release(&c);
	return 0;
}

#define HFS_DROP_EXTS	64

struct hfs_drop_ext {
	u64 phys, n;
};

/*
 * Voci dell'inode ino nella foglia, da pos: la posizione dopo l'ultima se si possono togliere in blocco (inode,
 * estensioni semplici, checksum, attributi e contatori, tutte nella foglia), 0 altrimenti. Le estensioni da liberare
 * si aggiungono a ext.
 */
static u32 leaf_object(struct buffer_head *bh, u32 pos, u64 ino, bool root, struct hfs_drop_ext *ext, u32 *next)
{
	u32 n = node_nritems(bh), end, found = *next;

	for (end = pos; end < n && le64_to_cpu(leaf_item(bh, end)->key.objectid) == ino; end++) {
		struct hfs_leaf_item *it = leaf_item(bh, end);
		const struct hfs_file_extent *fe;

		switch (it->key.type) {
		case HFS_INODE_ITEM:
		case HFS_XATTR_ITEM:
		case HFS_CSUM_ITEM:
		case HFS_STATS_ITEM:
			break;
		case HFS_FILE_EXTENT_ITEM:
			if (le32_to_cpu(it->data_size) < sizeof(*fe))
				return 0;
			fe = (const void *)(bh->b_data + le32_to_cpu(it->data_off));
			if (fe->kind == HFS_EXT_INLINE)
				break;
			if ((fe->kind != HFS_EXT_PLAIN && fe->kind != HFS_EXT_PREALLOC) || found == HFS_DROP_EXTS ||
			    !le64_to_cpu(fe->nblocks) || le64_to_cpu(fe->nblocks) > HFS_MAX_EXTENT_BLOCKS)
				return 0;
			ext[found].phys = le64_to_cpu(fe->phys_block);
			ext[found].n = le64_to_cpu(fe->nblocks);
			found++;
			break;
		default:
			return 0;
		}
	}
	if (end == n && !root)		/* le voci possono continuare nella foglia successiva */
		return 0;
	*next = found;
	return end;
}

/*
 * Eliminazione di inode senza nomi con una sola discesa: quelli di inos (in ordine crescente) che stanno per intero
 * nella foglia del primo. Restituisce quanti, dall'inizio dell'elenco, sono stati eliminati; 0 se il primo non si presta
 * (si va per tipo); negativo in caso di errore. tree_lock in scrittura.
 */
int hfs_drop_objects_leaf(struct super_block *sb, const u64 *inos, u32 nr)
{
	struct hfs_key key = hfs_mkkey(inos[0], HFS_INODE_ITEM, 0);
	struct hfs_drop_ext *ext;
	struct hfs_cursor c;
	struct buffer_head *bh;
	u32 pos, end, i, done = 0, next = 0, first = U32_MAX;
	bool root;
	u64 b;
	int ret;

	ext = kmalloc_array(HFS_DROP_EXTS, sizeof(*ext), GFP_NOFS);
	if (!ext)
		return 0;
	hfs_cursor_init(&c, sb);
	ret = cow_seek(&c, &key, 0);
	if (ret)
		goto out;
	bh = c.bh[0];
	root = c.nlevels == 1;
	pos = c.idx[0];
	while (done < nr) {
		key = hfs_mkkey(inos[done], HFS_INODE_ITEM, 0);
		if (done)
			pos = leaf_find(bh, &key);
		if (pos >= node_nritems(bh) || hfs_key_cmp(&leaf_item(bh, pos)->key, &key))
			break;
		end = leaf_object(bh, pos, inos[done], root, ext, &next);
		if (!end)
			break;
		for (i = pos; i < end; i++)
			leaf_delete(bh, pos);
		if (!done)
			first = pos;
		done++;
	}
	if (done) {
		hfs_seal(sb, bh);
		if (!first && node_nritems(bh))
			update_first_keys(&c, 0);
	}
	hfs_cursor_release(&c);
	if (done)
		collapse_root(sb);
	for (i = 0; i < next; i++)
		for (b = 0; b < ext[i].n; b++)
			hfs_free_block(sb, ext[i].phys + b);
	ret = done;
out:
	kfree(ext);
	return ret;
}

int hfs_item_update(struct super_block *sb, const struct hfs_key *key, const void *data, u32 len)
{
	return item_put(sb, key, data, len, false);
}

int hfs_item_replace(struct super_block *sb, const struct hfs_key *key, const void *data, u32 len)
{
	return item_put(sb, key, data, len, true);
}

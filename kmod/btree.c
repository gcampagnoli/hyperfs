// SPDX-License-Identifier: GPL-2.0
/* Lettura del B+tree HyperFS. Tutto cio' che arriva dal disco e' ostile: si controlla. */
#include <linux/slab.h>
#include "hyperfs.h"

static inline u32 node_nritems(const struct buffer_head *bh)
{
	return le32_to_cpu(((const struct hfs_node_header *)bh->b_data)->nritems);
}

static inline u8 node_level(const struct buffer_head *bh)
{
	return ((const struct hfs_node_header *)bh->b_data)->level;
}

static struct hfs_leaf_item *leaf_item(struct buffer_head *bh, u32 i)
{
	return (struct hfs_leaf_item *)(bh->b_data + sizeof(struct hfs_node_header)) + i;
}

static struct hfs_node_ptr *node_ptr(struct buffer_head *bh, u32 i)
{
	return (struct hfs_node_ptr *)(bh->b_data + sizeof(struct hfs_node_header)) + i;
}

/* Legge un nodo e ne verifica magic, posizione, checksum, livello e numero di elementi. */
static struct buffer_head *hfs_read_node(struct super_block *sb, u64 blocknr, int want_level)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_node_header *h;
	struct buffer_head *bh;
	u32 n, csum;

	if (blocknr < HFS_FIRST_DATA_BLOCK || blocknr >= sbi->total_blocks) {
		pr_err_ratelimited("hyperfs: nodo %llu fuori dal volume\n", blocknr);
		return ERR_PTR(-EUCLEAN);
	}
	bh = sb_bread(sb, blocknr);
	if (!bh)
		return ERR_PTR(-EIO);
	h = (struct hfs_node_header *)bh->b_data;
	n = le32_to_cpu(h->nritems);
	csum = crc32c(~0u, bh->b_data + 4, HFS_BLOCK_SIZE - 4);
	if (le32_to_cpu(h->magic) != HFS_NODE_MAGIC || le64_to_cpu(h->blocknr) != blocknr ||
	    le32_to_cpu(h->csum) != csum || h->level >= HFS_MAX_LEVEL ||
	    (want_level >= 0 && h->level != want_level) ||
	    sizeof(*h) + (u64)n * (h->level ? sizeof(struct hfs_node_ptr) : sizeof(struct hfs_leaf_item)) > HFS_BLOCK_SIZE ||
	    n == 0) {
		pr_err_ratelimited("hyperfs: nodo %llu corrotto\n", blocknr);
		brelse(bh);
		return ERR_PTR(-EUCLEAN);
	}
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

/* Discende dal livello 'from' (il cui idx e' gia' impostato) fino alla foglia, scegliendo 'edge'. */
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

/* Si sposta sulla prima voce della foglia successiva. */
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
			int ret;

			c->idx[l]--;
			ret = descend(c, l, true);
			if (ret)
				return ret;
			return 0;
		}
	}
	return -ENOENT;
}

static int seek_leaf(struct hfs_cursor *c, const struct hfs_key *key)
{
	struct hfs_sb_info *sbi = HFS_SB(c->sb);
	struct buffer_head *bh;
	u64 blocknr = sbi->root_blocknr;
	int level = -1, lo, hi;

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
		/* ultimo figlio con chiave <= key (0 se non ce n'e') */
		lo = 0; hi = node_nritems(bh) - 1;
		while (lo < hi) {
			int mid = (lo + hi + 1) / 2;

			if (hfs_key_cmp(&node_ptr(bh, mid)->key, key) <= 0)
				lo = mid;
			else
				hi = mid - 1;
		}
		c->idx[level] = lo;
		blocknr = le64_to_cpu(node_ptr(bh, lo)->blocknr);
		level--;
		/* i livelli piu' bassi che non sono ancora stati riempiti non vanno liberati */
	}
	/* primo elemento >= key nella foglia (n se tutti sono minori) */
	lo = 0; hi = node_nritems(bh);
	while (lo < hi) {
		int mid = (lo + hi) / 2;

		if (hfs_key_cmp(&leaf_item(bh, mid)->key, key) < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	c->idx[0] = lo;
	return 0;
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
	if (off < sizeof(struct hfs_node_header) + n * sizeof(*it) || (u64)off + size > HFS_BLOCK_SIZE) {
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

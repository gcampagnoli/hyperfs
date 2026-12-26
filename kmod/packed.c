// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HyperFS: foglia PACKED.
 *
 * Un file PACKED e' una sequenza di chunk (compressi con zstd o grezzi) condivisi fra file con conteggio dei
 * riferimenti. I chunk stanno impilati in segmenti (run contigue di blocchi) e hanno ciascuno il proprio crc32c.
 * Il kernel decomprime in lettura e fa da solo il ripristino (PACKED -> PLAIN); in archiviazione NON si fida
 * di cio' che riceve: ogni chunk, anche quello che esiste gia', viene confrontato byte per byte con il file.
 * Tutte le modifiche di una archiviazione/ripristino avvengono in UNA transazione.
 */
#include <linux/hash.h>
#include <linux/sort.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/pagemap.h>
#include <linux/xarray.h>
#include <linux/zstd.h>
#include <linux/unaligned.h>
#include "hyperfs.h"

/* ------------------------------------------------------------------ elementi chunk e segmento */
static inline u64 hash_id(const u8 *h) { return get_unaligned_le64(h); }

static int chunk_get(struct super_block *sb, u64 id, struct hfs_chunk_item *ci)
{
	struct hfs_key k = hfs_mkkey(HFS_CHUNK_OBJ, HFS_CHUNK_ITEM, id);
	u32 len;
	int ret = hfs_item_get(sb, &k, ci, sizeof(*ci), &len);

	if (ret == -EOVERFLOW || (!ret && len != sizeof(*ci)))
		return -EUCLEAN;
	return ret;
}

static int chunk_put(struct super_block *sb, u64 id, const struct hfs_chunk_item *ci)
{
	struct hfs_key k = hfs_mkkey(HFS_CHUNK_OBJ, HFS_CHUNK_ITEM, id);

	return hfs_item_replace(sb, &k, ci, sizeof(*ci));
}

static int seg_get(struct super_block *sb, u64 start, struct hfs_segment_item *sg)
{
	struct hfs_key k = hfs_mkkey(HFS_CHUNK_OBJ, HFS_SEGMENT_ITEM, start);
	u32 len;
	int ret = hfs_item_get(sb, &k, sg, sizeof(*sg), &len);

	if (ret == -ENOENT || ret == -EOVERFLOW || (!ret && len != sizeof(*sg)))
		return -EUCLEAN;
	return ret;
}

static int seg_put(struct super_block *sb, u64 start, const struct hfs_segment_item *sg)
{
	struct hfs_key k = hfs_mkkey(HFS_CHUNK_OBJ, HFS_SEGMENT_ITEM, start);

	return hfs_item_replace(sb, &k, sg, sizeof(*sg));
}

/* ------------------------------------------------------------------ dizionari */
/*
 * Parametri del modulo (modificabili a caldo in /sys/module/hyperfs/parameters/):
 *  cache_kb       tetto di memoria della cache dei dizionari di decompressione (0 = nessun tetto);
 *                 oltre il tetto si espellono i dizionari meno usati (mai quelli in uso).
 *  max_dict_bytes dimensione massima di un dizionario nuovo (il formato arriva a HFS_MAX_DICT).
 *  numa_replicas  0 = nessuna affinita'; N>0 = fino a N copie per dizionario, ciascuna sul nodo NUMA della
 *                 CPU che la legge per prima; le altre CPU usano la copia piu' vicina disponibile.
 */
static unsigned int cache_kb = 4096;
module_param(cache_kb, uint, 0644);
MODULE_PARM_DESC(cache_kb, "tetto (KiB) della cache dei dizionari di decompressione; 0 = illimitato");
static unsigned int max_dict_bytes = HFS_MAX_DICT;
module_param(max_dict_bytes, uint, 0644);
MODULE_PARM_DESC(max_dict_bytes, "dimensione massima (byte) dei dizionari nuovi (16..32768)");
static unsigned int numa_replicas;
module_param(numa_replicas, uint, 0644);
MODULE_PARM_DESC(numa_replicas, "affinita' NUMA: copie per dizionario e spazi zstd sul nodo locale (0 = disattivata, predefinito; senza effetto con un solo nodo)");

#define DD_NODE_BITS 10
#define DD_KEY(id, node) (((unsigned long)(id) << DD_NODE_BITS) | (unsigned long)(node))
/* costo stimato di un dizionario in cache: i suoi byte piu' le tabelle zstd (~32 KiB) */
#define DD_OVERHEAD (32u * 1024)

struct hfs_ddict {
	zstd_ddict *dd;
	void *buf;
	u32 id, users, charge;
	int node;
	u64 stamp;
};

static void *zmem_alloc(void *opaque, size_t size)
{
	return kvmalloc_node(size, GFP_NOFS, (int)(long)opaque - 1);	/* opaque = nodo + 1, 0 = nessuno */
}
static void zmem_free(void *opaque, void *p) { kvfree(p); }

static int dict_get(struct super_block *sb, u32 id, struct hfs_dict_item *di)
{
	struct hfs_key k = hfs_mkkey(HFS_CHUNK_OBJ, HFS_DICT_ITEM, id);
	u32 len;
	int ret = hfs_item_get(sb, &k, di, sizeof(*di), &len);

	if (ret == -EOVERFLOW || (!ret && len != sizeof(*di)))
		return -EUCLEAN;
	return ret;
}

static int dict_put(struct super_block *sb, u32 id, const struct hfs_dict_item *di)
{
	struct hfs_key k = hfs_mkkey(HFS_CHUNK_OBJ, HFS_DICT_ITEM, id);

	return hfs_item_replace(sb, &k, di, sizeof(*di));
}

/* Byte di un dizionario (buf: almeno size byte); verifica crc32c e posizione. */
static int dict_read_bytes(struct super_block *sb, const struct hfs_dict_item *di, u8 *buf)
{
	u32 size = le32_to_cpu(di->size), nb = le32_to_cpu(di->nblocks), b, done = 0;
	u64 start = le64_to_cpu(di->start);

	if (!size || (size > HFS_MAX_DICT && size != HFS_MODEL_SIZE) || nb != DIV_ROUND_UP(size, HFS_BLOCK_SIZE) || start < HFS_FIRST_DATA_BLOCK ||
	    start + nb > HFS_SB(sb)->total_blocks)
		return -EUCLEAN;
	hfs_breadahead_range(sb, start, nb);
	for (b = 0; b < nb; b++) {
		struct buffer_head *bh = sb_bread(sb, start + b);
		u32 n = min_t(u32, HFS_BLOCK_SIZE, size - done);

		if (!bh)
			return -EIO;
		memcpy(buf + done, bh->b_data, n);
		brelse(bh);
		done += n;
	}
	if (crc32c(~0u, buf, size) != le32_to_cpu(di->crc)) {
		pr_err_ratelimited("hyperfs: CHECKSUM DIZIONARIO ERRATO (blocco %llu)\n", start);
		return -EIO;
	}
	return 0;
}

static void ddict_free_one(struct hfs_sb_info *sbi, struct hfs_ddict *d)
{
	xa_erase(&sbi->ddicts, DD_KEY(d->id, d->node));
	sbi->st_dc_bytes -= d->charge;
	zstd_free_ddict(d->dd);
	kvfree(d->buf);
	kfree(d);
}

/* Espelle i meno usati (dlock tenuto) finche' ci stanno altri 'need' byte; i dizionari in uso restano. */
static void ddict_make_room(struct hfs_sb_info *sbi, u32 need)
{
	u64 lim = (u64)READ_ONCE(cache_kb) << 10;

	while (lim && sbi->st_dc_bytes + need > lim) {
		struct hfs_ddict *d, *old = NULL;
		unsigned long i;

		xa_for_each(&sbi->ddicts, i, d)
			if (!d->users && (!old || d->stamp < old->stamp))
				old = d;
		if (!old)
			return;			/* tutto in uso: si sfora il tetto, momentaneamente */
		ddict_free_one(sbi, old);
		sbi->st_dc_evict++;
	}
}

static struct hfs_ddict *ddict_any(struct hfs_sb_info *sbi, u32 id, int nnodes, int *nrep)
{
	struct hfs_ddict *any = NULL;
	int n;

	for (n = 0; n < nnodes; n++) {
		struct hfs_ddict *o = xa_load(&sbi->ddicts, DD_KEY(id, n));

		if (o) {
			(*nrep)++;
			if (!any)
				any = o;
		}
	}
	return any;
}

/* Dizionario di decompressione in cache, con un uso preso (da rilasciare con ddict_put). */
static struct hfs_ddict *ddict_get(struct super_block *sb, u32 id)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	unsigned int reps = READ_ONCE(numa_replicas);
	struct hfs_dict_item di;
	struct hfs_ddict *d, *any = NULL;
	void *buf;
	int ret, node = 0, n, nrep = 0, nnodes = min_t(int, nr_node_ids, 1 << DD_NODE_BITS);
	u32 size;
	zstd_custom_mem cm;

	mutex_lock(&sbi->dlock);
	if (reps && nnodes > 1)
		node = min(numa_node_id(), nnodes - 1);
	d = xa_load(&sbi->ddicts, DD_KEY(id, node));
	if (!d && reps && nnodes > 1 && !(any = ddict_any(sbi, id, nnodes, &nrep))) {
		/* prima copia: sul nodo d'origine indicato dal demone (se c'e'), non su quello di chi legge per primo */
		if (!dict_get(sb, id, &di) && le32_to_cpu(di.home) && le32_to_cpu(di.home) <= nnodes)
			node = le32_to_cpu(di.home) - 1;
	}
	any = NULL;
	nrep = 0;
	if (!d && reps) {			/* copia di un altro nodo, se non si possono avere altre repliche */
		for (n = 0; n < nnodes; n++) {
			struct hfs_ddict *o = xa_load(&sbi->ddicts, DD_KEY(id, n));

			if (o) {
				nrep++;
				if (!any)
					any = o;
			}
		}
		if (any && nrep >= reps)
			d = any;
	} else if (!d) {
		d = xa_load(&sbi->ddicts, DD_KEY(id, 0));	/* affinita' disattivata: una sola copia (nodo 0) */
	}
	if (d)
		goto hit;
	ret = dict_get(sb, id, &di);
	if (ret) {
		d = ERR_PTR(ret);
		goto out;
	}
	if (le32_to_cpu(di.zdict_id) == HFS_MODEL_MAGIC) {	/* un modello non e' un dizionario zstd */
		d = ERR_PTR(-EUCLEAN);
		goto out;
	}
	size = le32_to_cpu(di.size);
	if (!size || size > HFS_MAX_DICT) {
		d = ERR_PTR(-EUCLEAN);
		goto out;
	}
	ddict_make_room(sbi, size + DD_OVERHEAD);
	cm.customAlloc = zmem_alloc;
	cm.customFree = zmem_free;
	cm.opaque = (void *)(long)(reps && nnodes > 1 ? node + 1 : 0);
	buf = kvmalloc_node(size, GFP_NOFS, reps && nnodes > 1 ? node : NUMA_NO_NODE);
	d = kzalloc(sizeof(*d), GFP_NOFS);
	if (!buf || !d) {
		kvfree(buf);
		kfree(d);
		d = ERR_PTR(-ENOMEM);
		goto out;
	}
	ret = dict_read_bytes(sb, &di, buf);
	if (!ret) {
		d->dd = zstd_create_ddict_byreference(buf, size, cm);
		if (!d->dd)
			ret = -EUCLEAN;
	}
	d->id = id;
	d->node = node;
	d->charge = size + DD_OVERHEAD;
	d->buf = buf;
	if (!ret)
		ret = xa_err(xa_store(&sbi->ddicts, DD_KEY(id, node), d, GFP_NOFS));
	if (ret) {
		if (d->dd)
			zstd_free_ddict(d->dd);
		kvfree(buf);
		kfree(d);
		d = ERR_PTR(ret);
		goto out;
	}
	sbi->st_dc_bytes += d->charge;
	sbi->st_dc_load++;
hit:
	d->users++;
	d->stamp = ++sbi->dclock;
out:
	mutex_unlock(&sbi->dlock);
	return d;
}

static void ddict_put(struct hfs_sb_info *sbi, struct hfs_ddict *d)
{
	mutex_lock(&sbi->dlock);
	d->users--;
	mutex_unlock(&sbi->dlock);
}

/* Toglie dalla cache tutte le copie del dizionario (la cancellazione avviene con tree_lock: nessun uso). */
static void ddict_drop(struct hfs_sb_info *sbi, u32 id)
{
	int n, nnodes = min_t(int, nr_node_ids, 1 << DD_NODE_BITS);

	mutex_lock(&sbi->dlock);
	for (n = 0; n < nnodes; n++) {
		struct hfs_ddict *d = xa_load(&sbi->ddicts, DD_KEY(id, n));

		if (d && !d->users)
			ddict_free_one(sbi, d);
	}
	mutex_unlock(&sbi->dlock);
}

static void ddict_drop_all(struct hfs_sb_info *sbi)
{
	unsigned long i;
	struct hfs_ddict *d;

	mutex_lock(&sbi->dlock);
	xa_for_each(&sbi->ddicts, i, d)
		ddict_free_one(sbi, d);
	mutex_unlock(&sbi->dlock);
	xa_destroy(&sbi->ddicts);
}

/* Somma delta ai riferimenti del dizionario (id != 0). */
static int dict_adjust(struct super_block *sb, u32 id, int delta)
{
	struct hfs_dict_item di;
	u32 refs;
	int ret;

	if (!id)
		return 0;
	ret = dict_get(sb, id, &di);
	if (ret == -ENOENT)
		return -EUCLEAN;
	if (ret)
		return ret;
	refs = le32_to_cpu(di.refs);
	if (delta < 0 && !refs)
		return -EUCLEAN;
	di.refs = cpu_to_le32(refs + delta);
	return dict_put(sb, id, &di);
}

/* ------------------------------------------------------------------ modelli dei codec con join, e nodi gia' ricostruiti */
struct hfs_model {
	u32 id, users;
	u64 stamp;
	u8 *data;			/* HFS_MODEL_SIZE byte */
};
struct hfs_ncache {
	u64 id, stamp;
	u32 len;
	u8 data[];
};

/* Modello in memoria con un uso preso (model_put). tree_lock preso: il contenuto di un DICT non cambia mai. */
static struct hfs_model *model_get(struct super_block *sb, u32 id)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_dict_item di;
	struct hfs_model *m;
	int i, victim = -1, ret;

	mutex_lock(&sbi->mlock);
	for (i = 0; i < ARRAY_SIZE(sbi->models); i++) {
		m = sbi->models[i];
		if (m && m->id == id)
			goto found;
		if (!m)
			victim = i;
		else if (!m->users && (victim < 0 || (sbi->models[victim] && m->stamp < sbi->models[victim]->stamp)))
			victim = i;
	}
	ret = dict_get(sb, id, &di);
	if (!ret && (le32_to_cpu(di.zdict_id) != HFS_MODEL_MAGIC || le32_to_cpu(di.size) != HFS_MODEL_SIZE))
		ret = -EUCLEAN;
	if (ret)
		goto fail;
	ret = -ENOMEM;
	m = kzalloc(sizeof(*m), GFP_NOFS);
	if (!m)
		goto fail;
	m->id = id;
	m->data = kvmalloc(HFS_MODEL_SIZE, GFP_NOFS);
	if (m->data)
		ret = dict_read_bytes(sb, &di, m->data);
	if (ret) {
		kvfree(m->data);
		kfree(m);
		goto fail;
	}
	if (victim < 0) {		/* tutti in uso: il modello vive solo per questo uso */
		m->users = 1;
		m->stamp = U64_MAX;
		mutex_unlock(&sbi->mlock);
		return m;
	}
	if (sbi->models[victim]) {
		kvfree(sbi->models[victim]->data);
		kfree(sbi->models[victim]);
	}
	sbi->models[victim] = m;
found:
	m->users++;
	m->stamp = ++sbi->mstamp;
	mutex_unlock(&sbi->mlock);
	return m;
fail:
	mutex_unlock(&sbi->mlock);
	return ERR_PTR(ret == -ENOENT ? -EUCLEAN : ret);
}

static void model_put(struct hfs_sb_info *sbi, struct hfs_model *m)
{
	if (!m)
		return;
	mutex_lock(&sbi->mlock);
	m->users--;
	if (m->stamp == U64_MAX && !m->users) {
		kvfree(m->data);
		kfree(m);
	}
	mutex_unlock(&sbi->mlock);
}

/* Il dizionario 'id' si cancella (refs == 0, tree_lock in scrittura): l'id potra' essere riusato. */
static void model_drop(struct hfs_sb_info *sbi, u32 id)
{
	int i;

	mutex_lock(&sbi->mlock);
	for (i = 0; i < ARRAY_SIZE(sbi->models); i++)
		if (sbi->models[i] && sbi->models[i]->id == id) {
			if (sbi->models[i]->users) {	/* in uso da un join fuori da tree_lock: lo libera l'ultimo model_put */
				sbi->models[i]->stamp = U64_MAX;
			} else {
				kvfree(sbi->models[i]->data);
				kfree(sbi->models[i]);
			}
			sbi->models[i] = NULL;
		}
	mutex_unlock(&sbi->mlock);
}

static bool ncache_lookup(struct hfs_sb_info *sbi, u64 id, u32 len, u8 *dst)
{
	bool hit = false;
	int i;

	mutex_lock(&sbi->mlock);
	for (i = 0; i < ARRAY_SIZE(sbi->ncache) && !hit; i++) {
		struct hfs_ncache *c = sbi->ncache[i];

		if (c && c->id == id && c->len == len) {
			memcpy(dst, c->data, len);
			c->stamp = ++sbi->mstamp;
			hit = true;
		}
	}
	mutex_unlock(&sbi->mlock);
	return hit;
}

static void ncache_insert(struct hfs_sb_info *sbi, u64 id, const u8 *data, u32 len)
{
	struct hfs_ncache *c = kvmalloc(struct_size(c, data, len), GFP_NOFS);
	int i, victim = 0;

	if (!c)
		return;
	c->id = id;
	c->len = len;
	memcpy(c->data, data, len);
	mutex_lock(&sbi->mlock);
	for (i = 0; i < ARRAY_SIZE(sbi->ncache); i++) {
		if (!sbi->ncache[i] || sbi->ncache[i]->id == id) {
			victim = i;
			break;
		}
		if (sbi->ncache[i]->stamp < sbi->ncache[victim]->stamp)
			victim = i;
	}
	c->stamp = ++sbi->mstamp;
	kvfree(sbi->ncache[victim]);
	sbi->ncache[victim] = c;
	mutex_unlock(&sbi->mlock);
}

static void ncache_drop(struct hfs_sb_info *sbi, u64 id)
{
	int i;

	mutex_lock(&sbi->mlock);
	for (i = 0; i < ARRAY_SIZE(sbi->ncache); i++)
		if (sbi->ncache[i] && sbi->ncache[i]->id == id) {
			kvfree(sbi->ncache[i]);
			sbi->ncache[i] = NULL;
		}
	mutex_unlock(&sbi->mlock);
}

static void model_free_all(struct hfs_sb_info *sbi)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(sbi->models); i++)
		if (sbi->models[i]) {
			kvfree(sbi->models[i]->data);
			kfree(sbi->models[i]);
			sbi->models[i] = NULL;
		}
	for (i = 0; i < ARRAY_SIZE(sbi->ncache); i++) {
		kvfree(sbi->ncache[i]);
		sbi->ncache[i] = NULL;
	}
}

/* ------------------------------------------------------------------ decodifica */
/*
 * Pool di spazi di lavoro zstd. Le letture PACKED girano con tree_lock in lettura (condiviso): un solo spazio di
 * lavoro per volume le serializzerebbe tutte. Gli spazi si allocano man mano (solo quando serve una decompressione in
 * piu') fino a zstd_workers; chi non ne trova uno libero aspetta. Con numa_replicas > 0 si preferisce uno spazio
 * allocato sul nodo della CPU che decomprime.
 */
static unsigned int zstd_workers;
module_param(zstd_workers, uint, 0444);
MODULE_PARM_DESC(zstd_workers, "decompressioni zstd concorrenti per volume, lette al primo uso (0 = una per CPU, al massimo 64)");

struct hfs_zws {
	struct list_head l;
	void *mem;
	int node;
};

static struct hfs_zws *zws_get(struct hfs_sb_info *sbi)
{
	int node = READ_ONCE(numa_replicas) && nr_node_ids > 1 ? numa_node_id() : NUMA_NO_NODE;
	bool waited = false;

	for (;;) {
		struct hfs_zws *w = NULL, *it;

		spin_lock(&sbi->zp_lock);
		if (!sbi->zp_max) {
			u32 m = READ_ONCE(zstd_workers) ? READ_ONCE(zstd_workers) : num_online_cpus();

			sbi->zp_max = clamp_t(u32, m, 1, 64);
			sbi->zws_size = zstd_dctx_workspace_bound();
		}
		list_for_each_entry(it, &sbi->zp_free, l) {
			if (!w)
				w = it;				/* qualunque, in mancanza di meglio */
			if (it->node == node) {
				w = it;
				break;
			}
		}
		if (w) {
			list_del(&w->l);
			sbi->zp_nfree--;
			if (waited)
				sbi->zp_waits++;
			spin_unlock(&sbi->zp_lock);
			return w;
		}
		if (sbi->zp_alloc < sbi->zp_max) {
			void *mem;

			sbi->zp_alloc++;
			spin_unlock(&sbi->zp_lock);
			w = kzalloc(sizeof(*w), GFP_NOFS);
			mem = kvmalloc_node(sbi->zws_size, GFP_NOFS, node);
			if (w && mem) {
				w->mem = mem;
				w->node = node;
				return w;
			}
			kfree(w);
			kvfree(mem);
			spin_lock(&sbi->zp_lock);
			sbi->zp_alloc--;
			if (!sbi->zp_alloc) {			/* nessuno ne ha uno: la memoria manca davvero */
				spin_unlock(&sbi->zp_lock);
				return NULL;
			}
		}
		spin_unlock(&sbi->zp_lock);
		waited = true;
		wait_event(sbi->zp_wq, READ_ONCE(sbi->zp_nfree) || READ_ONCE(sbi->zp_alloc) < READ_ONCE(sbi->zp_max));
	}
}

static void zws_put(struct hfs_sb_info *sbi, struct hfs_zws *w)
{
	spin_lock(&sbi->zp_lock);
	list_add(&w->l, &sbi->zp_free);
	sbi->zp_nfree++;
	spin_unlock(&sbi->zp_lock);
	wake_up(&sbi->zp_wq);
}

static void zws_free_all(struct hfs_sb_info *sbi)
{
	struct hfs_zws *w, *n;

	list_for_each_entry_safe(w, n, &sbi->zp_free, l) {
		list_del(&w->l);
		kvfree(w->mem);
		kfree(w);
	}
	sbi->zp_nfree = sbi->zp_alloc = 0;
}

static int zstd_dec(struct hfs_sb_info *sbi, void *dst, u32 dst_len, const void *src, u32 src_len,
		    const struct hfs_ddict *dd)
{
	struct hfs_zws *w = zws_get(sbi);
	zstd_dctx *ctx;
	size_t r;
	int ret = 0;

	if (!w)
		return -ENOMEM;
	ctx = zstd_init_dctx(w->mem, sbi->zws_size);
	if (!ctx) {
		ret = -ENOMEM;
		goto out;
	}
	if (dd)
		r = zstd_decompress_using_ddict(ctx, dst, dst_len, src, src_len, dd->dd);
	else
		r = zstd_decompress_dctx(ctx, dst, dst_len, src, src_len);
	if (zstd_is_error(r) || r != dst_len)
		ret = -EUCLEAN;
	atomic64_inc(&sbi->st_decomp);
out:
	zws_put(sbi, w);
	return ret;
}

/* Decomprime una sequenza di byte memorizzati (tree_lock tenuto, per leggere il dizionario). */
static int decode_bytes(struct super_block *sb, u8 codec, u32 dict_id, const u8 *comp, u32 comp_len, u8 *raw, u32 raw_len)
{
	struct hfs_ddict *dd = NULL;
	int ret;

	if (codec == HFS_CODEC_RAW) {
		if (comp_len != raw_len || dict_id)
			return -EUCLEAN;
		memcpy(raw, comp, raw_len);
		return 0;
	}
	if (codec != HFS_CODEC_ZSTD)
		return -EUCLEAN;
	if (dict_id) {
		dd = ddict_get(sb, dict_id);
		if (IS_ERR(dd))
			return PTR_ERR(dd);
	}
	ret = zstd_dec(HFS_SB(sb), raw, raw_len, comp, comp_len, dd);
	if (dd)
		ddict_put(HFS_SB(sb), dd);
	return ret;
}

/* Legge i byte memorizzati del chunk (tree_lock in lettura o scrittura) e ne verifica il crc32c. */
static int chunk_read_stored(struct super_block *sb, const struct hfs_chunk_item *ci, u8 *dst)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u32 comp = le32_to_cpu(ci->comp_len), off = le32_to_cpu(ci->seg_off), done = 0;
	u64 seg = le64_to_cpu(ci->seg_start);

	if (!comp || comp > HFS_MAX_CHUNK || seg < HFS_FIRST_DATA_BLOCK ||
	    seg + (((u64)off + comp + HFS_BLOCK_SIZE - 1) >> HFS_BLOCK_SHIFT) > sbi->total_blocks ||
	    off >= HFS_SEG_MAX_BLOCKS * HFS_BLOCK_SIZE)
		return -EUCLEAN;
	{	/* i chunk di un file stanno di seguito nei segmenti: oltre al chunk si legge anche la coda (di piu' su HDD, dove il seek costa) */
		u64 first = seg + (off >> HFS_BLOCK_SHIFT), last = READ_ONCE(sbi->rd_end);
		u32 need = ((off & (HFS_BLOCK_SIZE - 1)) + comp + HFS_BLOCK_SIZE - 1) >> HFS_BLOCK_SHIFT;
		u32 extra = sbi->media == HFS_MEDIA_HDD ? HFS_HDD_RA_TAIL : HFS_SSD_RA_TAIL;

		/* salto = questo chunk non segue, vicino, l'ultimo letto (conta cio' che costerebbe un seek) */
		sbi->st_rd_chunks++;
		if (first < last || first - last > HFS_SEEK_NEAR) {
			sbi->st_rd_seeks++;
			sbi->st_rd_seek_blocks += first > last ? first - last : last - first;
		}
		WRITE_ONCE(sbi->rd_end, first + need - 1);	/* ultimo blocco letto: il chunk seguente puo' iniziare nello stesso */

		if (first + need + extra > sbi->total_blocks)
			extra = sbi->total_blocks - first - need;
		hfs_breadahead_range(sb, first, need + extra);
	}
	while (done < comp) {
		u32 pos = off + done, in = pos & (HFS_BLOCK_SIZE - 1), n = min_t(u32, HFS_BLOCK_SIZE - in, comp - done);
		struct buffer_head *bh = sb_bread(sb, seg + (pos >> HFS_BLOCK_SHIFT));

		if (!bh)
			return -EIO;
		memcpy(dst + done, bh->b_data + in, n);
		brelse(bh);
		done += n;
	}
	if (crc32c(~0u, dst, comp) != le32_to_cpu(ci->crc)) {
		pr_err_ratelimited("hyperfs: CHECKSUM CHUNK ERRATO (segmento %llu, offset %u)\n", seg, off);
		return -EIO;
	}
	return 0;
}

/* Chunk decompresso in raw (raw_len byte); tmp: HFS_MAX_CHUNK byte. */
static int chunk_decode(struct super_block *sb, const struct hfs_chunk_item *ci, u8 *raw, u8 *tmp)
{
	u32 rl = le32_to_cpu(ci->raw_len);
	int ret;

	if (!rl || rl > HFS_MAX_CHUNK)
		return -EUCLEAN;
	ret = chunk_read_stored(sb, ci, tmp);
	if (ret)
		return ret;
	return decode_bytes(sb, ci->codec, le16_to_cpu(ci->dict_id), tmp, le32_to_cpu(ci->comp_len), raw, rl);
}

/* ------------------------------------------------------------------ segmento aperto */
static void oseg_ensure_buf(struct hfs_sb_info *sbi)
{
	if (!sbi->oseg.buf)
		sbi->oseg.buf = kmalloc(HFS_SEG_MAX_BLOCKS * HFS_BLOCK_SIZE, GFP_NOFS);
}

static void cc_free_all(struct hfs_sb_info *sbi);

void hfs_packed_free(struct hfs_sb_info *sbi)
{
	kfree(sbi->oseg.buf);
	sbi->oseg.buf = NULL;
	zws_free_all(sbi);
	cc_free_all(sbi);
	ddict_drop_all(sbi);
	model_free_all(sbi);
}

/* Chiude il segmento aperto: restituisce i blocchi in coda mai usati (o tutto il segmento se non ha chunk vivi). */
int hfs_seg_close(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_oseg *o = &sbi->oseg;
	struct hfs_segment_item sg;
	struct hfs_key k;
	u32 keep, i;
	int ret;

	if (!o->open)
		return 0;
	o->open = false;
	ret = seg_get(sb, o->start, &sg);
	if (ret)
		return ret;
	keep = DIV_ROUND_UP(o->used, HFS_BLOCK_SIZE);
	if (!le32_to_cpu(sg.live) || !keep) {
		for (i = 0; i < o->nblocks; i++)
			hfs_free_block(sb, o->start + i);
		k = hfs_mkkey(HFS_CHUNK_OBJ, HFS_SEGMENT_ITEM, o->start);
		return hfs_item_delete(sb, &k);
	}
	for (i = keep; i < o->nblocks; i++)
		hfs_free_block(sb, o->start + i);
	sg.nblocks = cpu_to_le32(keep);
	sg.used = cpu_to_le32(o->used);
	return seg_put(sb, o->start, &sg);
}

struct run { u64 start; u32 n; };
struct runlist { struct run *r; u32 cnt, next; };

/* Impila len byte in un segmento (aprendone uno nuovo dalla lista se non c'e' posto). */
static int seg_place(struct super_block *sb, struct runlist *rl, const u8 *data, u32 len, u64 *seg, u32 *off)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_oseg *o = &sbi->oseg;
	u32 first, last, b;
	int ret;

	if (!o->open || o->used + len > o->nblocks * HFS_BLOCK_SIZE) {
		struct hfs_segment_item sg = {};
		struct run *r;

		ret = hfs_seg_close(sb);
		if (ret)
			return ret;
		if (rl->next >= rl->cnt)
			return -EUCLEAN;		/* il piano e l'esecuzione non coincidono */
		oseg_ensure_buf(sbi);
		if (!o->buf)
			return -ENOMEM;
		r = &rl->r[rl->next++];
		sg.nblocks = cpu_to_le32(r->n);
		ret = seg_put(sb, r->start, &sg);
		if (ret)
			return ret;
		o->open = true;
		o->start = r->start;
		o->nblocks = r->n;
		o->used = 0;
		memset(o->buf, 0, r->n * HFS_BLOCK_SIZE);
	}
	*seg = o->start;
	*off = o->used;
	memcpy(o->buf + o->used, data, len);
	first = o->used >> HFS_BLOCK_SHIFT;
	last = (o->used + len - 1) >> HFS_BLOCK_SHIFT;
	o->used += len;
	for (b = first; b <= last; b++) {
		struct buffer_head *bh = sb_getblk(sb, o->start + b);

		if (!bh)
			return -ENOMEM;
		lock_buffer(bh);
		memcpy(bh->b_data, o->buf + (b << HFS_BLOCK_SHIFT), HFS_BLOCK_SIZE);
		set_buffer_uptodate(bh);
		unlock_buffer(bh);
		mark_buffer_dirty(bh);
		brelse(bh);
	}
	return 0;
}

static int seg_adjust_live(struct super_block *sb, u64 start, int delta, u32 used_at_least)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_segment_item sg;
	u32 live, i;
	int ret = seg_get(sb, start, &sg);

	if (ret)
		return ret;
	live = le32_to_cpu(sg.live);
	if (delta < 0 && !live)
		return -EUCLEAN;
	live += delta;
	if (!live && !(sbi->oseg.open && sbi->oseg.start == start)) {
		struct hfs_key k = hfs_mkkey(HFS_CHUNK_OBJ, HFS_SEGMENT_ITEM, start);

		for (i = 0; i < le32_to_cpu(sg.nblocks); i++)
			hfs_free_block(sb, start + i);
		return hfs_item_delete(sb, &k);
	}
	sg.live = cpu_to_le32(live);
	if (used_at_least > le32_to_cpu(sg.used))
		sg.used = cpu_to_le32(used_at_least);
	return seg_put(sb, start, &sg);
}

/* Toglie un riferimento a un chunk; a zero elimina il chunk (e il segmento se vuoto). */
static int chunk_deref(struct super_block *sb, u64 id)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_chunk_item ci;
	u32 refs;
	int ret = chunk_get(sb, id, &ci);

	if (ret == -ENOENT)
		return -EUCLEAN;
	if (ret)
		return ret;
	refs = le32_to_cpu(ci.refs);
	if (!refs)
		return -EUCLEAN;
	sbi->st_chunk_refs--;
	if (--refs) {
		ci.refs = cpu_to_le32(refs);
		return chunk_put(sb, id, &ci);
	} else {
		struct hfs_key k = hfs_mkkey(HFS_CHUNK_OBJ, HFS_CHUNK_ITEM, id);

		ret = hfs_item_delete(sb, &k);
		if (ret)
			return ret;
		sbi->st_chunks--;
		sbi->st_chunk_raw -= le32_to_cpu(ci.raw_len);
		sbi->st_chunk_stored -= le32_to_cpu(ci.comp_len);
		ret = dict_adjust(sb, le16_to_cpu(ci.dict_id), -1);
		if (ret)
			return ret;
		return seg_adjust_live(sb, le64_to_cpu(ci.seg_start), -1, 0);
	}
}


/* ------------------------------------------------------------------ sequenze condivise (dedup gerarchica) */
#define SEQ_BUF (sizeof(struct hfs_seq_item) + HFS_PACKED_MAX_REFS * sizeof(struct hfs_packed_ref))

static inline bool ref_seq(const struct hfs_packed_ref *r) { return le32_to_cpu(r->len) & HFS_SEQ_FLAG; }
static inline u32 ref_len(const struct hfs_packed_ref *r) { return le32_to_cpu(r->len) & ~HFS_SEQ_FLAG; }
static inline struct hfs_packed_ref *seq_refs(u8 *buf) { return (struct hfs_packed_ref *)(buf + sizeof(struct hfs_seq_item)); }

/* Il codec gia' preso dal volume (al montaggio o dalla prima archiviazione): qui non si carica nulla. */
static inline const struct hfs_codec_ops *hfs_codec_use_loaded(struct super_block *sb, u32 id)
{
	return id && id < HFS_ENC_SLOTS ? READ_ONCE(HFS_SB(sb)->codecs[id]) : NULL;
}

/* Legge e valida una sequenza (buf: SEQ_BUF byte). *n = numero di riferimenti. */
static int seq_get(struct super_block *sb, u64 id, u8 *buf, u32 *n)
{
	struct hfs_key k = hfs_mkkey(HFS_CHUNK_OBJ, HFS_SEQ_ITEM, id);
	const struct hfs_seq_item *h = (const void *)buf;
	const struct hfs_packed_ref *r;
	u64 sum = 0;
	u32 len, i;
	int ret = hfs_item_get(sb, &k, buf, SEQ_BUF, &len);

	if (ret == -ENOENT || ret == -EOVERFLOW)
		return -EUCLEAN;
	if (ret)
		return ret;
	*n = le32_to_cpu(h->nrefs);
	if (len < sizeof(*h) || *n < (h->enc ? 1 : 2) || *n > HFS_SEQ_MAX_REFS || len != sizeof(*h) + *n * sizeof(*r) ||
	    !h->depth || h->depth > HFS_SEQ_MAX_DEPTH || !le32_to_cpu(h->refs))
		return -EUCLEAN;
	r = seq_refs(buf);
	for (i = 0; i < *n; i++) {
		if (h->enc && (ref_seq(&r[i]) || !ref_len(&r[i]) || ref_len(&r[i]) > HFS_MAX_CHUNK))
			return -EUCLEAN;
		sum += ref_len(&r[i]);
	}
	if (h->enc) {		/* len e' la lunghezza codificata del contenuto dei figli */
		const struct hfs_codec_ops *co = hfs_codec_use_loaded(sb, h->enc);

		if (!co || h->depth != 1 || sum > HFS_ENC_MAX_DECODED || !co->valid(le16_to_cpu(h->width), h->eol))
			return -EUCLEAN;
		if (co->join)		/* la lunghezza la controlla join */
			sum = le64_to_cpu(h->len);
		else
			sum = co->len(sum, le16_to_cpu(h->width), h->eol);
		if (sum > HFS_ENC_MAX)
			return -EUCLEAN;
	}
	if (sum != le64_to_cpu(h->len) || sum > HFS_SEQ_FLAG - 1)
		return -EUCLEAN;
	return 0;
}

static int ref_release(struct super_block *sb, const struct hfs_packed_ref *r, u32 maxdepth);

/* Toglie un riferimento a una sequenza; a zero la elimina e rilascia i figli. maxdepth = profondita' ammessa. */
static int seq_deref(struct super_block *sb, u64 id, u32 maxdepth)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_seq_item *h;
	u8 *buf;
	u32 n, i, refs;
	int ret;

	if (!maxdepth)
		return -EUCLEAN;
	buf = kmalloc(SEQ_BUF, GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	h = (void *)buf;
	ret = seq_get(sb, id, buf, &n);
	if (ret)
		goto out;
	if (h->depth > maxdepth) {
		ret = -EUCLEAN;
		goto out;
	}
	refs = le32_to_cpu(h->refs);
	sbi->st_seq_refs--;
	if (--refs) {
		struct hfs_key k = hfs_mkkey(HFS_CHUNK_OBJ, HFS_SEQ_ITEM, id);

		h->refs = cpu_to_le32(refs);
		ret = hfs_item_replace(sb, &k, buf, sizeof(*h) + n * sizeof(struct hfs_packed_ref));
	} else {
		struct hfs_key k = hfs_mkkey(HFS_CHUNK_OBJ, HFS_SEQ_ITEM, id);

		ret = hfs_item_delete(sb, &k);
		sbi->st_seqs--;
		ncache_drop(sbi, id);
		if (!ret && h->enc == HFS_ENC_MP3)
			ret = dict_adjust(sb, le16_to_cpu(h->width), -1);
		for (i = 0; i < n && !ret; i++)
			ret = ref_release(sb, &seq_refs(buf)[i], h->depth - 1);
	}
out:
	kfree(buf);
	return ret;
}

/* Rilascia un riferimento (a chunk o a sequenza) di un file o di una sequenza. */
static int ref_release(struct super_block *sb, const struct hfs_packed_ref *r, u32 maxdepth)
{
	if (!ref_seq(r))
		return chunk_deref(sb, le64_to_cpu(r->id));
	return seq_deref(sb, le64_to_cpu(r->id), maxdepth);
}

/* Aggiunge al vettore i chunk (appiattiti) di un riferimento. */
struct flat {
	struct hfs_packed_ref *refs;
	u32 n, cap;
};

static int flat_ref(struct super_block *sb, const struct hfs_packed_ref *r, u32 maxdepth, struct flat *o);

static int flat_add(struct flat *o, const struct hfs_packed_ref *r)
{
	if (o->n == o->cap) {
		u32 ncap = o->cap ? o->cap * 2 : 1024;
		void *nv = kvmalloc_array(ncap, sizeof(*o->refs), GFP_NOFS);

		if (!nv)
			return -ENOMEM;
		if (o->refs)
			memcpy(nv, o->refs, (size_t)o->n * sizeof(*o->refs));
		kvfree(o->refs);
		o->refs = nv;
		o->cap = ncap;
	}
	o->refs[o->n++] = *r;
	return 0;
}

static int flat_ref(struct super_block *sb, const struct hfs_packed_ref *r, u32 maxdepth, struct flat *o)
{
	struct hfs_seq_item *h;
	u8 *buf;
	u32 n, i;
	int ret;

	if (!ref_seq(r))
		return flat_add(o, r);
	if (!maxdepth)
		return -EUCLEAN;
	buf = kmalloc(SEQ_BUF, GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	h = (void *)buf;
	ret = seq_get(sb, le64_to_cpu(r->id), buf, &n);
	if (!ret && (h->depth > maxdepth || le64_to_cpu(h->len) != ref_len(r)))
		ret = -EUCLEAN;
	for (i = 0; i < n && !ret; i++)
		ret = flat_ref(sb, &seq_refs(buf)[i], h->depth - 1, o);
	kfree(buf);
	return ret;
}

/* Nuovo seq_id: l'ultimo piu' uno. */
static int seq_new_id(struct super_block *sb, u64 *id)
{
	struct hfs_cursor c;
	struct hfs_key key, want = hfs_mkkey(HFS_CHUNK_OBJ, HFS_SEQ_ITEM, ~0ULL);
	const void *data;
	u32 len;
	int ret;

	*id = 1;
	hfs_cursor_init(&c, sb);
	ret = hfs_cursor_seek_le(&c, &want);
	if (!ret)
		ret = hfs_cursor_item(&c, &key, &data, &len);
	if (!ret && le64_to_cpu(key.objectid) == HFS_CHUNK_OBJ && key.type == HFS_SEQ_ITEM)
		*id = le64_to_cpu(key.offset) + 1;
	if (ret == -ENOENT)
		ret = 0;
	hfs_cursor_release(&c);
	return ret;
}

/* ------------------------------------------------------------------ elementi PACKED di un file */
struct pfile {
	struct hfs_packed_ref *refs;
	u64 *offs;			/* offset di ogni elemento */
	u32 *nrefs;			/* riferimenti di ogni elemento */
	u32 nr, ni, cap_r, cap_i, cap_n;
	u32 nseq;			/* riferimenti di primo livello che sono sequenze */
	u64 total;
	struct hfs_packed_ref *flat;	/* chunk in ordine, sequenze espanse (vedi pfile_flatten); == refs se nseq == 0 */
	u32 nflat;
};

static void pfile_free(struct pfile *f)
{
	if (f->flat != f->refs)
		kvfree(f->flat);
	f->flat = NULL;
	kvfree(f->refs);
	kvfree(f->offs);
	kvfree(f->nrefs);
	f->refs = NULL;
	f->offs = NULL;
	f->nrefs = NULL;
}

/* Ingrandisce un vettore finche' ci stanno 'need' elementi: nessun limite fisso alla dimensione del file. */
static int grow_vec(void **vec, u32 *cap, u32 need, size_t esz)
{
	u32 ncap;
	void *n;

	if (need <= *cap)
		return 0;
	ncap = max_t(u32, *cap ? *cap * 2 : 1024, need);
	n = kvmalloc_array(ncap, esz, GFP_NOFS);
	if (!n)
		return -ENOMEM;
	if (*vec)
		memcpy(n, *vec, (size_t)*cap * esz);
	kvfree(*vec);
	*vec = n;
	*cap = ncap;
	return 0;
}

/* Raccoglie gli elementi PACKED (tipo di chiave 'ktype': FILE_EXTENT o STAGE) dell'inode. -ENOENT se non ne ha. tree_lock tenuto. */
static int pfile_collect(struct super_block *sb, u64 ino, u8 ktype, struct pfile *f)
{
	struct hfs_cursor c;
	struct hfs_key key, want = hfs_mkkey(ino, ktype, 0);
	u64 end = 0;
	int ret;

	memset(f, 0, sizeof(*f));
	hfs_cursor_init(&c, sb);
	ret = hfs_cursor_seek_ge(&c, &want);
	while (!ret) {
		const struct hfs_packed_extent *pe;
		const void *data;
		u32 len, n, i;

		ret = hfs_cursor_item(&c, &key, &data, &len);
		if (ret)
			break;
		if (le64_to_cpu(key.objectid) != ino || key.type != ktype)
			break;
		pe = data;
		if (len < sizeof(*pe) || pe->kind != HFS_EXT_PACKED) {
			ret = f->ni ? -EUCLEAN : -ENOENT;	/* un file non PACKED non ha elementi PACKED */
			if (!f->ni)
				goto out;
			break;
		}
		n = le32_to_cpu(pe->nrefs);
		if (!n || n > HFS_PACKED_MAX_REFS || len != sizeof(*pe) + n * sizeof(struct hfs_packed_ref) ||
		    le64_to_cpu(key.offset) != end) {
			ret = -EUCLEAN;
			break;
		}
		ret = grow_vec((void **)&f->refs, &f->cap_r, f->nr + n, sizeof(*f->refs));
		if (!ret)
			ret = grow_vec((void **)&f->offs, &f->cap_i, f->ni + 1, sizeof(u64));
		if (!ret)
			ret = grow_vec((void **)&f->nrefs, &f->cap_n, f->ni + 1, sizeof(u32));
		if (ret)
			break;
		for (i = 0; i < n; i++) {
			const struct hfs_packed_ref *r = (const void *)((const u8 *)data + sizeof(*pe) + i * sizeof(*r));
			u32 l = ref_len(r);

			if (ref_seq(r)) {
				if (l < 2) {
					ret = -EUCLEAN;
					goto out;
				}
				f->nseq++;
			} else if (!l || l > HFS_MAX_CHUNK) {
				ret = -EUCLEAN;
				goto out;
			}
			f->refs[f->nr + i].id = r->id;
			f->refs[f->nr + i].len = r->len;
			end += l;
		}
		f->offs[f->ni] = le64_to_cpu(key.offset);
		f->nrefs[f->ni] = n;
		f->ni++;
		f->nr += n;
		ret = hfs_cursor_next(&c);
	}
	if (ret == -ENOENT)
		ret = f->ni ? 0 : -ENOENT;
	f->total = end;
out:
	hfs_cursor_release(&c);
	if (ret)
		pfile_free(f);
	return ret;
}

/* Prepara f->flat/nflat: i chunk del file in ordine, con le sequenze espanse. */
static int pfile_flatten(struct super_block *sb, struct pfile *f)
{
	struct flat o = {};
	u32 i;
	int ret = 0;

	if (!f->nseq) {
		f->flat = f->refs;
		f->nflat = f->nr;
		return 0;
	}
	for (i = 0; i < f->nr && !ret; i++)
		ret = flat_ref(sb, &f->refs[i], HFS_SEQ_MAX_DEPTH, &o);
	if (ret) {
		kvfree(o.refs);
		return ret;
	}
	f->flat = o.refs;
	f->nflat = o.n;
	return 0;
}

/* Il primo elemento di estensione dell'inode e' PACKED? (tutti gli elementi di un file hanno lo stesso tipo) */
static bool first_is_packed(struct super_block *sb, u64 ino)
{
	struct hfs_cursor c;
	struct hfs_key key, want = hfs_mkkey(ino, HFS_FILE_EXTENT_ITEM, 0);
	const u8 *data;
	u32 len;
	bool r = false;

	hfs_cursor_init(&c, sb);
	if (!hfs_cursor_seek_ge(&c, &want) && !hfs_cursor_item(&c, &key, (const void **)&data, &len) &&
	    le64_to_cpu(key.objectid) == ino && key.type == HFS_FILE_EXTENT_ITEM && len >= 1)
		r = data[0] == HFS_EXT_PACKED;
	hfs_cursor_release(&c);
	return r;
}

/*
 * Elimina gli elementi di un file e rilascia i loro riferimenti. A passi (sbi->drop_steps: eliminazione di un inode)
 * si va dall'ultimo elemento al primo, e per ognuno prima la voce poi i suoi riferimenti: fra un elemento e l'altro
 * l'albero e' coerente, cosi' se lo spazio sta per finire si fa un commit (i blocchi liberati in attesa tornano
 * utilizzabili) o ci si ferma con -ENOSPC senza abortire; gli elementi rimasti sono un prefisso valido del file.
 * Negli altri casi l'ordine resta quello di sempre (tutto in una transazione).
 */
static int drop_items(struct super_block *sb, u64 ino, u8 ktype, struct pfile *f)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u32 i, r = f->nr;
	int ret = 0;

	if (!sbi->drop_steps) {
		for (i = 0; i < f->ni && !ret; i++) {
			struct hfs_key k = hfs_mkkey(ino, ktype, f->offs[i]);

			ret = hfs_item_delete(sb, &k);
		}
		for (i = 0; i < f->nr && !ret; i++)
			ret = ref_release(sb, &f->refs[i], HFS_SEQ_MAX_DEPTH);
		return ret;
	}
	for (i = f->ni; i-- > 0 && !ret;) {
		struct hfs_key k = hfs_mkkey(ino, ktype, f->offs[i]);
		u32 n = f->nrefs[i];

		/* ogni riferimento puo' toccare chunk, dizionario e segmento: tre percorsi dell'albero */
		ret = hfs_make_room(sb, (4 * (u64)READ_ONCE(sbi->tree_height) + 4) * min_t(u32, n, 32) + 16);
		if (ret)
			break;			/* -ENOSPC pulito: nulla di questo elemento e' stato toccato */
		ret = hfs_item_delete(sb, &k);
		r -= n;
		for (u32 j = 0; j < n && !ret; j++)
			ret = ref_release(sb, &f->refs[r + j], HFS_SEQ_MAX_DEPTH);
		if (ret == -ENOSPC)
			ret = -EIO;		/* a meta' di un elemento: non e' piu' un punto coerente */
	}
	return ret;
}

/* Elimina gli elementi PACKED dell'inode e libera i riferimenti. *had = vero se ce n'erano. tree_lock in scrittura. */
int hfs_packed_drop(struct super_block *sb, u64 ino, bool *had)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct pfile f;
	int ret;

	*had = false;
	if (!first_is_packed(sb, ino)) {		/* la base di un file scritto in parte: le estensioni restano al chiamante */
		ret = pfile_collect(sb, ino, HFS_BASE_ITEM, &f);
		if (ret)
			return ret == -ENOENT ? 0 : ret;
		ret = drop_items(sb, ino, HFS_BASE_ITEM, &f);
		pfile_free(&f);
		return ret;
	}
	ret = pfile_collect(sb, ino, HFS_FILE_EXTENT_ITEM, &f);
	if (ret == -ENOENT)
		return 0;
	if (ret)
		return ret;
	*had = true;
	ret = drop_items(sb, ino, HFS_FILE_EXTENT_ITEM, &f);
	if (!ret && sbi->st_packed_files)
		sbi->st_packed_files--;
	pfile_free(&f);
	return ret;
}

/* Aggiunge un riferimento a un chunk o a una sequenza (i figli di una sequenza restano contati una volta sola). */
static int ref_acquire(struct super_block *sb, const struct hfs_packed_ref *r)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u64 id = le64_to_cpu(r->id);
	int ret;

	if (!ref_seq(r)) {
		struct hfs_chunk_item ci;

		ret = chunk_get(sb, id, &ci);
		if (ret)
			return ret == -ENOENT ? -EUCLEAN : ret;
		le32_add_cpu(&ci.refs, 1);
		ret = chunk_put(sb, id, &ci);
		if (!ret)
			sbi->st_chunk_refs++;
	} else {
		struct hfs_key k = hfs_mkkey(HFS_CHUNK_OBJ, HFS_SEQ_ITEM, id);
		u8 *buf = kmalloc(SEQ_BUF, GFP_NOFS);
		u32 n;

		if (!buf)
			return -ENOMEM;
		ret = seq_get(sb, id, buf, &n);
		if (!ret) {
			le32_add_cpu(&((struct hfs_seq_item *)buf)->refs, 1);
			ret = hfs_item_replace(sb, &k, buf, sizeof(struct hfs_seq_item) + n * sizeof(struct hfs_packed_ref));
		}
		if (!ret)
			sbi->st_seq_refs++;
		kfree(buf);
	}
	return ret;
}

/*
 * Reflink di un file PACKED intero in un file vuoto: gli stessi elementi, con un riferimento in piu' a ogni chunk o
 * sequenza. I due inode si bloccano nel chiamante (inode_lock e invalidate_lock). Una sola transazione.
 */
int hfs_packed_clone(struct inode *src, struct inode *dst)
{
	struct super_block *sb = src->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_inode_info *si = HFS_I(src);
	struct pfile f = {};
	u8 *item;
	u32 i, j, r = 0;
	int ret;

	item = kmalloc(sizeof(struct hfs_packed_extent) + HFS_PACKED_MAX_REFS * sizeof(struct hfs_packed_ref), GFP_NOFS);
	if (!item)
		return -ENOMEM;
	mutex_lock(&si->pack_lock);
	ret = hfs_begin(sb);
	if (ret)
		goto out;
	ret = pfile_collect(sb, src->i_ino, HFS_FILE_EXTENT_ITEM, &f);
	if (!ret && f.total != i_size_read(src))
		ret = -EUCLEAN;
	if (!ret)
		ret = hfs_make_room(sb, (3 * (u64)READ_ONCE(sbi->tree_height) + 3) * min_t(u64, f.nr + f.ni, 256) + 32);
	if (ret)
		goto out_end;
	for (i = 0; i < f.ni && !ret; i++) {
		struct hfs_key ks = hfs_mkkey(src->i_ino, HFS_FILE_EXTENT_ITEM, f.offs[i]);
		struct hfs_key kd = hfs_mkkey(dst->i_ino, HFS_FILE_EXTENT_ITEM, f.offs[i]);
		u32 len;

		ret = hfs_item_get(sb, &ks, item, sizeof(struct hfs_packed_extent) +
				   HFS_PACKED_MAX_REFS * sizeof(struct hfs_packed_ref), &len);
		if (!ret)
			ret = hfs_item_insert(sb, &kd, item, len);
		for (j = 0; j < f.nrefs[i] && !ret; j++)
			ret = ref_acquire(sb, &f.refs[r + j]);
		r += f.nrefs[i];
	}
	if (!ret) {
		HFS_I(dst)->leaf_type = HFS_LEAF_PACKED;
		dst->i_blocks = src->i_blocks;
		i_size_write(dst, i_size_read(src));
		sbi->st_packed_files++;
		ret = hfs_update_inode(dst);
	}
	if (ret)
		hfs_abort(sb, "clonazione PACKED", ret);
out_end:
	hfs_end(sb);
out:
	mutex_unlock(&si->pack_lock);
	pfile_free(&f);
	kfree(item);
	return ret;
}

/* ------------------------------------------------------------------ archiviazione a campate: elementi STAGE */
/* Elimina gli elementi STAGE dell'inode e libera i riferimenti ai chunk. tree_lock in scrittura. */
int hfs_stage_drop(struct super_block *sb, u64 ino)
{
	struct pfile f;
	int ret;

	ret = pfile_collect(sb, ino, HFS_STAGE_ITEM, &f);
	if (ret == -ENOENT)
		return 0;
	if (ret)
		return ret;
	ret = drop_items(sb, ino, HFS_STAGE_ITEM, &f);
	pfile_free(&f);
	return ret;
}

/* Fine (in byte) di quanto e' gia' archiviato a campate; -ENOENT se non c'e' nulla. tree_lock tenuto. */
static int stage_end(struct super_block *sb, u64 ino, u64 *end)
{
	struct hfs_cursor c;
	struct hfs_key key, want = hfs_mkkey(ino, HFS_STAGE_ITEM, U64_MAX);
	const struct hfs_packed_extent *pe;
	const void *data;
	u32 len;
	int ret;

	hfs_cursor_init(&c, sb);
	ret = hfs_cursor_seek_le(&c, &want);
	if (!ret)
		ret = hfs_cursor_item(&c, &key, &data, &len);
	if (!ret && (le64_to_cpu(key.objectid) != ino || key.type != HFS_STAGE_ITEM))
		ret = -ENOENT;
	if (!ret) {
		pe = data;
		if (len < sizeof(*pe))
			ret = -EUCLEAN;
		else
			*end = le64_to_cpu(key.offset) + le64_to_cpu(pe->len);
	}
	hfs_cursor_release(&c);
	return ret;
}

/*
 * Scarta l'archiviazione a campate in corso (se c'e'). Va chiamata prima di ogni modifica del contenuto del file:
 * scrittura, troncamento, scrittura via mmap. La parte gia' archiviata non e' piu' valida e si getta via.
 */
int hfs_pack_discard_stage(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct hfs_inode_info *hi = HFS_I(inode);
	int ret = 0;

	if (!(READ_ONCE(hi->hflags) & HFS_INO_PACKSTAGE))
		return 0;
	mutex_lock(&hi->pack_lock);
	if (!(hi->hflags & HFS_INO_PACKSTAGE))
		goto out;
	ret = hfs_begin_free(sb);
	if (ret)
		goto out;
	ret = hfs_stage_drop(sb, inode->i_ino);
	if (!ret) {
		hi->hflags &= ~HFS_INO_PACKSTAGE;
		ret = hfs_update_inode(inode);
	}
	if (ret)
		hfs_abort(sb, "scarto dell'archiviazione a campate", ret);
	hfs_end(sb);
out:
	mutex_unlock(&hi->pack_lock);
	return ret;
}

/* ------------------------------------------------------------------ cache dei chunk decompressi */
/*
 * Cache LRU dei chunk gia' decompressi, per id (immutabile: l'id e' l'hash del contenuto). Serve alle letture
 * casuali (ogni pagina richiesta altrimenti decomprime di nuovo tutto il chunk) e ai chunk condivisi fra file.
 * Usata solo dal percorso di lettura: archiviazione, ricompressione e spostamento verificano sempre dal disco.
 * Duplica in parte la page cache: tetto in KiB, 0 = disattivata.
 */
static unsigned int chunk_cache_kb = 4096;
module_param(chunk_cache_kb, uint, 0644);
MODULE_PARM_DESC(chunk_cache_kb, "tetto (KiB) della cache dei chunk decompressi; 0 = disattivata");

#define CC_OVERHEAD 64u

struct hfs_cchunk {
	struct list_head lru;			/* in testa il meno recente */
	u64 id;
	u32 len;
	atomic_t users;
	void *data;
};

/*
 * Parti in cui e' divisa la cache: almeno 256 KiB ciascuna (un chunk e' al massimo 32 KiB), al massimo HFS_CC_SHARDS.
 * Il numero si fissa al montaggio; il tetto si puo' cambiare a caldo e vale diviso per le parti.
 */
void hfs_cc_init(struct hfs_sb_info *sbi)
{
	unsigned int kb = READ_ONCE(chunk_cache_kb), i;

	if (!kb)
		kb = 4096;
	sbi->cc_bits = ilog2(clamp(kb / 256, 1U, (unsigned int)HFS_CC_SHARDS));
	for (i = 0; i < HFS_CC_SHARDS; i++) {
		mutex_init(&sbi->cc[i].lock);
		xa_init(&sbi->cc[i].chunks);
		INIT_LIST_HEAD(&sbi->cc[i].lru);
	}
}

static struct hfs_ccshard *cc_shard(struct hfs_sb_info *sbi, u64 id)
{
	return &sbi->cc[sbi->cc_bits ? hash_64(id, sbi->cc_bits) : 0];
}

static bool cc_lookup(struct hfs_sb_info *sbi, u64 id, u32 len, void *dst)
{
	struct hfs_ccshard *s = cc_shard(sbi, id);
	struct hfs_cchunk *c;

	if (!READ_ONCE(chunk_cache_kb))
		return false;
	mutex_lock(&s->lock);
	c = xa_load(&s->chunks, id);
	if (!c || c->len != len) {
		s->miss++;
		mutex_unlock(&s->lock);
		return false;
	}
	atomic_inc(&c->users);			/* da qui in poi non si espelle */
	list_move_tail(&c->lru, &s->lru);
	s->hits++;
	mutex_unlock(&s->lock);
	memcpy(dst, c->data, len);
	atomic_dec(&c->users);
	return true;
}

static void cc_free_one(struct hfs_ccshard *s, struct hfs_cchunk *c)
{
	xa_erase(&s->chunks, c->id);
	list_del(&c->lru);
	s->bytes -= c->len + CC_OVERHEAD;
	kvfree(c->data);
	kfree(c);
}

/*
 * Finche' c'e' posto si ammette tutto. A cache piena entra solo cio' che e' stato chiesto due volte: in una lettura a
 * freddo di file diversi quasi nessun chunk torna, e copiarlo, inserirlo ed espellerne un altro costa soltanto. La traccia e' una tabella senza lock: una collisione o una corsa
 * ritardano o anticipano un'ammissione, niente altro. Senza memoria per la tabella si ammette tutto.
 */
#define CC_SEEN_BITS 14

static bool cc_admit(struct hfs_sb_info *sbi, u64 id)
{
	u32 *seen = READ_ONCE(sbi->cc_seen), slot, tag = (u32)id;

	if (!seen) {
		seen = kvcalloc(1U << CC_SEEN_BITS, sizeof(*seen), GFP_NOFS);
		if (!seen)
			return true;
		if (cmpxchg(&sbi->cc_seen, NULL, seen)) {
			kvfree(seen);
			seen = READ_ONCE(sbi->cc_seen);
		}
	}
	slot = hash_64(id, CC_SEEN_BITS);
	if (READ_ONCE(seen[slot]) == tag)
		return true;
	WRITE_ONCE(seen[slot], tag);
	return false;
}

static void cc_insert(struct hfs_sb_info *sbi, u64 id, const void *raw, u32 len)
{
	u64 lim = ((u64)READ_ONCE(chunk_cache_kb) << 10) >> sbi->cc_bits;
	struct hfs_ccshard *s = cc_shard(sbi, id);
	struct hfs_cchunk *c, *it, *n;
	void *copy;

	if (!lim || len + CC_OVERHEAD > lim)
		return;
	/* bytes letto senza lock: un valore appena vecchio sposta solo di un chunk il momento in cui il filtro comincia */
	if (READ_ONCE(s->bytes) + len + CC_OVERHEAD > lim && !cc_admit(sbi, id))
		return;
	copy = kvmalloc(len, GFP_NOFS);
	c = kzalloc(sizeof(*c), GFP_NOFS);
	if (!copy || !c) {
		kvfree(copy);
		kfree(c);
		return;
	}
	memcpy(copy, raw, len);
	c->id = id;
	c->len = len;
	c->data = copy;
	mutex_lock(&s->lock);
	if (xa_load(&s->chunks, id))
		goto drop;			/* un altro lettore l'ha messo nel frattempo */
	list_for_each_entry_safe(it, n, &s->lru, lru) {
		if (s->bytes + len + CC_OVERHEAD <= lim)
			break;
		if (!atomic_read(&it->users)) {
			cc_free_one(s, it);
			s->evict++;
		}
	}
	if (s->bytes + len + CC_OVERHEAD > lim || xa_err(xa_store(&s->chunks, id, c, GFP_NOFS)))
		goto drop;			/* tutto in uso o memoria insufficiente: si rinuncia a metterlo */
	list_add_tail(&c->lru, &s->lru);
	s->bytes += len + CC_OVERHEAD;
	mutex_unlock(&s->lock);
	return;
drop:
	mutex_unlock(&s->lock);
	kvfree(copy);
	kfree(c);
}

static void cc_free_all(struct hfs_sb_info *sbi)
{
	struct hfs_cchunk *it, *n;
	unsigned int i;

	for (i = 0; i < HFS_CC_SHARDS; i++) {
		struct hfs_ccshard *s = &sbi->cc[i];

		mutex_lock(&s->lock);
		list_for_each_entry_safe(it, n, &s->lru, lru)
			cc_free_one(s, it);
		mutex_unlock(&s->lock);
		xa_destroy(&s->chunks);
	}
	kvfree(sbi->cc_seen);
	sbi->cc_seen = NULL;
}

/* ------------------------------------------------------------------ lettura */
struct pcache {
	u8 *raw, *tmp;		/* raw: un chunk, o il contenuto codificato di un nodo con codec */
	u8 *dec;		/* contenuto decodificato di un nodo (allocato al primo uso) */
	u64 id, start;
	u32 len;
	bool valid;
	u32 join_enc, join_n, join_len;		/* node_join da fare */
	u64 join_id;
	struct hfs_model *model;
};

static int pcache_init(struct pcache *pc)
{
	memset(pc, 0, sizeof(*pc));
	pc->raw = kvmalloc(HFS_ENC_MAX, GFP_NOFS);
	pc->tmp = kvmalloc(HFS_MAX_CHUNK, GFP_NOFS);
	if (!pc->raw || !pc->tmp) {
		kvfree(pc->raw);
		kvfree(pc->tmp);
		return -ENOMEM;
	}
	return 0;
}

static void pcache_free(struct pcache *pc)
{
	kvfree(pc->raw);
	kvfree(pc->tmp);
	kvfree(pc->dec);
}

/* Secondo tempo dei codec con join: nessun accesso all'albero, si chiama anche senza tree_lock. */
static int node_join(struct super_block *sb, struct pcache *pc)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	const struct hfs_codec_ops *co = sbi->codecs[pc->join_enc];
	int ret = co->join(pc->model ? pc->model->data : NULL, pc->dec, pc->join_n, pc->raw, pc->join_len);

	model_put(sbi, pc->model);
	pc->model = NULL;
	if (!ret)
		ncache_insert(sbi, pc->join_id, pc->raw, pc->join_len);
	pc->join_enc = 0;
	return ret == -ENOMEM ? ret : ret ? -EIO : 0;
}

/*
 * Ricostruisce in pc->raw i byte del nodo con codec 'id' (len = lunghezza attesa). tree_lock tenuto. Per un codec con
 * join raccoglie soltanto contenuto e modello: se pc->join_enc resta non nullo si deve chiamare node_join.
 */
static int node_decode(struct super_block *sb, u64 id, u32 len, struct pcache *pc)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	const struct hfs_seq_item *h;
	struct hfs_chunk_item ci;
	u32 n, i, off = 0;
	u8 *buf;
	int ret;

	pc->join_enc = 0;
	if (ncache_lookup(sbi, id, len, pc->raw))
		return 0;
	if (!pc->dec) {
		pc->dec = kvmalloc(HFS_ENC_MAX_DECODED, GFP_NOFS);
		if (!pc->dec)
			return -ENOMEM;
	}
	buf = kmalloc(SEQ_BUF, GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	h = (const void *)buf;
	ret = seq_get(sb, id, buf, &n);
	if (!ret && (!h->enc || le64_to_cpu(h->len) != len))
		ret = -EUCLEAN;
	for (i = 0; i < n && !ret; i++) {	/* seq_get ha limitato la somma a HFS_ENC_MAX_DECODED */
		const struct hfs_packed_ref *r = &seq_refs(buf)[i];
		u32 l = ref_len(r);
		u64 cid = le64_to_cpu(r->id);

		if (!cc_lookup(sbi, cid, l, pc->dec + off)) {
			ret = chunk_get(sb, cid, &ci);
			if (ret == -ENOENT || (!ret && le32_to_cpu(ci.raw_len) != l))
				ret = -EUCLEAN;
			if (!ret)
				ret = chunk_decode(sb, &ci, pc->dec + off, pc->tmp);
			if (!ret)
				cc_insert(sbi, cid, pc->dec + off, l);
		}
		off += l;
	}
	if (!ret && sbi->codecs[h->enc]->join) {
		if (le16_to_cpu(h->width)) {
			pc->model = model_get(sb, le16_to_cpu(h->width));
			if (IS_ERR(pc->model)) {
				ret = PTR_ERR(pc->model);
				pc->model = NULL;
			}
		}
		if (!ret) {
			pc->join_enc = h->enc;
			pc->join_n = off;
			pc->join_len = len;
			pc->join_id = id;
		}
	} else if (!ret && sbi->codecs[h->enc]->encode(pc->dec, off, le16_to_cpu(h->width), h->eol, pc->raw) != len) {
		ret = -EUCLEAN;
	}
	kfree(buf);
	return ret;
}

/* Trova il chunk che contiene pos. tree_lock in lettura. */
static int packed_locate(struct super_block *sb, u64 ino, u8 ktype, u64 pos, u64 *id, u64 *cstart, u32 *clen, bool *node)
{
	struct hfs_cursor c;
	struct hfs_key key, want = hfs_mkkey(ino, ktype, pos);
	const struct hfs_packed_extent *pe;
	struct hfs_packed_ref cur;
	const void *data;
	u32 len, n, i;
	u64 acc;
	int ret;

	hfs_cursor_init(&c, sb);
	ret = hfs_cursor_seek_le(&c, &want);
	if (!ret)
		ret = hfs_cursor_item(&c, &key, &data, &len);
	if (ret)
		goto out;
	if (le64_to_cpu(key.objectid) != ino || key.type != ktype) {
		ret = -ENOENT;
		goto out;
	}
	pe = data;
	n = len >= sizeof(*pe) ? le32_to_cpu(pe->nrefs) : 0;
	if (len < sizeof(*pe) || pe->kind != HFS_EXT_PACKED || !n || len != sizeof(*pe) + n * sizeof(struct hfs_packed_ref)) {
		ret = -EUCLEAN;
		goto out;
	}
	acc = le64_to_cpu(key.offset);
	for (i = 0; i < n; i++) {
		const struct hfs_packed_ref *r = (const void *)((const u8 *)data + sizeof(*pe) + i * sizeof(*r));
		u32 l = ref_len(r);

		if (pos < acc + l) {
			cur = *r;
			ret = 0;
			goto found;
		}
		acc += l;
	}
	ret = -ENOENT;
	goto out;
found:
	hfs_cursor_release(&c);
	/* discesa nelle sequenze (al massimo HFS_SEQ_MAX_DEPTH livelli) */
	*node = false;
	if (ref_seq(&cur)) {
		u8 *buf = kmalloc(SEQ_BUF, GFP_NOFS);
		u32 maxd = HFS_SEQ_MAX_DEPTH;

		if (!buf)
			return -ENOMEM;
		while (ref_seq(&cur) && !ret) {
			const struct hfs_seq_item *h = (const void *)buf;
			u32 sn, j;
			bool hit = false;

			ret = seq_get(sb, le64_to_cpu(cur.id), buf, &sn);
			if (ret)
				break;
			if (h->depth > maxd || le64_to_cpu(h->len) != ref_len(&cur)) {
				ret = -EUCLEAN;
				break;
			}
			if (h->enc) {		/* il nodo con codec si decodifica tutto insieme */
				*node = true;
				break;
			}
			maxd = h->depth - 1;
			for (j = 0; j < sn; j++) {
				const struct hfs_packed_ref *r = &seq_refs(buf)[j];
				u32 l = ref_len(r);

				if (pos < acc + l) {
					cur = *r;
					hit = true;
					break;
				}
				acc += l;
			}
			if (!hit)
				ret = -EUCLEAN;
		}
		kfree(buf);
		if (ret)
			return ret;
	}
	*id = le64_to_cpu(cur.id);
	*cstart = acc;
	*clen = ref_len(&cur);
	return 0;
out:
	hfs_cursor_release(&c);
	return ret;
}

/* Rende disponibile in pc il chunk che contiene pos. */
static int pcache_load(struct inode *inode, struct pcache *pc, u64 pos)
{
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_chunk_item ci;
	u64 id, cstart;
	u32 clen;
	bool node = false;
	u8 ktype = HFS_FILE_EXTENT_ITEM;
	int ret;

	if (pc->valid && pos >= pc->start && pos < pc->start + pc->len)
		return 0;
	down_read(&sbi->tree_lock);
	if (HFS_I(inode)->leaf_type != HFS_LEAF_PACKED) {
		if (!(HFS_I(inode)->hflags & HFS_INO_OVERLAY)) {	/* ripristinato dopo il controllo di chi legge */
			up_read(&sbi->tree_lock);
			return -EAGAIN;
		}
		ktype = HFS_BASE_ITEM;
	}
	ret = packed_locate(sb, inode->i_ino, ktype, pos, &id, &cstart, &clen, &node);
	if (ret == -ENOENT && ktype == HFS_BASE_ITEM) {		/* oltre la fine della base: chi chiama mette zeri */
		up_read(&sbi->tree_lock);
		return -ENOENT;
	}
	if (!ret && node) {
		ret = node_decode(sb, id, clen, pc);
		goto loaded;
	}
	if (!ret && clen <= HFS_MAX_CHUNK && cc_lookup(sbi, id, clen, pc->raw))
		goto loaded;
	if (!ret)
		ret = chunk_get(sb, id, &ci);
	if (ret == -ENOENT)
		ret = -EUCLEAN;
	if (!ret && le32_to_cpu(ci.raw_len) != clen)
		ret = -EUCLEAN;
	if (!ret)
		ret = chunk_decode(sb, &ci, pc->raw, pc->tmp);
	if (!ret)
		cc_insert(sbi, id, pc->raw, clen);
loaded:
	up_read(&sbi->tree_lock);
	if (!ret && node && pc->join_enc) {
		pc->valid = false;
		ret = node_join(sb, pc);
	}
	if (ret)
		return ret;
	pc->valid = true;
	pc->id = id;
	pc->start = cstart;
	pc->len = clen;
	return 0;
}

static int packed_fill(struct inode *inode, struct pcache *pc, struct folio *folio)
{
	loff_t pos = folio_pos(folio), size = i_size_read(inode), end = min_t(loff_t, pos + HFS_BLOCK_SIZE, size), cur = pos;
	int ret;

	while (cur < end) {
		u32 n;

		ret = pcache_load(inode, pc, cur);
		if (ret == -ENOENT && (READ_ONCE(HFS_I(inode)->hflags) & HFS_INO_OVERLAY)) {
			folio_zero_segment(folio, cur - pos, HFS_BLOCK_SIZE);	/* oltre la base */
			break;
		}
		if (ret)
			return ret;
		n = min_t(u64, end - cur, pc->start + pc->len - cur);
		memcpy_to_folio(folio, cur - pos, pc->raw + (cur - pc->start), n);
		cur += n;
	}
	if (end - pos < HFS_BLOCK_SIZE)
		folio_zero_segment(folio, max_t(loff_t, end - pos, 0), HFS_BLOCK_SIZE);
	folio_mark_uptodate(folio);
	hfs_stat_add(inode, ST_DISK_READS, 1);
	hfs_tele(inode, HFS_EV_READAHEAD, pos, HFS_BLOCK_SIZE);
	return 0;
}

int hfs_packed_read_folio(struct inode *inode, struct folio *folio)
{
	struct pcache pc;
	int ret = pcache_init(&pc);

	if (!ret)
		ret = packed_fill(inode, &pc, folio);
	pcache_free(&pc);
	if (ret != -EAGAIN)		/* EAGAIN: la pagina resta bloccata, la legge il chiamante come PLAIN */
		folio_unlock(folio);
	return ret;
}

/* ---- lettura anticipata di un'intera finestra (R-F46) ---- */
static bool packed_prefetch = true;
module_param(packed_prefetch, bool, 0644);
MODULE_PARM_DESC(packed_prefetch, "lettura PACKED: anticipa in blocco le voci d'indice e i dati dei chunk della finestra");

#define HFS_PF_MAX	1024u		/* chunk per finestra */
#define HFS_PF_MIN_BYTES	(64u << 10)	/* sotto, la coda letta oltre il chunk basta: l'anticipo costa e non rende */

static int pf_cmp(const void *a, const void *b)
{
	u64 x = *(const u64 *)a, y = *(const u64 *)b;

	return x < y ? -1 : x > y;
}

/*
 * Raccoglie gli id dei chunk che coprono [start, end). Le sequenze (riferimenti di secondo livello) si saltano: le
 * legge il percorso normale. tree_lock in lettura.
 */
static u32 pf_collect(struct super_block *sb, u64 ino, u64 start, u64 end, u64 *ids)
{
	struct hfs_cursor c;
	struct hfs_key key, want = hfs_mkkey(ino, HFS_FILE_EXTENT_ITEM, start);
	u32 nids = 0, len, n, i;
	const void *data;
	int ret;

	hfs_cursor_init(&c, sb);
	ret = hfs_cursor_seek_le(&c, &want);
	while (!ret && nids < HFS_PF_MAX) {
		const struct hfs_packed_extent *pe;
		u64 acc;

		if (hfs_cursor_item(&c, &key, &data, &len))
			break;
		if (le64_to_cpu(key.objectid) != ino || key.type != HFS_FILE_EXTENT_ITEM)
			break;
		pe = data;
		n = len >= sizeof(*pe) ? le32_to_cpu(pe->nrefs) : 0;
		if (!n || pe->kind != HFS_EXT_PACKED || len != sizeof(*pe) + (u64)n * sizeof(struct hfs_packed_ref))
			break;
		acc = le64_to_cpu(key.offset);
		for (i = 0; i < n && acc < end && nids < HFS_PF_MAX; i++) {
			const struct hfs_packed_ref *r = (const void *)((const u8 *)data + sizeof(*pe) + i * sizeof(*r));
			u32 l = ref_len(r);

			if (acc + l > start && !ref_seq(r))
				ids[nids++] = le64_to_cpu(r->id);
			acc += l;
		}
		if (acc >= end)
			break;
		ret = hfs_cursor_next(&c);
	}
	hfs_cursor_release(&c);
	return nids;
}

/*
 * Senza, ogni chunk costa due letture sincrone in fila (foglia dell'indice, poi dati). Qui si mandano tutte insieme:
 * prima le foglie dell'indice (in ordine di chiave), poi i blocchi dei dati. E' solo un anticipo nella cache dei
 * buffer: nessun dato viene usato da qui, i controlli restano nel percorso normale.
 */
static void packed_prefetch_window(struct inode *inode, u64 start, u64 end)
{
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_chunk_item ci;
	struct blk_plug plug;
	u32 n, i;
	u64 *ids;

	ids = kvmalloc_array(HFS_PF_MAX, sizeof(*ids), GFP_NOFS | __GFP_NOWARN);
	if (!ids)
		return;
	down_read(&sbi->tree_lock);
	if (HFS_I(inode)->leaf_type != HFS_LEAF_PACKED)
		goto out;
	n = pf_collect(sb, inode->i_ino, start, end, ids);
	sort(ids, n, sizeof(*ids), pf_cmp, NULL);
	blk_start_plug(&plug);
	for (i = 0; i < n; i++) {
		struct hfs_key k = hfs_mkkey(HFS_CHUNK_OBJ, HFS_CHUNK_ITEM, ids[i]);

		hfs_leaf_readahead(sb, &k);
	}
	blk_finish_plug(&plug);
	blk_start_plug(&plug);
	for (i = 0; i < n; i++) {
		u64 seg, first, nb, b;
		u32 off, comp;

		if (chunk_get(sb, ids[i], &ci))
			continue;
		seg = le64_to_cpu(ci.seg_start);
		off = le32_to_cpu(ci.seg_off);
		comp = le32_to_cpu(ci.comp_len);
		if (!comp || comp > HFS_MAX_CHUNK || off >= HFS_SEG_MAX_BLOCKS * HFS_BLOCK_SIZE)
			continue;
		first = seg + (off >> HFS_BLOCK_SHIFT);
		nb = ((off & (HFS_BLOCK_SIZE - 1)) + comp + HFS_BLOCK_SIZE - 1) >> HFS_BLOCK_SHIFT;
		if (first < HFS_FIRST_DATA_BLOCK || first + nb > sbi->total_blocks)
			continue;
		for (b = 0; b < nb; b++)
			sb_breadahead(sb, first + b);
	}
	blk_finish_plug(&plug);
out:
	up_read(&sbi->tree_lock);
	kvfree(ids);
}

void hfs_packed_readahead(struct inode *inode, struct readahead_control *rac)
{
	struct folio *folio;
	struct pcache pc;

	if (pcache_init(&pc)) {
		pcache_free(&pc);
		return;
	}
	if (READ_ONCE(packed_prefetch) && readahead_length(rac) >= HFS_PF_MIN_BYTES)
		packed_prefetch_window(inode, readahead_pos(rac), readahead_pos(rac) + readahead_length(rac));
	while ((folio = readahead_folio(rac))) {
		packed_fill(inode, &pc, folio);
		folio_unlock(folio);
	}
	pcache_free(&pc);
}

/*
 * Prima scrittura in un file PACKED: invece di ripristinarlo tutto, i suoi elementi diventano la base (HFS_BASE_ITEM) di un
 * file PLAIN senza estensioni; i blocchi scritti la coprono uno a uno, gli altri si leggono ancora dai chunk. Costa quanto
 * gli elementi dell'indice, non quanto il file. Il chiamante tiene inode_lock o invalidate_lock.
 */
int hfs_packed_to_overlay(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_inode_info *hi = HFS_I(inode);
	size_t max = sizeof(struct hfs_packed_extent) + HFS_PACKED_MAX_REFS * sizeof(struct hfs_packed_ref);
	struct pfile f = {};
	u8 *item = NULL;
	u32 i, len;
	int ret = 0;

	mutex_lock(&hi->pack_lock);
	if (hi->leaf_type != HFS_LEAF_PACKED)
		goto out;
	item = kmalloc(max, GFP_NOFS);
	if (!item) {
		ret = -ENOMEM;
		goto out;
	}
	ret = hfs_begin(sb);
	if (ret)
		goto out;
	ret = pfile_collect(sb, inode->i_ino, HFS_FILE_EXTENT_ITEM, &f);
	if (!ret && f.total != i_size_read(inode))
		ret = -EUCLEAN;
	if (!ret)
		ret = hfs_make_room(sb, (2 * (u64)READ_ONCE(sbi->tree_height) + 4) * min_t(u64, f.ni, 256) + 32);
	if (ret)
		goto out_end;
	for (i = 0; i < f.ni && !ret; i++) {
		struct hfs_key ko = hfs_mkkey(inode->i_ino, HFS_FILE_EXTENT_ITEM, f.offs[i]);
		struct hfs_key kn = hfs_mkkey(inode->i_ino, HFS_BASE_ITEM, f.offs[i]);

		ret = hfs_item_get(sb, &ko, item, max, &len);
		if (!ret)
			ret = hfs_item_delete(sb, &ko);
		if (!ret)
			ret = hfs_item_insert(sb, &kn, item, len);
	}
	if (!ret) {
		sbi->disk.feat_incompat |= cpu_to_le32(HFS_INCOMPAT_OVERLAY);
		hi->hflags |= HFS_INO_OVERLAY;
		hi->leaf_type = HFS_LEAF_PLAIN;
		if (sbi->st_packed_files)
			sbi->st_packed_files--;
		ret = hfs_update_inode(inode);
	}
	if (ret)
		hfs_abort(sb, "scrittura in un file PACKED", ret);
out_end:
	hfs_end(sb);
out:
	mutex_unlock(&hi->pack_lock);
	pfile_free(&f);
	kfree(item);
	return ret;
}

/* ------------------------------------------------------------------ ripristino */
#define HFS_UNPACK_STEP 64	/* blocchi per transazione: fra un passo e l'altro il volume e' libero */

struct unpack_step {
	struct page *pg[HFS_UNPACK_STEP];
	u64 phys[HFS_UNPACK_STEP];	/* 0: nulla da scrivere */
};

static void unpack_step_free(struct unpack_step *st)
{
	u32 i;

	if (!st)
		return;
	for (i = 0; i < HFS_UNPACK_STEP; i++)
		if (st->pg[i])
			__free_page(st->pg[i]);
	kfree(st);
}

/* I byte della base per il blocco lblk. Nessun lock: pcache_load prende tree_lock solo per leggere e decodifica fuori. */
static int unpack_fill(struct inode *inode, struct pcache *pc, u64 lblk, u64 size, struct page *pg)
{
	u8 *dst = page_address(pg);
	u64 pos = lblk << HFS_BLOCK_SHIFT, end = min(pos + HFS_BLOCK_SIZE, size), cur = pos;
	int ret;

	while (cur < end) {
		u32 n;

		ret = pcache_load(inode, pc, cur);
		if (ret == -ENOENT)
			return -EUCLEAN;	/* la base finisce prima di quanto dichiarato */
		if (ret)
			return ret;
		n = min_t(u64, end - cur, pc->start + pc->len - cur);
		memcpy(dst + (cur - pos), pc->raw + (cur - pc->start), n);
		cur += n;
	}
	memset(dst + (end - pos), 0, pos + HFS_BLOCK_SIZE - end);
	return 0;
}

/* Scrive i blocchi del passo, riunendo quelli contigui in una richiesta. */
static int unpack_write(struct super_block *sb, struct unpack_step *st, u32 n)
{
	u32 i = 0, k;
	int ret = 0;

	while (i < n && !ret) {
		struct bio *bio;

		if (!st->phys[i]) {
			i++;
			continue;
		}
		for (k = 1; i + k < n && st->phys[i + k] == st->phys[i] + k; k++)
			;
		bio = bio_alloc(sb->s_bdev, k, REQ_OP_WRITE | REQ_SYNC, GFP_NOFS);
		bio->bi_iter.bi_sector = st->phys[i] << (HFS_BLOCK_SHIFT - SECTOR_SHIFT);
		while (k--)
			__bio_add_page(bio, st->pg[i++], HFS_BLOCK_SIZE, 0);
		ret = submit_bio_wait(bio);
		bio_put(bio);
	}
	return ret;
}

/*
 * Un passo, in una transazione: alloca, scrive e mappa i blocchi [lblk, lblk+n) non ancora mappati (quelli gia' scritti
 * sopra la base valgono di piu'). Allocazione e mappatura stanno nella stessa transazione: un commit in mezzo lascerebbe
 * blocchi occupati e non referenziati.
 */
static int unpack_commit_step(struct inode *inode, struct unpack_step *st, u64 lblk, u32 n)
{
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	bool mapped;
	u64 len;
	u32 i;
	int ret;

	ret = hfs_begin(sb);
	if (ret)
		return ret;
	ret = hfs_make_room(sb, n + (3 * (u64)READ_ONCE(sbi->tree_height) + 3) * 4 + 32);
	if (ret)
		goto out;
	for (i = 0; i < n; i++) {
		st->phys[i] = 0;
		ret = hfs_extent_span(sb, inode->i_ino, lblk + i, lblk + i + 1, &mapped, &len);
		if (ret)
			goto undo;
		if (mapped)
			continue;
		st->phys[i] = hfs_alloc_block(sb);
		if (!st->phys[i]) {
			ret = -ENOSPC;
			goto undo;
		}
	}
	ret = unpack_write(sb, st, n);
	if (ret)
		goto undo;
	for (i = 0; i < n && !ret; i++)
		if (st->phys[i])
			ret = hfs_map_block(sb, inode, lblk + i, st->phys[i],
					    crc32c(~0u, page_address(st->pg[i]), HFS_BLOCK_SIZE));
	if (ret)
		hfs_abort(sb, "ripristino PACKED", ret);
out:
	hfs_end(sb);
	return ret;
undo:
	while (i--)
		if (st->phys[i])
			hfs_free_block(sb, st->phys[i]);
	goto out;
}

/*
 * PACKED -> PLAIN, a passi: prima il file diventa una base con sovrapposizione (come alla prima scrittura), poi i blocchi
 * si riempiono decodificando senza tenere tree_lock, e alla fine la base si elimina. Ogni passo lascia il file coerente e
 * leggibile: un'interruzione (errore, segnale, crash) lo lascia ripristinato in parte, con lo stesso contenuto.
 */
int hfs_unpack_inode(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_inode_info *hi = HFS_I(inode);
	struct pfile f = {};
	struct pcache pc = {};
	struct unpack_step *st = NULL;
	u64 nblk, size, total, lblk, i, n, items;
	bool had, mapped;
	u32 k, j;
	int ret = 0;

	if (hi->leaf_type != HFS_LEAF_PACKED && !(hi->hflags & HFS_INO_OVERLAY))
		return 0;
	if (sb_rdonly(sb) || sbi->aborted)
		return -EROFS;
	size = i_size_read(inode);
	nblk = DIV_ROUND_UP(size, HFS_BLOCK_SIZE);
	/* i blocchi liberati di recente tornano usabili solo dopo un commit: prima di dire "pieno" lo si fa */
	if (hfs_avail_blocks(sbi) < nblk + nblk / 16 + HFS_RESERVE_BLOCKS + 32 && READ_ONCE(sbi->pending_count)) {
		ret = hfs_commit(sb);
		if (ret)
			return ret;
	}
	/* si rifiuta prima di cominciare, non a meta' */
	if (hfs_avail_blocks(sbi) < nblk + nblk / 16 + HFS_RESERVE_BLOCKS + 32)
		return -ENOSPC;
	ret = hfs_packed_to_overlay(inode);
	if (ret)
		return ret;

	mutex_lock(&hi->pack_lock);
	if (!(hi->hflags & HFS_INO_OVERLAY))	/* ripristinato da un altro mentre si aspettava */
		goto out_unlock;
	ret = pcache_init(&pc);
	if (ret)
		goto out_unlock;
	st = kzalloc(sizeof(*st), GFP_NOFS);
	for (j = 0; st && j < HFS_UNPACK_STEP; j++) {
		st->pg[j] = alloc_page(GFP_NOFS);
		if (!st->pg[j])
			break;
	}
	if (!st || j < HFS_UNPACK_STEP) {
		ret = -ENOMEM;
		goto out_unlock;
	}

	down_read(&sbi->tree_lock);
	ret = pfile_collect(sb, inode->i_ino, HFS_BASE_ITEM, &f);
	up_read(&sbi->tree_lock);
	if (ret) {
		if (ret == -ENOENT)
			ret = -EUCLEAN;
		goto out_unlock;
	}
	total = min(f.total, size);		/* la base puo' essere piu' corta del file: oltre restano buchi */
	items = min_t(u64, f.nr + f.ni, 256);	/* per lo spazio dell'ultima transazione */
	pfile_free(&f);

	for (lblk = 0; lblk < DIV_ROUND_UP(total, HFS_BLOCK_SIZE); lblk += k) {
		bool need = false;

		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			goto out_unlock;
		}
		cond_resched();
		k = min_t(u64, HFS_UNPACK_STEP, DIV_ROUND_UP(total, HFS_BLOCK_SIZE) - lblk);
		for (j = 0; j < k; j++) {
			down_read(&sbi->tree_lock);
			ret = hfs_extent_span(sb, inode->i_ino, lblk + j, lblk + j + 1, &mapped, &n);
			up_read(&sbi->tree_lock);
			if (!ret && !mapped) {
				need = true;
				ret = unpack_fill(inode, &pc, lblk + j, total, st->pg[j]);
			}
			if (ret)
				goto out_unlock;
		}
		if (need) {
			ret = unpack_commit_step(inode, st, lblk, k);
			if (ret)
				goto out_unlock;
		}
	}

	/* ultima transazione: via la base */
	ret = hfs_begin(sb);
	if (ret)
		goto out_unlock;
	ret = hfs_make_room(sb, (3 * (u64)READ_ONCE(sbi->tree_height) + 3) * items + 32);
	if (!ret) {
		u64 end = DIV_ROUND_UP_ULL(i_size_read(inode), HFS_BLOCK_SIZE);

		ret = hfs_packed_drop(sb, inode->i_ino, &had);
		for (i = 0, total = 0, n = 1; i < end && !ret; i += n) {
			ret = hfs_extent_span(sb, inode->i_ino, i, end, &mapped, &n);
			if (!ret && mapped)
				total += n;
		}
		if (!ret) {
			hi->hflags &= ~HFS_INO_OVERLAY;
			inode->i_blocks = total * (HFS_BLOCK_SIZE >> 9);
			ret = hfs_update_inode(inode);
		}
		if (ret)
			hfs_abort(sb, "ripristino PACKED", ret);
	}
	hfs_end(sb);
out_unlock:
	mutex_unlock(&hi->pack_lock);
	unpack_step_free(st);
	pcache_free(&pc);
	return ret;
}

/*
 * Ultima campata di un'archiviazione a campate: via le estensioni PLAIN e gli elementi STAGE diventano gli elementi
 * PACKED del file. I riferimenti ai chunk sono gia' contati (si contano a ogni campata): qui non cambiano. tree_lock in
 * scrittura; un fallimento va seguito da hfs_abort (l'albero e' in uno stato intermedio).
 */
static int stage_finish(struct super_block *sb, struct inode *inode)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u64 ino = inode->i_ino, freed, nbytes = 0;
	struct pfile f;
	u8 *item;
	u32 i, r, pos = 0;
	int ret;

	ret = pfile_collect(sb, ino, HFS_STAGE_ITEM, &f);
	if (ret)
		return ret == -ENOENT ? -EUCLEAN : ret;
	if (f.total != i_size_read(inode)) {
		ret = -EUCLEAN;
		goto out;
	}
	item = kmalloc(sizeof(struct hfs_packed_extent) + HFS_PACKED_MAX_REFS * sizeof(struct hfs_packed_ref), GFP_NOFS);
	if (!item) {
		ret = -ENOMEM;
		goto out;
	}
	ret = hfs_truncate_extents(sb, ino, 0, &freed);		/* via le estensioni PLAIN */
	if (ret)
		goto out_item;
	inode->i_blocks = 0;
	for (i = 0; i < f.ni && !ret; i++) {
		struct hfs_packed_extent *pe = (void *)item;
		struct hfs_key ks = hfs_mkkey(ino, HFS_STAGE_ITEM, f.offs[i]);
		struct hfs_key kf = hfs_mkkey(ino, HFS_FILE_EXTENT_ITEM, f.offs[i]);
		u64 ilen = 0;

		memset(pe, 0, sizeof(*pe));
		pe->kind = HFS_EXT_PACKED;
		pe->nrefs = cpu_to_le32(f.nrefs[i]);
		for (r = 0; r < f.nrefs[i]; r++) {
			struct flat o = {};
			struct hfs_chunk_item ci;
			u32 j;

			ilen += ref_len(&f.refs[pos + r]);
			ret = flat_ref(sb, &f.refs[pos + r], HFS_SEQ_MAX_DEPTH, &o);
			for (j = 0; j < o.n && !ret; j++) {
				ret = chunk_get(sb, le64_to_cpu(o.refs[j].id), &ci);
				if (!ret)
					nbytes += le32_to_cpu(ci.comp_len);
			}
			kvfree(o.refs);
			if (ret) {
				ret = ret == -ENOENT ? -EUCLEAN : ret;
				goto out_item;
			}
		}
		pe->len = cpu_to_le64(ilen);
		memcpy(item + sizeof(*pe), &f.refs[pos], f.nrefs[i] * sizeof(struct hfs_packed_ref));
		pos += f.nrefs[i];
		ret = hfs_item_delete(sb, &ks);
		if (!ret)
			ret = hfs_item_insert(sb, &kf, item, sizeof(*pe) + (size_t)f.nrefs[i] * sizeof(struct hfs_packed_ref));
	}
	if (ret)
		goto out_item;
	inode->i_blocks = DIV_ROUND_UP(nbytes, 512);
	HFS_I(inode)->leaf_type = HFS_LEAF_PACKED;
	HFS_I(inode)->hflags &= ~HFS_INO_PACKSTAGE;
	sbi->st_packed_files++;
	ret = hfs_update_inode(inode);
out_item:
	kfree(item);
out:
	pfile_free(&f);
	return ret;
}

/* ------------------------------------------------------------------ archiviazione */
struct pack_state {
	struct hfs_pack_chunk *pc;
	u8 *dbuf, *fbuf;
	u64 *doff;			/* offset dei byte compressi di ogni chunk nel buffer dati */
	u8 *isnew;			/* 1 se il chunk e' una prima occorrenza da creare */
	struct pack_seen *seen;		/* quello su cui si e' basata la verifica di ogni chunk */
};

/* Il chunk i chiude un gruppo codificato? */
static bool group_last(const struct hfs_pack_chunk *pc, u32 i, u32 n)
{
	return pc[i].enc && (i + 1 == n || !pc[i + 1].enc || pc[i + 1].enc_first);
}

/*
 * La verifica si fa senza tree_lock in scrittura, per non fermare il volume: qui si annota cio' che si e' letto
 * dall'albero, e prima di modificarlo si controlla che non sia cambiato.
 */
struct pack_dict_id {
	u64 start, created;
	u32 crc, size;
};
struct pack_seen {
	struct hfs_chunk_item ci;	/* il chunk gia' presente (found) */
	struct pack_dict_id dict;	/* dizionario di un chunk nuovo */
	struct pack_dict_id model;	/* modello del nodo che finisce a questo chunk */
	bool found;
};

/* Identita' del dizionario o modello 'id' (tree_lock preso). */
static int dict_ident(struct super_block *sb, u32 id, struct pack_dict_id *o)
{
	struct hfs_dict_item di;
	int ret = dict_get(sb, id, &di);

	if (ret)
		return ret;
	o->start = le64_to_cpu(di.start);
	o->created = le64_to_cpu(di.created_ns);
	o->crc = le32_to_cpu(di.crc);
	o->size = le32_to_cpu(di.size);
	return 0;
}

static int dict_same(struct super_block *sb, u32 id, const struct pack_dict_id *was)
{
	struct pack_dict_id now;
	int ret = dict_ident(sb, id, &now);

	if (ret)
		return ret == -ENOENT ? -EAGAIN : ret;
	return now.start != was->start || now.created != was->created || now.crc != was->crc || now.size != was->size ?
	       -EAGAIN : 0;
}

/*
 * Con tree_lock in scrittura: cio' su cui si e' basata la verifica e' ancora li'? -EAGAIN se no. Di un chunk contano
 * tutti i campi tranne i riferimenti: i byte di un segmento, una volta scritti, non cambiano.
 */
static int pack_still_valid(struct super_block *sb, const struct hfs_ioc_pack *p, const struct pack_state *s)
{
	u32 i;
	int ret;

	for (i = 0; i < p->nchunks; i++) {
		const struct hfs_pack_chunk *c = &s->pc[i];
		const struct pack_seen *v = &s->seen[i];
		struct hfs_chunk_item ci;

		ret = chunk_get(sb, hash_id(c->hash), &ci);
		if (ret && ret != -ENOENT)
			return ret;
		if (v->found) {
			if (ret)
				return -EAGAIN;
			ci.refs = v->ci.refs;
			if (memcmp(&ci, &v->ci, sizeof(ci)))
				return -EAGAIN;
		} else if (!ret) {
			return -EAGAIN;
		}
		if (s->isnew[i] && c->dict_id) {
			ret = dict_same(sb, c->dict_id, &v->dict);
			if (ret)
				return ret;
		}
		if (c->enc == HFS_ENC_MP3 && c->enc_width && group_last(s->pc, i, p->nchunks)) {
			ret = dict_same(sb, c->enc_width, &v->model);
			if (ret)
				return ret;
		}
	}
	return 0;
}

/* Fase A: un chunk di file si confronta subito; uno di un gruppo si accumula e si confronta ricodificato alla fine. */
static int pack_check(const struct hfs_pack_chunk *c, const u8 *raw, const u8 *file, u8 *gbuf, u32 gpos)
{
	if (c->enc) {
		memcpy(gbuf + gpos, raw, c->raw_len);
		return 0;
	}
	return memcmp(raw, file, c->raw_len) ? -EILSEQ : 0;
}

#define HFS_PACK_VERIFY_TRIES 3

static int do_pack(struct super_block *sb, void __user *arg)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_ioc_pack p;
	struct inode *inode;
	struct pack_state s = {};
	struct xarray seen;
	struct runlist rl = {};
	struct hfs_packed_ref *iref = NULL, *gref = NULL;
	u8 *raw = NULL, *tmp = NULL, *gbuf = NULL, *ebuf = NULL, *node = NULL;
	u32 gpos = 0, gn = 0, ngroups = 0;
	u64 sid = 0;
	u32 *glen = NULL;		/* lunghezza nel file del gruppo che finisce al chunk i */
	struct hfs_model *model = NULL;
	u32 elen_cur = 0;
	u64 size, pos, total_comp = 0, sum_raw = 0, doff = 0, istart = 0, nbytes = 0, base, foff, flen;
	u32 i, nnew = 0, ndup = 0, nin = 0, nitems_est, tries = 0;
	bool began = false, locked = false, ilocked = false, plocked = false, reply = false, part, direct;
	int ret;

	xa_init(&seen);
	if (copy_from_user(&p, arg, sizeof(p)))
		return -EFAULT;
	if (p.flags & ~(HFS_PACK_PART | HFS_PACK_ABORT) || (p.flags == (HFS_PACK_PART | HFS_PACK_ABORT)))
		return -EINVAL;
	part = p.flags & HFS_PACK_PART;
	if (p.flags & HFS_PACK_ABORT) {
		if (p.nchunks || p.data_len)
			return -EINVAL;
	} else if (!p.nchunks || p.nchunks > HFS_PACK_CALL_MAX_CHUNKS || p.data_len > 2ull * HFS_PACK_CALL_MAX_BYTES) {
		return -EINVAL;
	}
	if (sb_rdonly(sb))
		return -EROFS;
	inode = hfs_get_reg(sb, p.ino);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	inode_lock(inode);
	locked = true;
	if (p.flags & HFS_PACK_ABORT) {		/* scarta quanto archiviato a campate finora */
		ret = S_ISREG(inode->i_mode) ? hfs_pack_discard_stage(inode) : -EINVAL;
		goto out;
	}
	ret = -EINVAL;
	size = i_size_read(inode);
	if (!S_ISREG(inode->i_mode) || HFS_I(inode)->leaf_type != HFS_LEAF_PLAIN || !size || p.offset >= size)
		goto out;
	ret = -ESTALE;
	if (!p.offset && HFS_I(inode)->gen != p.expect_gen)
		goto out;
	direct = !p.offset && !part;
	ret = -EBUSY;
	if (atomic_read(&HFS_I(inode)->opens))
		goto out;
	if (HFS_I(inode)->hflags & HFS_INO_OVERLAY) {	/* dopo i controlli: il ripristino aggiorna la generazione */
		ret = hfs_unpack_inode(inode);
		if (ret)
			goto out;
	}

	ret = -ENOMEM;
	s.pc = kvmalloc_array(p.nchunks, sizeof(*s.pc), GFP_KERNEL);
	s.doff = kvmalloc_array(p.nchunks, sizeof(u64), GFP_KERNEL);
	s.isnew = kvzalloc(p.nchunks, GFP_KERNEL);
	s.dbuf = kvmalloc(max_t(u64, p.data_len, 1), GFP_KERNEL);
	s.seen = kvcalloc(p.nchunks, sizeof(*s.seen), GFP_KERNEL);
	raw = kvmalloc(HFS_MAX_CHUNK, GFP_KERNEL);
	tmp = kvmalloc(HFS_MAX_CHUNK, GFP_KERNEL);
	rl.r = kvcalloc(p.nchunks, sizeof(*rl.r), GFP_KERNEL);
	iref = kmalloc_array(HFS_PACKED_MAX_REFS, sizeof(*iref), GFP_KERNEL);
	gref = kmalloc_array(HFS_SEQ_MAX_REFS, sizeof(*gref), GFP_KERNEL);
	gbuf = kvmalloc(HFS_ENC_MAX_DECODED, GFP_KERNEL);
	ebuf = kvmalloc(HFS_ENC_MAX, GFP_KERNEL);
	node = kmalloc(SEQ_BUF, GFP_KERNEL);
	glen = kvcalloc(p.nchunks, sizeof(*glen), GFP_KERNEL);
	if (!glen || !s.seen || !s.pc || !s.doff || !s.isnew || !s.dbuf || !raw || !tmp || !rl.r || !iref || !gref || !gbuf || !ebuf || !node)
		goto out;
	ret = -EFAULT;
	if (copy_from_user(s.pc, u64_to_user_ptr(p.chunks), p.nchunks * sizeof(*s.pc)) ||
	    (p.data_len && copy_from_user(s.dbuf, u64_to_user_ptr(p.data), p.data_len)))
		goto out;

	/* coerenza dei descrittori */
	ret = -EINVAL;
	for (i = 0; i < p.nchunks; i++) {
		struct hfs_pack_chunk *c = &s.pc[i];

		if (!c->raw_len || c->raw_len > HFS_MAX_CHUNK || c->comp_len > HFS_MAX_CHUNK || c->codec > HFS_CODEC_ZSTD ||
		    (c->comp_len && c->codec == HFS_CODEC_RAW && c->comp_len != c->raw_len) ||
		    (c->dict_id && c->codec != HFS_CODEC_ZSTD))
			goto out;
		s.doff[i] = doff;
		doff += c->comp_len;
		if (!c->enc) {
			sum_raw += c->raw_len;
		} else {
			const struct hfs_codec_ops *co = hfs_codec_use(sb, c->enc);

			if (!co) {
				ret = -ENOPKG;
				goto out;
			}
			if (!co->valid(c->enc_width, c->enc_eol) || c->enc_first > 1)
				goto out;
			if (c->enc_first) {
				gpos = gn = 0;
				ngroups++;
				if (co->join) {		/* la lunghezza nel file e' in testa al contenuto, dato grezzo nella richiesta */
					if (c->codec != HFS_CODEC_RAW || c->comp_len < 4 || s.doff[i] + c->comp_len > p.data_len)
						goto out;
					elen_cur = get_unaligned_le32(s.dbuf + s.doff[i]);
					if (!elen_cur || elen_cur > HFS_ENC_MAX)
						goto out;
				}
			} else if (!i || c[-1].enc != c->enc || c[-1].enc_width != c->enc_width || c[-1].enc_eol != c->enc_eol) {
				goto out;
			}
			gpos += c->raw_len;
			if (++gn > HFS_SEQ_MAX_REFS || gpos > HFS_ENC_MAX_DECODED)
				goto out;
			if (group_last(s.pc, i, p.nchunks)) {
				u32 elen = co->join ? elen_cur : co->len(gpos, c->enc_width, c->enc_eol);

				if (elen > HFS_ENC_MAX)
					goto out;
				glen[i] = elen;
				sum_raw += elen;
			}
		}
		if (sum_raw > HFS_PACK_CALL_MAX_BYTES)
			goto out;
	}
	/* la campata sta nel file; l'ultima (senza PART) arriva esattamente alla fine, le altre si fermano prima */
	if (doff != p.data_len || p.offset + sum_raw > size || (part ? p.offset + sum_raw == size : p.offset + sum_raw != size))
		goto out;

	/*
	 * Da qui in poi lo stato STAGE e' protetto da pack_lock (contro lo scarto da scrittura/mmap). Si prende solo ora,
	 * dopo le copie da user space: un page fault sul buffer dell'utente prende mmap_lock, e page_mkwrite fa il contrario
	 * (mmap_lock, poi pack_lock): lockdep lo segnala come inversione.
	 *
	 * invalidate_lock esclusivo: il controllo "nessuno ha il file aperto" non basta, qualcuno puo' aprirlo dopo e
	 * scrivere via mmap. Da qui page_mkwrite aspetta; le pagine gia' sporche si scrivono ora (e tornano protette in
	 * scrittura), cosi' il contenuto archiviato e' l'ultimo e nessuna pagina sporca resta su un file PACKED.
	 */
	filemap_invalidate_lock(inode->i_mapping);
	ilocked = true;
	ret = filemap_write_and_wait(inode->i_mapping);
	if (ret)
		goto out;
	mutex_lock(&HFS_I(inode)->pack_lock);
	plocked = true;

	/* contenuto della campata (dalla page cache, quindi con i checksum dei blocchi verificati) */
	base = p.offset & PAGE_MASK;
	foff = p.offset - base;
	flen = foff + sum_raw;
	ret = -ENOMEM;
	s.fbuf = kvmalloc(flen, GFP_KERNEL);
	if (!s.fbuf)
		goto out;
	for (pos = 0; pos < flen; pos += PAGE_SIZE) {
		struct folio *folio = read_mapping_folio(inode->i_mapping, (base + pos) >> PAGE_SHIFT, NULL);

		if (IS_ERR(folio)) {
			ret = PTR_ERR(folio);
			goto out;
		}
		memcpy_from_folio(s.fbuf + pos, folio, 0, min_t(u64, PAGE_SIZE, flen - pos));
		folio_put(folio);
		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			goto out;
		}
	}

	ret = hfs_begin(sb);
	if (ret)
		goto out;
	began = true;
	if (HFS_I(inode)->leaf_type != HFS_LEAF_PLAIN) {		/* difensivo: siamo sotto inode_lock */
		ret = -EINVAL;
		goto out;
	}
	if (!p.offset) {			/* si riparte da capo: l'eventuale parte vecchia si getta via */
		if (HFS_I(inode)->hflags & HFS_INO_PACKSTAGE) {
			ret = hfs_stage_drop(sb, inode->i_ino);
			if (!ret) {
				HFS_I(inode)->hflags &= ~HFS_INO_PACKSTAGE;
				ret = hfs_update_inode(inode);
			}
			if (ret) {
				hfs_abort(sb, "scarto dell'archiviazione a campate", ret);
				goto out;
			}
		}
	} else {				/* si prosegue: deve esserci quanto archiviato finora, e finire dove comincia questa campata */
		u64 end = 0;

		ret = (HFS_I(inode)->hflags & HFS_INO_PACKSTAGE) ? stage_end(sb, inode->i_ino, &end) : -ENOENT;
		if (ret == -ENOENT || (!ret && end != p.offset))
			ret = -ESTALE;
		if (ret)
			goto out;
	}

	hfs_end(sb);
	began = false;

	/*
	 * fase A: verifica di ogni chunk contro il file; nessuna modifica all'albero. Puo' durare minuti (un codec con
	 * modello ricodifica tutto), quindi tree_lock si prende solo in lettura e solo per leggere un chunk, un
	 * dizionario o un modello; decodifica del codec e confronti si fanno senza.
	 */
verify:
	gpos = 0;
	nnew = ndup = 0;
	total_comp = 0;
	memset(s.isnew, 0, p.nchunks);
	memset(s.seen, 0, p.nchunks * sizeof(*s.seen));
	xa_destroy(&seen);
	for (pos = 0, i = 0; i < p.nchunks; i++) {
		struct hfs_pack_chunk *c = &s.pc[i];
		struct pack_seen *v = &s.seen[i];
		struct hfs_chunk_item ci;
		u64 id = hash_id(c->hash);
		void *prev = xa_load(&seen, id);

		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			goto out;
		}
		cond_resched();
		if (c->enc && c->enc_first)
			gpos = 0;

		down_read(&sbi->tree_lock);
		ret = chunk_get(sb, id, &ci);
		if (ret && ret != -ENOENT)
			goto out_read;
		if (!ret) {				/* gia' presente nel volume */
			if (memcmp(ci.hash, c->hash, 32) || le32_to_cpu(ci.raw_len) != c->raw_len) {
				ret = memcmp(ci.hash, c->hash, 32) ? -EEXIST : -EILSEQ;
				goto out_read;
			}
			ret = chunk_decode(sb, &ci, raw, tmp);
			v->ci = ci;
			v->found = true;
			ndup++;
		} else if (prev) {			/* uguale a un chunk nuovo di questo stesso file */
			u32 j = xa_to_value(prev);

			if (memcmp(s.pc[j].hash, c->hash, 32) || s.pc[j].raw_len != c->raw_len) {
				ret = memcmp(s.pc[j].hash, c->hash, 32) ? -EEXIST : -EILSEQ;
				goto out_read;
			}
			/* il confronto con i byte del file si fa sul chunk di riferimento: ricostruiscilo */
			ret = decode_bytes(sb, s.pc[j].codec, s.pc[j].dict_id, s.dbuf + s.doff[j], s.pc[j].comp_len, raw, s.pc[j].raw_len);
			ndup++;
		} else if (!c->comp_len) {		/* chunk "gia' presente" che non c'e' */
			ret = -ENOENT;
		} else {
			ret = c->dict_id ? dict_ident(sb, c->dict_id, &v->dict) : 0;
			if (!ret)
				ret = decode_bytes(sb, c->codec, c->dict_id, s.dbuf + s.doff[i], c->comp_len, raw, c->raw_len);
			if (ret == -EUCLEAN)
				ret = -EINVAL;		/* dati compressi non validi */
			if (!ret)
				ret = xa_err(xa_store(&seen, id, xa_mk_value(i), GFP_KERNEL));
			if (!ret) {
				s.isnew[i] = 1;
				nnew++;
				total_comp += c->comp_len;
			}
		}
		if (ret)
			goto out_read;
		up_read(&sbi->tree_lock);
		ret = pack_check(c, raw, s.fbuf + foff + pos, gbuf, gpos);
		if (ret)
			goto out;
		if (!c->enc) {
			pos += c->raw_len;
			continue;
		}
		gpos += c->raw_len;
		if (group_last(s.pc, i, p.nchunks)) {	/* il tratto ricodificato deve essere quello del file */
			const struct hfs_codec_ops *co = sbi->codecs[c->enc];
			u32 elen = glen[i];

			if (pos + elen > sum_raw) {
				ret = -EILSEQ;
				goto out;
			}
			if (co->join) {
				if (c->enc_width) {
					model_put(sbi, model);
					model = NULL;
					down_read(&sbi->tree_lock);
					ret = dict_ident(sb, c->enc_width, &v->model);
					if (!ret) {
						model = model_get(sb, c->enc_width);
						if (IS_ERR(model)) {
							ret = -ENOENT;
							model = NULL;
						}
					}
					if (ret)
						goto out_read;
					up_read(&sbi->tree_lock);
				}
				ret = co->join(c->enc_width ? model->data : NULL, gbuf, gpos, ebuf, elen);
				if (ret) {
					ret = ret == -ENOMEM ? ret : -EILSEQ;
					goto out;
				}
			} else if (co->encode(gbuf, gpos, c->enc_width, c->enc_eol, ebuf) != elen) {
				ret = -EILSEQ;
				goto out;
			}
			if (memcmp(ebuf, s.fbuf + foff + pos, elen)) {
				ret = -EILSEQ;
				goto out;
			}
			pos += elen;
		}
	}
	gn = 0;
	if (pos != sum_raw) {
		ret = -EILSEQ;
		goto out;
	}


	/* da qui in scrittura: prima di toccare l'albero, cio' che la verifica ha letto deve essere ancora li' */
	ret = hfs_begin(sb);
	if (ret)
		goto out;
	began = true;
	ret = pack_still_valid(sb, &p, &s);
	if (ret == -EAGAIN && ++tries < HFS_PACK_VERIFY_TRIES) {
		hfs_end(sb);
		began = false;
		pr_info_ratelimited("hyperfs: l'albero e' cambiato durante la verifica, si ripete (inode %llu)\n", p.ino);
		goto verify;
	}
	if (ret)
		goto out;

	/* piano di allocazione: tutte le run vengono prese ora, cosi' un fallimento non lascia nulla a meta' */
	{
		u64 cap = sbi->oseg.open ? (u64)sbi->oseg.nblocks * HFS_BLOCK_SIZE - sbi->oseg.used : 0;

		for (i = 0; i < p.nchunks; i++) {
			u32 len, got = 0;
			u64 start;

			if (!s.isnew[i])
				continue;
			len = s.pc[i].comp_len;
			if (len <= cap) {
				cap -= len;
				continue;
			}
			start = hfs_alloc_run(sb, DIV_ROUND_UP(len, HFS_BLOCK_SIZE), HFS_SEG_MAX_BLOCKS, &got);
			if (!start) {
				ret = -ENOSPC;
				goto unplan;
			}
			rl.r[rl.cnt].start = start;
			rl.r[rl.cnt].n = got;
			rl.cnt++;
			cap = (u64)got * HFS_BLOCK_SIZE - len;
		}
	}
	nitems_est = nnew / 16 + p.nchunks / 40 + ngroups / 4 + 32;
	if (ngroups) {
		ret = seq_new_id(sb, &sid);
		if (ret)
			goto unplan;
	}
	if (hfs_avail_blocks(sbi) < HFS_RESERVE_BLOCKS + nitems_est) {
		ret = -ENOSPC;
		goto unplan;
	}

	/* fase B: tutte le modifiche, in una transazione */
	{
		u64 freed;

		if (direct) {
			ret = hfs_truncate_extents(sb, inode->i_ino, 0, &freed);	/* via le estensioni PLAIN (il file e' PLAIN) */
			if (ret)
				goto fail;
			inode->i_blocks = 0;
		}
		for (pos = 0, i = 0; i < p.nchunks; pos += s.pc[i].raw_len, i++) {
			struct hfs_pack_chunk *c = &s.pc[i];
			u64 id = hash_id(c->hash);
			struct hfs_chunk_item ci;

			if (s.isnew[i]) {
				u64 seg;
				u32 off;

				memset(&ci, 0, sizeof(ci));
				memcpy(ci.hash, c->hash, 32);
				ci.raw_len = cpu_to_le32(c->raw_len);
				ci.comp_len = cpu_to_le32(c->comp_len);
				ci.codec = c->codec;
				ci.dict_id = cpu_to_le16(c->dict_id);
				ci.refs = cpu_to_le32(1);
				ci.crc = cpu_to_le32(crc32c(~0u, s.dbuf + s.doff[i], c->comp_len));
				ret = seg_place(sb, &rl, s.dbuf + s.doff[i], c->comp_len, &seg, &off);
				if (ret)
					goto fail;
				ci.seg_start = cpu_to_le64(seg);
				ci.seg_off = cpu_to_le32(off);
				ret = chunk_put(sb, id, &ci);
				if (!ret)
					ret = seg_adjust_live(sb, seg, +1, off + c->comp_len);
				if (!ret)
					ret = dict_adjust(sb, c->dict_id, +1);
				if (ret)
					goto fail;
				sbi->st_chunks++;
				sbi->st_chunk_raw += c->raw_len;
				sbi->st_chunk_stored += c->comp_len;
			} else {
				ret = chunk_get(sb, id, &ci);
				if (ret == -ENOENT)
					ret = -EUCLEAN;
				if (ret)
					goto fail;
				ci.refs = cpu_to_le32(le32_to_cpu(ci.refs) + 1);
				ret = chunk_put(sb, id, &ci);
				if (ret)
					goto fail;
			}
			sbi->st_chunk_refs++;
			if (!c->enc) {
				iref[nin].id = cpu_to_le64(id);
				iref[nin].len = cpu_to_le32(c->raw_len);
				nin++;
			} else {
				if (c->enc_first)
					gn = gpos = 0;
				gref[gn].id = cpu_to_le64(id);
				gref[gn].len = cpu_to_le32(c->raw_len);
				gn++;
				gpos += c->raw_len;
				if (group_last(s.pc, i, p.nchunks)) {	/* nodo con codec, poi il riferimento al nodo */
					struct hfs_seq_item *h = (void *)node;
					struct hfs_key k = hfs_mkkey(HFS_CHUNK_OBJ, HFS_SEQ_ITEM, sid);
					u32 elen = glen[i];

					memset(h, 0, sizeof(*h));
					h->refs = cpu_to_le32(1);
					h->nrefs = cpu_to_le32(gn);
					h->len = cpu_to_le64(elen);
					h->depth = 1;
					h->enc = c->enc;
					h->eol = c->enc_eol;
					h->width = cpu_to_le16(c->enc_width);
					memcpy(seq_refs(node), gref, gn * sizeof(*gref));
					ret = hfs_item_insert(sb, &k, node, sizeof(*h) + gn * sizeof(*gref));
					if (ret)
						goto fail;
					if (c->enc == HFS_ENC_MP3) {
						ret = dict_adjust(sb, c->enc_width, +1);
						if (ret)
							goto fail;
					}
					sbi->st_seqs++;
					sbi->st_seq_refs++;
					sbi->disk.feat_incompat |= cpu_to_le32(HFS_INCOMPAT_SEQ | HFS_INCOMPAT_CODEC);
					if (c->enc != HFS_ENC_BASE64) {
						sbi->disk.feat_incompat |= cpu_to_le32(HFS_INCOMPAT_CODEC_EXT);
						sbi->disk.codecs |= cpu_to_le32(1u << c->enc);
					}
					iref[nin].id = cpu_to_le64(sid++);
					iref[nin].len = cpu_to_le32(elen | HFS_SEQ_FLAG);
					nin++;
				}
			}
			if (nin && (nin == HFS_PACKED_MAX_REFS || i == p.nchunks - 1)) {
				u8 *item = kmalloc(sizeof(struct hfs_packed_extent) + nin * sizeof(*iref), GFP_NOFS);
				struct hfs_packed_extent *pe = (void *)item;
				struct hfs_key k = hfs_mkkey(inode->i_ino, direct ? HFS_FILE_EXTENT_ITEM : HFS_STAGE_ITEM, p.offset + istart);
				u64 ilen = 0;
				u32 j;

				if (!item) {
					ret = -ENOMEM;
					goto fail;
				}
				for (j = 0; j < nin; j++)
					ilen += ref_len(&iref[j]);
				memset(pe, 0, sizeof(*pe));
				pe->kind = HFS_EXT_PACKED;
				pe->nrefs = cpu_to_le32(nin);
				pe->len = cpu_to_le64(ilen);
				memcpy(item + sizeof(*pe), iref, nin * sizeof(*iref));
				ret = hfs_item_insert(sb, &k, item, sizeof(*pe) + nin * sizeof(*iref));
				kfree(item);
				if (ret)
					goto fail;
				istart += ilen;
				nin = 0;
			}
		}
		sbi->disk.feat_incompat |= cpu_to_le32(HFS_INCOMPAT_PACKED);
		if (direct) {
			/* dimensione "su disco" dichiarata: somma dei byte memorizzati dei chunk riferiti (condivisi inclusi) */
			for (i = 0; i < p.nchunks; i++) {
				struct hfs_chunk_item ci;

				ret = chunk_get(sb, hash_id(s.pc[i].hash), &ci);
				if (ret)
					goto fail;
				nbytes += le32_to_cpu(ci.comp_len);
			}
			inode->i_blocks = DIV_ROUND_UP(nbytes, 512);
			HFS_I(inode)->leaf_type = HFS_LEAF_PACKED;
			sbi->st_packed_files++;
			ret = hfs_update_inode(inode);
		} else if (part) {
			HFS_I(inode)->hflags |= HFS_INO_PACKSTAGE;
			ret = hfs_update_inode(inode);
		} else {
			ret = stage_finish(sb, inode);	/* ultima campata: il file diventa PACKED nella stessa transazione */
		}
		if (ret)
			goto fail;
	}
	p.new_chunks = nnew;
	p.dedup_chunks = ndup;
	p.stored_bytes = total_comp;
	ret = 0;
	hfs_end(sb);
	began = false;
	/*
	 * Niente commit immediato: lo stato e' coerente comunque (fino al commit resta quello vecchio, con i blocchi PLAIN
	 * ancora in uso) e piu' archiviazioni nello stesso intervallo condividono il segmento aperto: un commit per file
	 * sprecherebbe un blocco intero per ogni piccolo messaggio.
	 */
	reply = true;			/* la risposta all'utente si copia dopo aver rilasciato pack_lock e inode_lock (vedi sopra) */
	goto out;
fail:
	hfs_abort(sb, "archiviazione PACKED", ret);
	goto out;
out_read:
	up_read(&sbi->tree_lock);
	goto out;
unplan:
	{
		u32 j;

		for (j = 0; j < rl.cnt; j++)
			hfs_unalloc_run(sb, rl.r[j].start, rl.r[j].n);
	}
out:
	if (began)
		hfs_end(sb);
	if (plocked)
		mutex_unlock(&HFS_I(inode)->pack_lock);
	if (ilocked)
		filemap_invalidate_unlock(inode->i_mapping);
	if (locked)
		inode_unlock(inode);
	iput(inode);
	if (reply && copy_to_user(arg, &p, sizeof(p)))
		ret = -EFAULT;
	xa_destroy(&seen);
	kvfree(s.pc);
	kvfree(s.doff);
	kvfree(s.isnew);
	kvfree(s.dbuf);
	kvfree(s.fbuf);
	kvfree(s.seen);
	kvfree(raw);
	kvfree(tmp);
	kvfree(rl.r);
	kfree(iref);
	kfree(gref);
	kvfree(gbuf);
	kvfree(glen);
	model_put(sbi, model);
	kvfree(ebuf);
	kfree(node);
	return ret;
}

static int do_unpack(struct super_block *sb, void __user *arg)
{
	struct hfs_ioc_unpack u;
	struct inode *inode;
	int ret;

	if (copy_from_user(&u, arg, sizeof(u)))
		return -EFAULT;
	if (u.flags)
		return -EINVAL;
	if (sb_rdonly(sb))
		return -EROFS;
	inode = hfs_get_reg(sb, u.ino);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	inode_lock(inode);
	ret = -EINVAL;
	if (!S_ISREG(inode->i_mode) || (HFS_I(inode)->leaf_type != HFS_LEAF_PACKED && !(HFS_I(inode)->hflags & HFS_INO_OVERLAY)))
		goto out;
	ret = -ESTALE;
	if (HFS_I(inode)->gen != u.expect_gen)
		goto out;
	ret = -EBUSY;
	if (atomic_read(&HFS_I(inode)->opens))
		goto out;
	ret = hfs_unpack_inode(inode);
out:
	inode_unlock(inode);
	iput(inode);
	return ret;
}

/* ================================================================== dizionari e operazioni sui chunk */
static int do_dict_add(struct super_block *sb, void __user *arg)
{
	struct hfs_ioc_dict_add a;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_dict_item di = {};
	struct hfs_cursor c;
	struct hfs_key key, want = hfs_mkkey(HFS_CHUNK_OBJ, HFS_DICT_ITEM, 0);
	u8 *buf, *cmp;
	u32 crc, id = 0, last = 0, nb, b;
	u64 start;
	int ret;
	bool began = false;

	if (copy_from_user(&a, arg, sizeof(a)))
		return -EFAULT;
	if ((a.flags & ~(HFS_DICT_F_NODE | 0xffff00u)) || (!(a.flags & HFS_DICT_F_NODE) && a.flags) || a.size < 16 ||
	    (a.size > HFS_MAX_DICT && a.size != HFS_MODEL_SIZE))
		return -EINVAL;
	if (a.size != HFS_MODEL_SIZE && a.size > READ_ONCE(max_dict_bytes))
		return -EFBIG;
	if (sb_rdonly(sb))
		return -EROFS;
	buf = kvmalloc(a.size, GFP_KERNEL);
	cmp = kvmalloc(a.size, GFP_KERNEL);
	if (!buf || !cmp) {
		ret = -ENOMEM;
		goto out;
	}
	if (copy_from_user(buf, u64_to_user_ptr(a.data), a.size)) {
		ret = -EFAULT;
		goto out;
	}
	/* dizionari formattati (ZDICT) oppure modelli dei codec */
	if (a.size == HFS_MODEL_SIZE ? get_unaligned_le32(buf) != HFS_MODEL_MAGIC : get_unaligned_le32(buf) != HFS_DICT_MAGIC) {
		ret = -EINVAL;
		goto out;
	}
	crc = crc32c(~0u, buf, a.size);
	ret = hfs_begin(sb);
	if (ret)
		goto out;
	began = true;
	/* dizionario identico gia' presente? e primo id libero */
	hfs_cursor_init(&c, sb);
	ret = hfs_cursor_seek_ge(&c, &want);
	while (!ret) {
		const void *data;
		u32 len;

		ret = hfs_cursor_item(&c, &key, &data, &len);
		if (ret)
			break;
		if (le64_to_cpu(key.objectid) != HFS_CHUNK_OBJ || key.type != HFS_DICT_ITEM)
			break;
		if (len == sizeof(di)) {
			const struct hfs_dict_item *d = data;

			if (le32_to_cpu(d->size) == a.size && le32_to_cpu(d->crc) == crc) {
				struct hfs_dict_item dd = *d;

				if (!dict_read_bytes(sb, &dd, cmp) && !memcmp(cmp, buf, a.size)) {
					a.id = le64_to_cpu(key.offset);
					a.existed = 1;
					hfs_cursor_release(&c);
					ret = 0;
					goto done;
				}
			}
		}
		if (le64_to_cpu(key.offset) == (u64)last + 1)
			last++;
		ret = hfs_cursor_next(&c);
	}
	hfs_cursor_release(&c);
	if (ret && ret != -ENOENT)
		goto out;
	id = last + 1;
	if (id > 0xffff) {
		ret = -ENOSPC;
		goto out;
	}
	nb = DIV_ROUND_UP(a.size, HFS_BLOCK_SIZE);
	if (hfs_avail_blocks(sbi) < HFS_RESERVE_BLOCKS + nb + 8) {
		ret = -ENOSPC;
		goto out;
	}
	start = hfs_alloc_run(sb, nb, nb, &nb);
	if (!start) {
		ret = -ENOSPC;
		goto out;
	}
	for (b = 0; b < nb; b++) {
		struct buffer_head *bh = sb_getblk(sb, start + b);
		u32 n = min_t(u32, HFS_BLOCK_SIZE, a.size - b * HFS_BLOCK_SIZE);

		if (!bh) {
			ret = -ENOMEM;
			goto fail;
		}
		lock_buffer(bh);
		memset(bh->b_data, 0, HFS_BLOCK_SIZE);
		memcpy(bh->b_data, buf + b * HFS_BLOCK_SIZE, n);
		set_buffer_uptodate(bh);
		unlock_buffer(bh);
		mark_buffer_dirty(bh);
		brelse(bh);
	}
	di.size = cpu_to_le32(a.size);
	di.crc = cpu_to_le32(crc);
	di.zdict_id = cpu_to_le32(a.size == HFS_MODEL_SIZE ? HFS_MODEL_MAGIC : get_unaligned_le32(buf + 4));
	di.created_ns = cpu_to_le64(ktime_get_real_ns());
	di.start = cpu_to_le64(start);
	di.nblocks = cpu_to_le32(nb);
	di.home = cpu_to_le32(a.flags & HFS_DICT_F_NODE ? min_t(u32, a.flags >> 8, nr_node_ids - 1) + 1 : 0);
	memcpy(di.label, a.label, sizeof(di.label));
	di.label[sizeof(di.label) - 1] = 0;
	{
		struct hfs_key k = hfs_mkkey(HFS_CHUNK_OBJ, HFS_DICT_ITEM, id);

		ret = hfs_item_insert(sb, &k, &di, sizeof(di));
	}
	if (ret)
		goto fail;
	sbi->st_dicts++;
	sbi->st_dict_bytes += a.size;
	sbi->disk.feat_incompat |= cpu_to_le32(HFS_INCOMPAT_PACKED);
	a.id = id;
	a.existed = 0;
done:
	hfs_end(sb);
	began = false;
	ret = copy_to_user(arg, &a, sizeof(a)) ? -EFAULT : 0;
	goto out;
fail:
	hfs_abort(sb, "nuovo dizionario", ret);
out:
	if (began)
		hfs_end(sb);
	kvfree(buf);
	kvfree(cmp);
	return ret;
}

static void dict_fill_info(const struct hfs_dict_item *d, u32 id, struct hfs_dict_info *o)
{
	memset(o, 0, sizeof(*o));
	o->id = id;
	o->size = le32_to_cpu(d->size);
	o->refs = le32_to_cpu(d->refs);
	o->zdict_id = le32_to_cpu(d->zdict_id);
	o->crc = le32_to_cpu(d->crc);
	o->nblocks = le32_to_cpu(d->nblocks);
	o->created_ns = le64_to_cpu(d->created_ns);
	memcpy(o->label, d->label, sizeof(o->label));
	o->node = le32_to_cpu(d->home) ? le32_to_cpu(d->home) - 1 : (u32)-1;
}

static int do_dict_list(struct super_block *sb, void __user *arg)
{
	struct hfs_ioc_dict_list l;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_dict_info *out;
	struct hfs_cursor c;
	struct hfs_key key, want = hfs_mkkey(HFS_CHUNK_OBJ, HFS_DICT_ITEM, 0);
	u32 n = 0;
	int ret;

	if (copy_from_user(&l, arg, sizeof(l)))
		return -EFAULT;
	if (!l.max || l.max > 1024)
		return -EINVAL;
	out = kvcalloc(l.max, sizeof(*out), GFP_KERNEL);
	if (!out)
		return -ENOMEM;
	down_read(&sbi->tree_lock);
	hfs_cursor_init(&c, sb);
	ret = hfs_cursor_seek_ge(&c, &want);
	while (!ret && n < l.max) {
		const void *data;
		u32 len;

		ret = hfs_cursor_item(&c, &key, &data, &len);
		if (ret)
			break;
		if (le64_to_cpu(key.objectid) != HFS_CHUNK_OBJ || key.type != HFS_DICT_ITEM)
			break;
		if (len == sizeof(struct hfs_dict_item))
			dict_fill_info(data, le64_to_cpu(key.offset), &out[n++]);
		ret = hfs_cursor_next(&c);
	}
	hfs_cursor_release(&c);
	up_read(&sbi->tree_lock);
	if (ret == -ENOENT)
		ret = 0;
	if (!ret) {
		l.nret = n;
		if (copy_to_user(u64_to_user_ptr(l.buf), out, n * sizeof(*out)) || copy_to_user(arg, &l, sizeof(l)))
			ret = -EFAULT;
	}
	kvfree(out);
	return ret;
}

static int do_dict_read(struct super_block *sb, void __user *arg)
{
	struct hfs_ioc_dict_read r;
	struct hfs_dict_item di;
	u8 *buf;
	int ret;

	if (copy_from_user(&r, arg, sizeof(r)))
		return -EFAULT;
	buf = kvmalloc(max_t(u32, HFS_MAX_DICT, HFS_MODEL_SIZE), GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	down_read(&HFS_SB(sb)->tree_lock);
	ret = dict_get(sb, r.id, &di);
	if (!ret)
		ret = dict_read_bytes(sb, &di, buf);
	up_read(&HFS_SB(sb)->tree_lock);
	if (!ret) {
		r.size = le32_to_cpu(di.size);
		if (r.buflen < r.size)
			ret = -ENOSPC;
		else if (copy_to_user(u64_to_user_ptr(r.buf), buf, r.size) || copy_to_user(arg, &r, sizeof(r)))
			ret = -EFAULT;
	}
	kvfree(buf);
	return ret;
}

static int do_dict_del(struct super_block *sb, void __user *arg)
{
	struct hfs_ioc_dict_del d;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_dict_item di;
	struct hfs_key k;
	u32 b;
	int ret;

	if (copy_from_user(&d, arg, sizeof(d)))
		return -EFAULT;
	if (sb_rdonly(sb))
		return -EROFS;
	ret = hfs_begin_free(sb);
	if (ret)
		return ret;
	ret = dict_get(sb, d.id, &di);
	if (ret)
		goto out;
	ret = -EBUSY;
	if (le32_to_cpu(di.refs))
		goto out;
	k = hfs_mkkey(HFS_CHUNK_OBJ, HFS_DICT_ITEM, d.id);
	ret = hfs_item_delete(sb, &k);
	if (ret) {
		hfs_abort(sb, "cancella dizionario", ret);
		goto out;
	}
	for (b = 0; b < le32_to_cpu(di.nblocks); b++)
		hfs_free_block(sb, le64_to_cpu(di.start) + b);
	sbi->st_dicts--;
	sbi->st_dict_bytes -= le32_to_cpu(di.size);
	ddict_drop(sbi, d.id);
	model_drop(sbi, d.id);
out:
	hfs_end(sb);
	return ret;
}

static int do_chunk_list(struct super_block *sb, void __user *arg)
{
	struct hfs_ioc_chunk_list l;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_chunk_info *out;
	struct hfs_cursor c;
	struct hfs_key key, want;
	u32 n = 0;
	int ret;

	if (copy_from_user(&l, arg, sizeof(l)))
		return -EFAULT;
	if (!l.max || l.max > 8192)
		return -EINVAL;
	out = kvcalloc(l.max, sizeof(*out), GFP_KERNEL);
	if (!out)
		return -ENOMEM;
	want = hfs_mkkey(HFS_CHUNK_OBJ, HFS_CHUNK_ITEM, l.since);
	l.next = 0;
	down_read(&sbi->tree_lock);
	hfs_cursor_init(&c, sb);
	ret = hfs_cursor_seek_ge(&c, &want);
	while (!ret) {
		const struct hfs_chunk_item *ci;
		const void *data;
		u32 len;

		ret = hfs_cursor_item(&c, &key, &data, &len);
		if (ret)
			break;
		if (le64_to_cpu(key.objectid) != HFS_CHUNK_OBJ || key.type != HFS_CHUNK_ITEM)
			break;
		if (n == l.max) {
			l.next = le64_to_cpu(key.offset);
			break;
		}
		ci = data;
		if (len == sizeof(*ci)) {
			out[n].id = le64_to_cpu(key.offset);
			out[n].raw_len = le32_to_cpu(ci->raw_len);
			out[n].comp_len = le32_to_cpu(ci->comp_len);
			out[n].refs = le32_to_cpu(ci->refs);
			out[n].dict_id = le16_to_cpu(ci->dict_id);
			out[n].codec = ci->codec;
			out[n].seg_start = le64_to_cpu(ci->seg_start);
			out[n].seg_off = le32_to_cpu(ci->seg_off);
			n++;
		}
		ret = hfs_cursor_next(&c);
	}
	hfs_cursor_release(&c);
	up_read(&sbi->tree_lock);
	if (ret == -ENOENT)
		ret = 0;
	if (!ret) {
		l.nret = n;
		if (copy_to_user(u64_to_user_ptr(l.buf), out, n * sizeof(*out)) || copy_to_user(arg, &l, sizeof(l)))
			ret = -EFAULT;
	}
	kvfree(out);
	return ret;
}

static int do_chunk_read(struct super_block *sb, void __user *arg)
{
	struct hfs_ioc_chunk_read r;
	struct hfs_chunk_item ci;
	u8 *raw, *tmp;
	int ret;

	if (copy_from_user(&r, arg, sizeof(r)))
		return -EFAULT;
	raw = kvmalloc(HFS_MAX_CHUNK, GFP_KERNEL);
	tmp = kvmalloc(HFS_MAX_CHUNK, GFP_KERNEL);
	if (!raw || !tmp) {
		ret = -ENOMEM;
		goto out;
	}
	down_read(&HFS_SB(sb)->tree_lock);
	ret = chunk_get(sb, r.id, &ci);
	if (!ret)
		ret = chunk_decode(sb, &ci, raw, tmp);
	up_read(&HFS_SB(sb)->tree_lock);
	if (!ret) {
		r.len = le32_to_cpu(ci.raw_len);
		if (r.buflen < r.len)
			ret = -ENOSPC;
		else if (copy_to_user(u64_to_user_ptr(r.buf), raw, r.len) || copy_to_user(arg, &r, sizeof(r)))
			ret = -EFAULT;
	}
out:
	kvfree(raw);
	kvfree(tmp);
	return ret;
}

static int do_chunk_recomp(struct super_block *sb, void __user *arg)
{
	struct hfs_ioc_chunk_recomp r;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_chunk_item ci;
	struct runlist rl = {};
	struct run run;
	u8 *cur = NULL, *neu = NULL, *tmp = NULL, *data = NULL;
	u32 rawlen, oldcomp;
	u16 olddict;
	u64 oldseg, seg;
	u32 off;
	bool began = false, planned = false;
	int ret;

	if (copy_from_user(&r, arg, sizeof(r)))
		return -EFAULT;
	if (sb_rdonly(sb))
		return -EROFS;
	if (!r.comp_len || r.comp_len > HFS_MAX_CHUNK || r.codec > HFS_CODEC_ZSTD || (r.dict_id && r.codec != HFS_CODEC_ZSTD))
		return -EINVAL;
	cur = kvmalloc(HFS_MAX_CHUNK, GFP_KERNEL);
	neu = kvmalloc(HFS_MAX_CHUNK, GFP_KERNEL);
	tmp = kvmalloc(HFS_MAX_CHUNK, GFP_KERNEL);
	data = kvmalloc(HFS_MAX_CHUNK, GFP_KERNEL);
	if (!cur || !neu || !tmp || !data) {
		ret = -ENOMEM;
		goto out;
	}
	if (copy_from_user(data, u64_to_user_ptr(r.data), r.comp_len)) {
		ret = -EFAULT;
		goto out;
	}
	ret = hfs_begin(sb);
	if (ret)
		goto out;
	began = true;
	ret = chunk_get(sb, r.id, &ci);
	if (ret)
		goto out;
	rawlen = le32_to_cpu(ci.raw_len);
	ret = chunk_decode(sb, &ci, cur, tmp);
	if (ret)
		goto out;
	if (r.codec == HFS_CODEC_RAW && r.comp_len != rawlen) {
		ret = -EINVAL;
		goto out;
	}
	ret = decode_bytes(sb, r.codec, r.dict_id, data, r.comp_len, neu, rawlen);
	if (ret == -EUCLEAN)
		ret = -EINVAL;
	if (ret)
		goto out;
	if (memcmp(cur, neu, rawlen)) {
		ret = -EILSEQ;
		goto out;
	}
	if (r.dict_id) {
		struct hfs_dict_item di;

		ret = dict_get(sb, r.dict_id, &di);
		if (ret)
			goto out;
	}
	if (hfs_avail_blocks(sbi) < HFS_RESERVE_BLOCKS + 16 + DIV_ROUND_UP(r.comp_len, HFS_BLOCK_SIZE)) {
		ret = -ENOSPC;
		goto out;
	}
	{
		u32 got, nblk = DIV_ROUND_UP(r.comp_len, HFS_BLOCK_SIZE);
		u64 start = hfs_alloc_run(sb, nblk, HFS_SEG_MAX_BLOCKS, &got);

		if (!start) {
			ret = -ENOSPC;
			goto out;
		}
		run.start = start;
		run.n = got;
		rl.r = &run;
		rl.cnt = 1;
		planned = true;
	}
	oldcomp = le32_to_cpu(ci.comp_len);
	olddict = le16_to_cpu(ci.dict_id);
	oldseg = le64_to_cpu(ci.seg_start);
	ret = seg_place(sb, &rl, data, r.comp_len, &seg, &off);
	if (ret)
		goto fail;
	if (!rl.next) {				/* il segmento aperto aveva posto: la run non serve */
		hfs_unalloc_run(sb, run.start, run.n);
	} else if (run.n > DIV_ROUND_UP(r.comp_len, HFS_BLOCK_SIZE) && sbi->oseg.start != run.start) {
		/* inatteso: la run e' gia' stata chiusa; resta com'e' (e' del segmento) */
	}
	planned = false;
	ret = seg_adjust_live(sb, seg, +1, off + r.comp_len);
	if (!ret)
		ret = dict_adjust(sb, r.dict_id, +1);
	if (!ret)
		ret = dict_adjust(sb, olddict, -1);
	if (ret)
		goto fail;
	ci.codec = r.codec;
	ci.dict_id = cpu_to_le16(r.dict_id);
	ci.comp_len = cpu_to_le32(r.comp_len);
	ci.seg_start = cpu_to_le64(seg);
	ci.seg_off = cpu_to_le32(off);
	ci.crc = cpu_to_le32(crc32c(~0u, data, r.comp_len));
	ret = chunk_put(sb, r.id, &ci);
	if (!ret)
		ret = seg_adjust_live(sb, oldseg, -1, 0);
	if (ret)
		goto fail;
	sbi->st_chunk_stored += r.comp_len;
	sbi->st_chunk_stored -= oldcomp;
	r.old_comp_len = oldcomp;
	hfs_end(sb);
	began = false;
	ret = copy_to_user(arg, &r, sizeof(r)) ? -EFAULT : 0;
	goto out;
fail:
	if (planned)
		hfs_unalloc_run(sb, run.start, run.n);
	hfs_abort(sb, "ricompressione chunk", ret);
out:
	if (began)
		hfs_end(sb);
	kvfree(cur);
	kvfree(neu);
	kvfree(tmp);
	kvfree(data);
	return ret;
}

static int do_seg_list(struct super_block *sb, void __user *arg)
{
	struct hfs_ioc_seg_list l;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_seg_info *out;
	struct hfs_cursor c;
	struct hfs_key key, want;
	u32 n = 0;
	int ret;

	if (copy_from_user(&l, arg, sizeof(l)))
		return -EFAULT;
	if (!l.max || l.max > 8192)
		return -EINVAL;
	out = kvcalloc(l.max, sizeof(*out), GFP_KERNEL);
	if (!out)
		return -ENOMEM;
	want = hfs_mkkey(HFS_CHUNK_OBJ, HFS_SEGMENT_ITEM, l.since);
	l.next = 0;
	down_read(&sbi->tree_lock);
	hfs_cursor_init(&c, sb);
	ret = hfs_cursor_seek_ge(&c, &want);
	while (!ret) {
		const struct hfs_segment_item *sg;
		const void *data;
		u32 len;

		ret = hfs_cursor_item(&c, &key, &data, &len);
		if (ret)
			break;
		if (le64_to_cpu(key.objectid) != HFS_CHUNK_OBJ || key.type != HFS_SEGMENT_ITEM)
			break;
		if (n == l.max) {
			l.next = le64_to_cpu(key.offset);
			break;
		}
		sg = data;
		if (len == sizeof(*sg)) {
			out[n].start = le64_to_cpu(key.offset);
			out[n].nblocks = le32_to_cpu(sg->nblocks);
			out[n].live = le32_to_cpu(sg->live);
			out[n].used = le32_to_cpu(sg->used);
			n++;
		}
		ret = hfs_cursor_next(&c);
	}
	hfs_cursor_release(&c);
	up_read(&sbi->tree_lock);
	if (ret == -ENOENT)
		ret = 0;
	if (!ret) {
		l.nret = n;
		if (copy_to_user(u64_to_user_ptr(l.buf), out, n * sizeof(*out)) || copy_to_user(arg, &l, sizeof(l)))
			ret = -EFAULT;
	}
	kvfree(out);
	return ret;
}

/* Sposta un chunk nel segmento aperto. 0 = spostato, 1 = saltato, <0 = errore dopo modifiche (abort gia' fatto). */
static int chunk_move_one(struct super_block *sb, u64 id, u8 *buf, u64 *bytes)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_chunk_item ci;
	struct hfs_oseg *o = &sbi->oseg;
	struct runlist rl = {};
	struct run run;
	u64 oldseg, seg;
	u32 comp, off;
	bool planned = false;
	int ret;

	ret = chunk_get(sb, id, &ci);
	if (ret)
		return 1;
	oldseg = le64_to_cpu(ci.seg_start);
	comp = le32_to_cpu(ci.comp_len);
	if (o->open && o->start == oldseg)
		return 1;			/* gia' nel segmento aperto: si riprova dopo il commit */
	if (chunk_read_stored(sb, &ci, buf))
		return 1;			/* byte illeggibili o checksum errato: non si tocca */
	if (!o->open || o->used + comp > o->nblocks * HFS_BLOCK_SIZE) {
		u32 got, nblk = DIV_ROUND_UP(comp, HFS_BLOCK_SIZE);
		u64 start;

		if (hfs_avail_blocks(sbi) < HFS_RESERVE_BLOCKS + 16 + nblk)
			return 1;
		start = hfs_alloc_run(sb, nblk, HFS_SEG_MAX_BLOCKS, &got);
		if (!start)
			return 1;
		run.start = start;
		run.n = got;
		rl.r = &run;
		rl.cnt = 1;
		planned = true;
	}
	ret = seg_place(sb, &rl, buf, comp, &seg, &off);
	if (ret)
		goto fail;
	planned = false;
	ret = seg_adjust_live(sb, seg, +1, off + comp);
	if (ret)
		goto fail;
	ci.seg_start = cpu_to_le64(seg);
	ci.seg_off = cpu_to_le32(off);
	ret = chunk_put(sb, id, &ci);
	if (!ret)
		ret = seg_adjust_live(sb, oldseg, -1, 0);
	if (ret)
		goto fail;
	*bytes += comp;
	return 0;
fail:
	if (planned)
		hfs_unalloc_run(sb, run.start, run.n);
	hfs_abort(sb, "compattamento", ret);
	return ret;
}

static int do_chunk_move(struct super_block *sb, void __user *arg)
{
	struct hfs_ioc_chunk_move m;
	u64 *ids;
	u8 *buf;
	u32 i;
	int ret;

	if (copy_from_user(&m, arg, sizeof(m)))
		return -EFAULT;
	if (!m.n || m.n > 1024)
		return -EINVAL;
	if (sb_rdonly(sb))
		return -EROFS;
	ids = kvmalloc_array(m.n, sizeof(*ids), GFP_KERNEL);
	buf = kvmalloc(HFS_MAX_CHUNK, GFP_KERNEL);
	if (!ids || !buf) {
		ret = -ENOMEM;
		goto out;
	}
	if (copy_from_user(ids, u64_to_user_ptr(m.ids), m.n * sizeof(*ids))) {
		ret = -EFAULT;
		goto out;
	}
	ret = hfs_begin(sb);
	if (ret)
		goto out;
	m.moved = m.skipped = 0;
	m.bytes_moved = 0;
	for (i = 0; i < m.n && !ret; i++) {
		int r = chunk_move_one(sb, ids[i], buf, &m.bytes_moved);

		if (r < 0)
			ret = r;
		else if (r)
			m.skipped++;
		else
			m.moved++;
	}
	hfs_end(sb);
	if (!ret && copy_to_user(arg, &m, sizeof(m)))
		ret = -EFAULT;
out:
	kvfree(ids);
	kvfree(buf);
	return ret;
}

static int do_file_chunks(struct super_block *sb, void __user *arg)
{
	struct hfs_ioc_file_chunks fc;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_chunk_info *out;
	struct pfile f = {};
	u64 i;
	u32 n = 0;
	int ret;

	if (copy_from_user(&fc, arg, sizeof(fc)))
		return -EFAULT;
	if (!fc.max || fc.max > 8192)
		return -EINVAL;
	out = kvcalloc(fc.max, sizeof(*out), GFP_KERNEL);
	if (!out)
		return -ENOMEM;
	fc.total = 0;
	down_read(&sbi->tree_lock);
	ret = pfile_collect(sb, fc.ino, HFS_FILE_EXTENT_ITEM, &f);
	if (ret == -ENOENT) {
		ret = 0;
		goto done;
	}
	if (ret)
		goto done;
	ret = pfile_flatten(sb, &f);
	if (ret)
		goto done;
	fc.total = f.nflat;
	for (i = fc.skip; i < f.nflat && n < fc.max; i++, n++) {
		struct hfs_chunk_item ci;

		ret = chunk_get(sb, le64_to_cpu(f.flat[i].id), &ci);
		if (ret) {
			ret = ret == -ENOENT ? -EUCLEAN : ret;
			break;
		}
		out[n].id = le64_to_cpu(f.flat[i].id);
		out[n].raw_len = le32_to_cpu(ci.raw_len);
		out[n].comp_len = le32_to_cpu(ci.comp_len);
		out[n].refs = le32_to_cpu(ci.refs);
		out[n].dict_id = le16_to_cpu(ci.dict_id);
		out[n].codec = ci.codec;
		out[n].seg_start = le64_to_cpu(ci.seg_start);
		out[n].seg_off = le32_to_cpu(ci.seg_off);
	}
done:
	up_read(&sbi->tree_lock);
	pfile_free(&f);
	fc.nret = n;
	if (!ret && (copy_to_user(u64_to_user_ptr(fc.buf), out, n * sizeof(*out)) || copy_to_user(arg, &fc, sizeof(fc))))
		ret = -EFAULT;
	kvfree(out);
	return ret;
}


/* ------------------------------------------------------------------ dedup gerarchica: FILE_REFS e SEQ_APPLY */
static int do_file_refs(struct super_block *sb, void __user *arg)
{
	struct hfs_ioc_file_chunks fc;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_ref_info *out;
	struct pfile f = {};
	u64 i;
	u32 n = 0;
	int ret;

	if (copy_from_user(&fc, arg, sizeof(fc)))
		return -EFAULT;
	if (!fc.max || fc.max > 8192)
		return -EINVAL;
	out = kvcalloc(fc.max, sizeof(*out), GFP_KERNEL);
	if (!out)
		return -ENOMEM;
	fc.total = 0;
	down_read(&sbi->tree_lock);
	ret = pfile_collect(sb, fc.ino, HFS_FILE_EXTENT_ITEM, &f);
	if (ret == -ENOENT) {
		ret = 0;
		goto done;
	}
	if (ret)
		goto done;
	fc.total = f.nr;
	for (i = fc.skip; i < f.nr && n < fc.max; i++, n++) {
		const struct hfs_packed_ref *r = &f.refs[i];

		out[n].id = le64_to_cpu(r->id);
		out[n].len = ref_len(r);
		if (ref_seq(r)) {
			u8 *buf = kmalloc(SEQ_BUF, GFP_NOFS);
			u32 sn;

			if (!buf) {
				ret = -ENOMEM;
				break;
			}
			ret = seq_get(sb, out[n].id, buf, &sn);
			if (!ret) {
				out[n].kind = ((struct hfs_seq_item *)buf)->enc ? HFS_REF_ENC : HFS_REF_SEQ;
				out[n].depth = ((struct hfs_seq_item *)buf)->depth;
				out[n].refs = le32_to_cpu(((struct hfs_seq_item *)buf)->refs);
			}
			kfree(buf);
		} else {
			struct hfs_chunk_item ci;

			ret = chunk_get(sb, out[n].id, &ci);
			if (ret == -ENOENT)
				ret = -EUCLEAN;
			if (!ret)
				out[n].refs = le32_to_cpu(ci.refs);
		}
		if (ret)
			break;
	}
done:
	up_read(&sbi->tree_lock);
	pfile_free(&f);
	fc.nret = n;
	if (!ret && (copy_to_user(u64_to_user_ptr(fc.buf), out, n * sizeof(*out)) || copy_to_user(arg, &fc, sizeof(fc))))
		ret = -EFAULT;
	kvfree(out);
	return ret;
}

/* Figli di una sequenza. */
static int do_seq_read(struct super_block *sb, void __user *arg)
{
	struct hfs_ioc_seq_read q;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_ref_info *out;
	struct hfs_seq_item *h;
	u8 *buf;
	u32 n = 0, i;
	int ret;

	if (copy_from_user(&q, arg, sizeof(q)))
		return -EFAULT;
	buf = kmalloc(SEQ_BUF, GFP_KERNEL);
	out = kcalloc(HFS_SEQ_MAX_REFS, sizeof(*out), GFP_KERNEL);
	if (!buf || !out) {
		kfree(buf);
		kfree(out);
		return -ENOMEM;
	}
	h = (void *)buf;
	down_read(&sbi->tree_lock);
	ret = seq_get(sb, q.id, buf, &n);
	if (ret == -EUCLEAN)
		ret = -ENOENT;		/* sequenza inesistente (o malformata: fsck la segnala) */
	if (ret)
		goto out;
	q.len = le64_to_cpu(h->len);
	q.depth = h->depth;
	q.refs = le32_to_cpu(h->refs);
	q.nrefs = n;
	for (i = 0; i < n; i++) {
		const struct hfs_packed_ref *r = &seq_refs(buf)[i];

		out[i].id = le64_to_cpu(r->id);
		out[i].len = ref_len(r);
		if (ref_seq(r)) {
			u8 *cb = kmalloc(SEQ_BUF, GFP_KERNEL);
			u32 cn;

			if (!cb) {
				ret = -ENOMEM;
				goto out;
			}
			ret = seq_get(sb, out[i].id, cb, &cn);
			if (!ret) {
				out[i].kind = ((struct hfs_seq_item *)cb)->enc ? HFS_REF_ENC : HFS_REF_SEQ;
				out[i].depth = ((struct hfs_seq_item *)cb)->depth;
				out[i].refs = le32_to_cpu(((struct hfs_seq_item *)cb)->refs);
			}
			kfree(cb);
			if (ret)
				goto out;
		}
	}
out:
	up_read(&sbi->tree_lock);
	kfree(buf);
	if (!ret) {
		q.nret = min(q.max, n);
		if ((q.nret && copy_to_user(u64_to_user_ptr(q.buf), out, q.nret * sizeof(*out))) || copy_to_user(arg, &q, sizeof(q)))
			ret = -EFAULT;
	}
	kfree(out);
	return ret;
}

/*
 * Stessa successione di chunk (id e lunghezza)? Confronto a flussi, senza materializzare le liste: ogni flusso e' un elenco
 * di riferimenti (livello 0, in memoria) con discesa nelle sequenze (livelli 1..HFS_SEQ_MAX_DEPTH, letti dall'albero).
 */
struct fcur {
	const struct hfs_packed_ref *r0;
	u32 n0;
	u8 *buf[HFS_SEQ_MAX_DEPTH + 1];
	u32 n[HFS_SEQ_MAX_DEPTH + 1], i[HFS_SEQ_MAX_DEPTH + 1], maxd[HFS_SEQ_MAX_DEPTH + 1];
	int top;
};

static void fcur_free(struct fcur *c)
{
	int k;

	for (k = 1; k < ARRAY_SIZE(c->buf); k++)
		kfree(c->buf[k]);
}

static void fcur_start(struct fcur *c, const struct hfs_packed_ref *r, u32 n)
{
	memset(c, 0, sizeof(*c));
	c->r0 = r;
	c->n[0] = n;
	c->maxd[0] = HFS_SEQ_MAX_DEPTH;
}

static int fcur_push(struct super_block *sb, struct fcur *c, const struct hfs_packed_ref *r, u32 maxd)
{
	struct hfs_seq_item *h;
	int k = c->top + 1;
	int ret;

	if (k > HFS_SEQ_MAX_DEPTH || !maxd)
		return -EUCLEAN;
	if (!c->buf[k]) {
		c->buf[k] = kmalloc(SEQ_BUF, GFP_NOFS);
		if (!c->buf[k])
			return -ENOMEM;
	}
	h = (void *)c->buf[k];
	ret = seq_get(sb, le64_to_cpu(r->id), c->buf[k], &c->n[k]);
	if (ret)
		return ret;
	if (h->depth > maxd || le64_to_cpu(h->len) != ref_len(r))
		return -EUCLEAN;
	if (h->enc)
		return 1;		/* foglia opaca: non si confronta per i chunk del contenuto decodificato */
	c->top = k;
	c->i[k] = 0;
	c->maxd[k] = h->depth - 1;
	return 0;
}

/* Prossimo chunk del flusso: 0 con *out valorizzato, 1 a fine flusso, <0 errore. */
static int fcur_next(struct super_block *sb, struct fcur *c, struct hfs_packed_ref *out)
{
	for (;;) {
		const struct hfs_packed_ref *r;
		int k = c->top, ret;

		if (c->i[k] >= c->n[k]) {
			if (!k)
				return 1;
			c->top--;
			continue;
		}
		r = (k ? seq_refs(c->buf[k]) : c->r0) + c->i[k]++;
		if (!ref_seq(r)) {
			*out = *r;
			return 0;
		}
		ret = fcur_push(sb, c, r, c->maxd[k]);
		if (ret == 1) {
			*out = *r;
			return 0;
		}
		if (ret)
			return ret;
	}
}

/* La sequenza seq_id e refs[0..n) del file danno la stessa successione di chunk? */
static int seq_equal(struct super_block *sb, u64 seq_id, const struct hfs_packed_ref *refs, u32 n, bool *same)
{
	struct fcur a, b;
	struct hfs_seq_item *h;
	struct hfs_packed_ref ra, rb;
	u8 *tmp = kmalloc(SEQ_BUF, GFP_NOFS);
	u32 an;
	int ea, eb, ret;

	*same = false;
	if (!tmp)
		return -ENOMEM;
	ret = seq_get(sb, seq_id, tmp, &an);
	if (ret) {
		kfree(tmp);
		return ret;
	}
	h = (void *)tmp;
	if (h->enc) {		/* un nodo con codec non equivale a nessun elenco di chunk */
		kfree(tmp);
		return 0;
	}
	fcur_start(&a, seq_refs(tmp), an);
	a.maxd[0] = h->depth - 1;
	fcur_start(&b, refs, n);
	for (;;) {
		ea = fcur_next(sb, &a, &ra);
		if (ea < 0) {
			ret = ea;
			break;
		}
		eb = fcur_next(sb, &b, &rb);
		if (eb < 0) {
			ret = eb;
			break;
		}
		if (ea || eb) {
			*same = ea && eb;
			break;
		}
		if (ra.id != rb.id || ref_len(&ra) != ref_len(&rb))
			break;
	}
	fcur_free(&a);
	fcur_free(&b);
	kfree(tmp);
	return ret;
}

/* Profondita' e lunghezza di un elenco di riferimenti da raccogliere in una sequenza. */
static int seq_measure(struct super_block *sb, const struct hfs_packed_ref *r, u32 n, u8 *depth, u64 *len)
{
	u32 i;
	u8 d = 0;
	u64 sum = 0;

	for (i = 0; i < n; i++) {
		sum += ref_len(&r[i]);
		if (ref_seq(&r[i])) {
			u8 *buf = kmalloc(SEQ_BUF, GFP_NOFS);
			u32 sn;
			int ret;

			if (!buf)
				return -ENOMEM;
			ret = seq_get(sb, le64_to_cpu(r[i].id), buf, &sn);
			if (!ret)
				d = max_t(u8, d, ((struct hfs_seq_item *)buf)->depth);
			kfree(buf);
			if (ret)
				return ret;
		}
	}
	if (d >= HFS_SEQ_MAX_DEPTH || sum >= HFS_SEQ_FLAG)
		return -E2BIG;
	*depth = d + 1;
	*len = sum;
	return 0;
}

static int do_seq_apply(struct super_block *sb, void __user *arg)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_ioc_seq_apply sa;
	struct hfs_seq_op *ops;
	struct hfs_packed_ref *v = NULL;
	struct pfile f = {};
	struct inode *inode;
	u32 nv, k, i, done = 0;
	bool began = false, dirty = false, locked = false, mut = false;
	int ret, soft = 0;

	if (copy_from_user(&sa, arg, sizeof(sa)))
		return -EFAULT;
	if (!sa.nops || sa.nops > HFS_SEQ_OPS_MAX)
		return -EINVAL;
	if (sb_rdonly(sb))
		return -EROFS;
	ops = memdup_user(u64_to_user_ptr(sa.ops), sa.nops * sizeof(*ops));
	if (IS_ERR(ops))
		return PTR_ERR(ops);
	inode = hfs_get_reg(sb, sa.ino);
	if (IS_ERR(inode)) {
		kvfree(ops);
		return PTR_ERR(inode);
	}
	inode_lock(inode);
	ret = -EINVAL;
	if (!S_ISREG(inode->i_mode) || HFS_I(inode)->leaf_type != HFS_LEAF_PACKED)
		goto out;
	ret = -ESTALE;
	if (HFS_I(inode)->gen != sa.expect_gen)
		goto out;
	ret = -EBUSY;
	if (atomic_read(&HFS_I(inode)->opens))
		goto out;
	mutex_lock(&HFS_I(inode)->pack_lock);
	locked = true;
	ret = hfs_begin(sb);
	if (ret)
		goto out;
	began = true;
	ret = pfile_collect(sb, sa.ino, HFS_FILE_EXTENT_ITEM, &f);
	if (ret == -ENOENT)
		ret = -EUCLEAN;
	if (ret)
		goto out;
	/* vettore di lavoro: i riferimenti di primo livello; ogni operazione lo accorcia */
	nv = f.nr;
	v = kvmalloc_array(max_t(u32, nv, 1), sizeof(*v), GFP_NOFS);
	if (!v) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy(v, f.refs, (size_t)nv * sizeof(*v));
	for (k = 0; k < sa.nops; k++) {
		struct hfs_seq_op *op = &ops[k];
		struct hfs_packed_ref nr;
		u64 sid;

		mut = false;
		if (op->count < 2 || (u64)op->start + op->count > nv) {
			ret = -EINVAL;
			goto fail;
		}
		if (!op->seq_id) {
			u8 *buf, depth;
			struct hfs_seq_item *h;
			struct hfs_key key;
			u64 len;

			if (op->count > HFS_SEQ_MAX_REFS) {
				ret = -E2BIG;
				goto fail;
			}
			ret = seq_measure(sb, &v[op->start], op->count, &depth, &len);
			if (ret)
				goto fail;
			buf = kzalloc(SEQ_BUF, GFP_NOFS);
			if (!buf) {
				ret = -ENOMEM;
				goto fail;
			}
			h = (void *)buf;
			h->refs = cpu_to_le32(1);
			h->nrefs = cpu_to_le32(op->count);
			h->len = cpu_to_le64(len);
			h->depth = depth;
			memcpy(seq_refs(buf), &v[op->start], op->count * sizeof(*v));
			ret = seq_new_id(sb, &sid);
			mut = true;
			if (!ret) {
				key = hfs_mkkey(HFS_CHUNK_OBJ, HFS_SEQ_ITEM, sid);
				ret = hfs_item_insert(sb, &key, buf, sizeof(*h) + op->count * sizeof(*v));
			}
			kfree(buf);
			if (ret)
				goto fail;
			sbi->st_seqs++;
			sbi->st_seq_refs++;
			op->out_id = (u32)sid;
			if (sid > U32_MAX) {
				ret = -EOVERFLOW;
				goto fail;
			}
			nr.id = cpu_to_le64(sid);
			nr.len = cpu_to_le32(HFS_SEQ_FLAG | (u32)len);
			/* i figli passano dal file alla sequenza: i conteggi dei chunk non cambiano */
		} else {
			u8 *buf = kmalloc(SEQ_BUF, GFP_NOFS);
			struct hfs_seq_item *h;
			struct hfs_key key;
			bool same;
			u32 sn;

			if (!buf) {
				ret = -ENOMEM;
				goto fail;
			}
			sid = op->seq_id;
			ret = seq_get(sb, sid, buf, &sn);
			if (!ret)
				ret = seq_equal(sb, sid, &v[op->start], op->count, &same);
			if (!ret && !same)
				ret = -EINVAL;
			if (ret) {
				kfree(buf);
				goto fail;
			}
			h = (void *)buf;
			/* un riferimento in piu' alla sequenza prima di rilasciare quelli dei figli (non puo' arrivare a zero) */
			h->refs = cpu_to_le32(le32_to_cpu(h->refs) + 1);
			mut = true;
			key = hfs_mkkey(HFS_CHUNK_OBJ, HFS_SEQ_ITEM, sid);
			ret = hfs_item_replace(sb, &key, buf, sizeof(*h) + sn * sizeof(*v));
			nr.id = cpu_to_le64(sid);
			nr.len = cpu_to_le32(HFS_SEQ_FLAG | (u32)le64_to_cpu(h->len));
			kfree(buf);
			if (ret)
				goto fail;
			sbi->st_seq_refs++;
			for (i = 0; i < op->count && !ret; i++)
				ret = ref_release(sb, &v[op->start + i], HFS_SEQ_MAX_DEPTH);
			if (ret)
				goto fail;
			op->out_id = (u32)sid;
		}
		dirty = true;
		v[op->start] = nr;
		memmove(&v[op->start + 1], &v[op->start + op->count], (size_t)(nv - op->start - op->count) * sizeof(*v));
		nv -= op->count - 1;
		done++;
	}
	goto rewrite;
fail:
	/*
	 * Un'operazione rifiutata prima di toccare l'albero (indici, conteggi, successione diversa) non e' un guasto: si
	 * tengono quelle gia' eseguite (ognuna lascia l'albero coerente) e si riporta l'errore. Dopo una modifica parziale
	 * dell'albero invece il volume passa in sola lettura.
	 */
	if (mut || (ret != -EINVAL && ret != -E2BIG)) {
		hfs_abort(sb, "SEQ_APPLY", ret);
		goto out;
	}
	soft = ret;
rewrite:
	ret = 0;
	if (!dirty)
		goto out;
	/* riscrive gli elementi PACKED del file, ricompattati a HFS_PACKED_MAX_REFS riferimenti ciascuno */
	for (i = 0; i < f.ni && !ret; i++) {
		struct hfs_key kk = hfs_mkkey(sa.ino, HFS_FILE_EXTENT_ITEM, f.offs[i]);

		ret = hfs_item_delete(sb, &kk);
	}
	for (i = 0; i < nv && !ret;) {
		u32 n = min_t(u32, HFS_PACKED_MAX_REFS, nv - i), j;
		u64 len = 0, off = 0;
		u8 *item = kmalloc(sizeof(struct hfs_packed_extent) + HFS_PACKED_MAX_REFS * sizeof(*v), GFP_NOFS);
		struct hfs_packed_extent *pe = (void *)item;
		struct hfs_key kk;

		if (!item) {
			ret = -ENOMEM;
			break;
		}
		for (j = 0; j < i; j++)
			off += ref_len(&v[j]);
		for (j = 0; j < n; j++)
			len += ref_len(&v[i + j]);
		memset(pe, 0, sizeof(*pe));
		pe->kind = HFS_EXT_PACKED;
		pe->nrefs = cpu_to_le32(n);
		pe->len = cpu_to_le64(len);
		memcpy(item + sizeof(*pe), &v[i], n * sizeof(*v));
		kk = hfs_mkkey(sa.ino, HFS_FILE_EXTENT_ITEM, off);
		ret = hfs_item_insert(sb, &kk, item, sizeof(*pe) + n * sizeof(*v));
		kfree(item);
		i += n;
	}
	if (!ret) {
		HFS_SB(sb)->disk.feat_incompat |= cpu_to_le32(HFS_INCOMPAT_SEQ);
		sbi->txn_dirty = true;
	}
	if (ret)
		hfs_abort(sb, "SEQ_APPLY riscrittura", ret);
out:
	if (began)
		hfs_end(sb);
	if (!ret)
		ret = soft;
	if (locked)
		mutex_unlock(&HFS_I(inode)->pack_lock);
	inode_unlock(inode);
	iput(inode);
	pfile_free(&f);
	kvfree(v);
	sa.done = done;
	sa.nrefs_after = nv;
	if (done && (!ret || ret == -EINVAL || ret == -E2BIG)) {
		if (copy_to_user(u64_to_user_ptr(sa.ops), ops, sa.nops * sizeof(*ops)))
			ret = -EFAULT;
	}
	if (copy_to_user(arg, &sa, sizeof(sa)) && !ret)
		ret = -EFAULT;
	kvfree(ops);
	return ret;
}

long hfs_pack_ioctl(struct super_block *sb, unsigned int cmd, void __user *arg)
{
	switch (cmd) {
	case HYPERFS_IOC_FILE_CHUNKS:
		return do_file_chunks(sb, arg);
	case HYPERFS_IOC_FILE_REFS:
		return do_file_refs(sb, arg);
	case HYPERFS_IOC_SEQ_APPLY:
		return do_seq_apply(sb, arg);
	case HYPERFS_IOC_SEQ_READ:
		return do_seq_read(sb, arg);
	case HYPERFS_IOC_PACK:
		return do_pack(sb, arg);
	case HYPERFS_IOC_UNPACK:
		return do_unpack(sb, arg);
	case HYPERFS_IOC_DICT_ADD:
		return do_dict_add(sb, arg);
	case HYPERFS_IOC_DICT_LIST:
		return do_dict_list(sb, arg);
	case HYPERFS_IOC_DICT_READ:
		return do_dict_read(sb, arg);
	case HYPERFS_IOC_DICT_DEL:
		return do_dict_del(sb, arg);
	case HYPERFS_IOC_CHUNK_LIST:
		return do_chunk_list(sb, arg);
	case HYPERFS_IOC_CHUNK_READ:
		return do_chunk_read(sb, arg);
	case HYPERFS_IOC_CHUNK_RECOMP:
		return do_chunk_recomp(sb, arg);
	case HYPERFS_IOC_SEG_LIST:
		return do_seg_list(sb, arg);
	case HYPERFS_IOC_CHUNK_MOVE:
		return do_chunk_move(sb, arg);
	}
	return -ENOTTY;
}

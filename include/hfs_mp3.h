/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * HyperFS: ricompressione senza perdita degli MP3 (MPEG-1 Layer III), nucleo comune a modulo e spazio utente.
 * C senza librerie, senza virgola mobile e senza allocazioni: chi chiama fornisce le aree di lavoro.
 * La stessa funzione hm3_code_* scrive e legge, cosi' i due versi non possono divergere.
 *
 * Contenuto compresso di un blocco: lunghezza originale (le32) + flusso del codificatore aritmetico.
 * Modello: HM3_MODEL_HDR byte di intestazione (di spazio utente, tranne sigla e versione) + i contatori dei contesti,
 * copiati nell'area di lavoro prima di ogni blocco. Contatori in little-endian, come il resto del formato.
 */
#ifndef _HFS_MP3_H
#define _HFS_MP3_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/string.h>
typedef s16 hm3_i16; typedef u8 hm3_u8; typedef u16 hm3_u16; typedef u32 hm3_u32; typedef u64 hm3_u64;
typedef s32 hm3_i32; typedef s64 hm3_i64;
#else
#include <stddef.h>
#include <stdint.h>
#include <string.h>
typedef int16_t hm3_i16; typedef uint8_t hm3_u8; typedef uint16_t hm3_u16; typedef uint32_t hm3_u32; typedef uint64_t hm3_u64;
typedef int32_t hm3_i32; typedef int64_t hm3_i64;
#endif

#include "hfs_mp3_tables.h"

#define HM3_BLOCK		(88u * 1024)	/* byte di file per blocco, al massimo */
#define HM3_HBITS		19
#define HM3_SLOTS		(1u << HM3_HBITS)
#define HM3_NIN			9
#define HM3_MAX_FRAMES		1024u		/* un frame e' almeno 96 byte */
#define HM3_MAX_ITEMS		(2u * HM3_MAX_FRAMES + 2)
#define HM3_MODEL_MAGIC		0x4D334D48u	/* "HM3M" */
#define HM3_MODEL_VERSION	1u
#define HM3_MODEL_HDR		512u

struct hm3_counter { hm3_u16 p, n; };
#define HM3_MODEL_SIZE		(HM3_MODEL_HDR + 2u * HM3_SLOTS * (unsigned)sizeof(struct hm3_counter))

/* campi di un granulo, nell'ordine in cui stanno nel flusso */
enum { HM3_P23, HM3_BV, HM3_GAIN, HM3_SFC, HM3_WSF, HM3_BT, HM3_MIXED, HM3_T0, HM3_T1, HM3_T2,
       HM3_SBG0, HM3_SBG1, HM3_SBG2, HM3_R0, HM3_R1, HM3_PRE, HM3_SCALE, HM3_C1T, HM3_NF };

struct hm3_frame {
	hm3_u8 h[4], crc[2], parsed, nch, sr;
	hm3_u16 len, data_len;
	hm3_u32 mdb, priv, scfsi[2];
	hm3_u16 g[2][2][HM3_NF];
	hm3_u32 out;			/* posizione del frame nel blocco */
};
struct hm3_item { hm3_u32 off, len; hm3_i32 frame; };	/* byte presi come sono (off, len) o un frame */

struct hm3_granule {
	hm3_u8 nsf, sf[39], sfbits[39], sfband[39];
	hm3_i16 x[580];			/* coefficienti quantizzati nell'ordine di Huffman */
	hm3_u16 nquad, nrest;
	hm3_u8 rest[4096];		/* bit avanzati dopo l'ultima quadrupla (uno per byte) */
};

/* Area di lavoro di un blocco (circa 4,6 MiB). */
struct hm3_ws {
	struct hm3_counter ctx[HM3_SLOTS], mctx[HM3_SLOTS];
	hm3_i32 w[4096][HM3_NIN];
	/* codificatore aritmetico */
	int enc, err;
	hm3_u32 lo, hi, x;
	const hm3_u8 *in, *in_end;
	hm3_u8 *out;
	hm3_u32 out_len, out_cap;
	/* storia: granulo precedente dello stesso canale */
	hm3_u16 mag[2][576];
	int gain[2];
	hm3_u8 hsf[2][39], signs[2][576], first_sign[576];
	hm3_u32 last_mdb;
	hm3_u16 lastg[2][HM3_NF];
	/* lavoro del granulo */
	struct hm3_granule q;
	hm3_u16 fmap[576], gmag[576], cur[580], first[576];
	hm3_u8 sign[576];
	/* blocco */
	struct hm3_frame frame[HM3_MAX_FRAMES];
	struct hm3_item item[HM3_MAX_ITEMS];
	hm3_u32 nframes, nitems, total;
	hm3_u8 main[HM3_BLOCK + 8];
};

#define HM3_MIN(a, b)	((a) < (b) ? (a) : (b))
#define HM3_MAX(a, b)	((a) > (b) ? (a) : (b))
static inline int hm3_clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* ------------------------------------------------------------------ bit */
struct hm3_bitr { const hm3_u8 *d; hm3_u32 bits, pos; int over; };
struct hm3_bitw { hm3_u8 *d; hm3_u32 bits, pos; int over; };	/* d gia' azzerata */

static inline unsigned hm3_get1(struct hm3_bitr *r)
{
	unsigned b;

	if (r->pos >= r->bits) { r->over = 1; r->pos++; return 0; }
	b = (r->d[r->pos >> 3] >> (7 - (r->pos & 7))) & 1;
	r->pos++;
	return b;
}
static inline hm3_u32 hm3_get(struct hm3_bitr *r, unsigned n)
{
	hm3_u32 v = 0;

	while (n--)
		v = v << 1 | hm3_get1(r);
	return v;
}
static inline void hm3_put(struct hm3_bitw *w, hm3_u32 v, unsigned n)
{
	while (n--) {
		if (w->pos >= w->bits) { w->over = 1; return; }
		if ((v >> n) & 1)
			w->d[w->pos >> 3] |= (hm3_u8)(0x80 >> (w->pos & 7));
		w->pos++;
	}
}

/* ------------------------------------------------------------------ tabelle */
struct hm3_huff { const struct hm3_hc *t; unsigned side, linbits; };

static inline struct hm3_huff hm3_big(int i)
{
	static const hm3_u8 a[8] = {1, 2, 3, 4, 6, 8, 10, 13}, b[8] = {4, 5, 6, 7, 8, 9, 11, 13};
	struct hm3_huff h = {0, 0, 0};

	switch (i) {
#define HM3_T(n, side_) case n: h.t = htab##n; h.side = side_; break;
	HM3_T(1, 2) HM3_T(2, 3) HM3_T(3, 3) HM3_T(5, 4) HM3_T(6, 4) HM3_T(7, 6) HM3_T(8, 6) HM3_T(9, 6)
	HM3_T(10, 8) HM3_T(11, 8) HM3_T(12, 8) HM3_T(13, 16) HM3_T(15, 16)
#undef HM3_T
	default:
		if (i >= 16 && i < 24) { h.t = htab16; h.side = 16; h.linbits = a[i - 16]; }
		else if (i >= 24 && i < 32) { h.t = htab24; h.side = 16; h.linbits = b[i - 24]; }
	}
	return h;
}
static inline int hm3_max_mag(struct hm3_huff h) { return !h.t ? 0 : h.linbits ? 15 + (1 << h.linbits) - 1 : (int)h.side - 1; }

static const hm3_u16 hm3_sfb_l[3][23] = {
	{0,4,8,12,16,20,24,30,36,44,52,62,74,90,110,134,162,196,238,288,342,418,576},
	{0,4,8,12,16,20,24,30,36,42,50,60,72,88,106,128,156,190,230,276,330,384,576},
	{0,4,8,12,16,20,24,30,36,44,54,66,82,102,126,156,194,240,296,364,448,550,576}};
static const hm3_u16 hm3_sfb_s[3][14] = {
	{0,4,8,12,16,22,30,40,52,66,84,106,136,192},
	{0,4,8,12,16,22,28,38,50,64,80,100,126,192},
	{0,4,8,12,16,22,30,42,58,78,104,138,180,192}};

/* ------------------------------------------------------------------ granulo */
static inline void hm3_sf_add(struct hm3_granule *q, unsigned bits, unsigned band)
{
	q->sfbits[q->nsf] = (hm3_u8)bits;
	q->sfband[q->nsf] = (hm3_u8)band;
	q->nsf++;
}

/* Azzera il granulo e ne calcola la disposizione dei fattori di scala. */
static inline void hm3_sf_layout(const hm3_u16 *g, unsigned scfsi, int gr, struct hm3_granule *q)
{
	static const hm3_u8 s1[16] = {0,0,0,0,3,1,1,1,2,2,2,3,3,3,4,4}, s2[16] = {0,1,2,3,0,1,2,3,1,2,3,1,2,3,2,3};
	static const hm3_u8 gb[5] = {0, 6, 11, 16, 21};
	unsigned a = s1[g[HM3_SFC] & 15], b = s2[g[HM3_SFC] & 15];
	int i, k;

	memset(q, 0, offsetof(struct hm3_granule, rest));
	if (g[HM3_WSF] && g[HM3_BT] == 2) {
		if (g[HM3_MIXED]) {
			for (i = 0; i < 8; i++) hm3_sf_add(q, a, i);
			for (i = 0; i < 9; i++) hm3_sf_add(q, a, 8 + i);
			for (i = 0; i < 18; i++) hm3_sf_add(q, b, 17 + i);
		} else {
			for (i = 0; i < 36; i++) hm3_sf_add(q, i < 18 ? a : b, i);
		}
	} else {
		for (k = 0; k < 4; k++)
			if (!gr || !(scfsi & (8u >> k)))
				for (i = gb[k]; i < gb[k + 1]; i++) hm3_sf_add(q, i < 11 ? a : b, i);
	}
}

/* confini delle tre regioni di big_values, in righe */
static inline void hm3_regions(const hm3_u16 *g, int sr, int *r1, int *r2)
{
	if (g[HM3_WSF]) { *r1 = 36; *r2 = 576; return; }
	*r1 = hm3_sfb_l[sr][HM3_MIN(g[HM3_R0] + 1, 22)];
	*r2 = hm3_sfb_l[sr][HM3_MIN(g[HM3_R0] + g[HM3_R1] + 2, 22)];
}
static inline int hm3_table_at(const hm3_u16 *g, int i, int r1, int r2) { return g[i < r1 ? HM3_T0 : i < r2 ? HM3_T1 : HM3_T2] & 31; }

/* riscrive il granulo e restituisce part2_3_length */
static inline unsigned hm3_enc_granule(struct hm3_bitw *w, const hm3_u16 *g, int sr, const struct hm3_granule *q)
{
	hm3_u32 start = w->pos;
	const struct hm3_hc *qt = g[HM3_C1T] ? htabB : htabA;
	int bv = g[HM3_BV] * 2, r1, r2, i, k, n;

	for (i = 0; i < q->nsf; i++)
		hm3_put(w, q->sf[i], q->sfbits[i]);
	hm3_regions(g, sr, &r1, &r2);
	for (i = 0; i < bv && i < 576; i += 2) {
		struct hm3_huff h = hm3_big(hm3_table_at(g, i, r1, r2));
		unsigned m[2], a, b;

		if (!h.t)
			continue;
		for (k = 0; k < 2; k++)
			m[k] = q->x[i + k] < 0 ? -q->x[i + k] : q->x[i + k];
		a = HM3_MIN(m[0], h.side - 1);
		b = HM3_MIN(m[1], h.side - 1);
		hm3_put(w, h.t[a * h.side + b].code, h.t[a * h.side + b].len);
		for (k = 0; k < 2; k++) {
			if (h.linbits && m[k] >= 15) hm3_put(w, m[k] - 15, h.linbits);
			if (m[k]) hm3_put(w, q->x[i + k] < 0, 1);
		}
	}
	for (n = 0; n < q->nquad && i + 4 <= 576; n++, i += 4) {
		unsigned s = 0;

		for (k = 0; k < 4; k++)
			if (q->x[i + k]) s |= 8u >> k;
		hm3_put(w, qt[s].code, qt[s].len);
		for (k = 0; k < 4; k++)
			if (q->x[i + k]) hm3_put(w, q->x[i + k] < 0, 1);
	}
	for (i = 0; i < q->nrest; i++)
		hm3_put(w, q->rest[i], 1);
	return w->pos - start;
}

/* ------------------------------------------------------------------ intestazione e informazioni di lato */
static inline int hm3_frame_header(const hm3_u8 *h, struct hm3_frame *f)
{
	static const hm3_u16 br_[16] = {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320,0};
	static const hm3_u16 sr_[3] = {44100, 48000, 32000};
	unsigned br, sr, fixed;

	if (h[0] != 0xff || (h[1] & 0xfe) != 0xfa)
		return 0;
	br = h[2] >> 4;
	sr = (h[2] >> 2) & 3;
	if (!br || br == 15 || sr == 3)
		return 0;
	memcpy(f->h, h, 4);
	f->sr = (hm3_u8)sr;
	f->nch = (h[3] >> 6) == 3 ? 1 : 2;
	f->len = (hm3_u16)(144000u * br_[br] / sr_[sr] + ((h[2] >> 1) & 1));
	fixed = 4 + ((h[1] & 1) ? 0 : 2) + (f->nch == 1 ? 17 : 32);
	if (f->len <= fixed)
		return 0;
	f->data_len = (hm3_u16)(f->len - fixed);
	return 1;
}

/* Scorre i campi delle informazioni di lato nell'ordine del flusso: legge (r) oppure scrive (w). */
static inline void hm3_side_fields(struct hm3_frame *f, struct hm3_bitr *r, struct hm3_bitw *w)
{
	int gr, c;

#define HM3_F(x, n) do { if (r) (x) = hm3_get(r, n); else hm3_put(w, x, n); } while (0)
	HM3_F(f->mdb, 9);
	HM3_F(f->priv, f->nch == 1 ? 5 : 3);
	for (c = 0; c < f->nch; c++)
		HM3_F(f->scfsi[c], 4);
	for (gr = 0; gr < 2; gr++)
		for (c = 0; c < f->nch; c++) {
			hm3_u16 *g = f->g[gr][c];

			HM3_F(g[HM3_P23], 12); HM3_F(g[HM3_BV], 9); HM3_F(g[HM3_GAIN], 8); HM3_F(g[HM3_SFC], 4); HM3_F(g[HM3_WSF], 1);
			if (g[HM3_WSF]) {
				HM3_F(g[HM3_BT], 2); HM3_F(g[HM3_MIXED], 1); HM3_F(g[HM3_T0], 5); HM3_F(g[HM3_T1], 5);
				HM3_F(g[HM3_SBG0], 3); HM3_F(g[HM3_SBG1], 3); HM3_F(g[HM3_SBG2], 3);
			} else {
				HM3_F(g[HM3_T0], 5); HM3_F(g[HM3_T1], 5); HM3_F(g[HM3_T2], 5); HM3_F(g[HM3_R0], 4); HM3_F(g[HM3_R1], 3);
			}
			HM3_F(g[HM3_PRE], 1); HM3_F(g[HM3_SCALE], 1); HM3_F(g[HM3_C1T], 1);
		}
#undef HM3_F
}

/* ------------------------------------------------------------------ codificatore aritmetico a contesti */
static inline void hm3_update(struct hm3_counter *c, int bit, int limit)
{
	c->p = (hm3_u16)(c->p + (((bit << 16) - bit - (int)c->p) * 2) / (2 * (int)c->n + 3));
	if (c->n < limit)
		c->n++;
}
static inline hm3_u8 hm3_next(struct hm3_ws *k) { return k->in < k->in_end ? *k->in++ : 0; }
static inline void hm3_emit(struct hm3_ws *k, hm3_u8 b)
{
	if (k->out_len < k->out_cap)
		k->out[k->out_len] = b;
	k->out_len++;
}
static inline int hm3_range(struct hm3_ws *k, int bit, hm3_u32 p1)	/* p1 = probabilita' di 1 su 16 bit */
{
	hm3_u32 mid = k->lo + (hm3_u32)(((hm3_u64)(k->hi - k->lo) * p1) >> 16);

	if (!k->enc) bit = k->x <= mid;
	if (bit) k->hi = mid; else k->lo = mid + 1;
	while (!((k->lo ^ k->hi) & 0xff000000u)) {
		if (k->enc) hm3_emit(k, (hm3_u8)(k->hi >> 24)); else k->x = k->x << 8 | hm3_next(k);
		k->lo <<= 8;
		k->hi = k->hi << 8 | 255;
	}
	return bit;
}
static inline hm3_u32 hm3_slot(hm3_u32 key) { return (key * 0x9E3779B1u) >> (32 - HM3_HBITS); }

/* un bit con un solo contesto */
static inline int hm3_bit(struct hm3_ws *k, int b, hm3_u32 key, int limit)
{
	struct hm3_counter *c = &k->ctx[hm3_slot(key)];

	b = hm3_range(k, b, hm3_clamp(c->p, 32, 65503));
	hm3_update(c, b, limit);
	return b;
}
static inline hm3_u32 hm3_bits(struct hm3_ws *k, hm3_u32 v, unsigned n, hm3_u32 key)	/* albero binario di n bit */
{
	hm3_u32 node = 1;
	unsigned i;

	for (i = n; i--;)
		node = node << 1 | (hm3_u32)hm3_bit(k, (int)((v >> i) & 1), key * 0x2000u + node + (n << 27), 30);
	return node - (1u << n);
}
static inline hm3_u32 hm3_number(struct hm3_ws *k, hm3_u32 v, hm3_u32 key)	/* intero (Elias gamma) */
{
	unsigned n = 0, c = 0, i;
	hm3_u32 x = 1;

	if (k->enc)
		while (((hm3_u64)v + 1) >> (n + 1)) n++;
	while (c < 32 && hm3_bit(k, (int)(c < n), key * 64 + c, 60)) c++;
	if (c >= 32) { k->err = 1; return 0; }
	for (i = c; i--;)
		x = x << 1 | (hm3_u32)hm3_bit(k, (int)((((hm3_u64)v + 1) >> i) & 1), key * 64 + 33 + (i > 8 ? 8 : i), 60);
	return x - 1;
}
/* un bit con HM3_NIN - 1 contesti mescolati da una rete logistica */
static inline int hm3_mixed(struct hm3_ws *k, int b, const hm3_u32 *keys, hm3_u32 set)
{
	int s[HM3_NIN], i, st, p, err;
	struct hm3_counter *c[HM3_NIN - 1];
	hm3_i32 *wt = k->w[set & 4095];
	hm3_i64 dot = 0;

	for (i = 0; i < HM3_NIN - 1; i++) {
		c[i] = &k->mctx[hm3_slot(keys[i] * 16 + (hm3_u32)i)];
		s[i] = hm3_st[c[i]->p >> 4];
	}
	s[HM3_NIN - 1] = 256;
	for (i = 0; i < HM3_NIN; i++)
		dot += (hm3_i64)wt[i] * s[i];
	dot >>= 16;
	st = dot < -2047 ? -2047 : dot > 2047 ? 2047 : (int)dot;
	p = hm3_sq[st + 2048];
	b = hm3_range(k, b, hm3_clamp(p << 4, 32, 65503));
	err = (b << 12) - p;
	for (i = 0; i < HM3_NIN; i++)
		wt[i] = hm3_clamp(wt[i] + ((s[i] * err) >> 13), -(1 << 20), 1 << 20);
	for (i = 0; i < HM3_NIN - 1; i++)
		hm3_update(c[i], b, 127);
	return b;
}

/* ------------------------------------------------------------------ coefficienti */
static inline int hm3_qmag(int v)		/* quantizzazione di una somma di grandezze */
{
	static const hm3_u8 t[13] = {0, 1, 2, 3, 4, 5, 5, 6, 6, 7, 7, 8, 8};

	return v < 13 ? t[v] : v < 17 ? 9 : v < 23 ? 10 : v < 31 ? 11 : v < 47 ? 12 : v < 71 ? 13 : v < 135 ? 14 : 15;
}

static inline void hm3_freq_map(const hm3_u16 *g, int sr, hm3_u16 *f)
{
	int i, b, win, j;

	for (i = 0; i < 576; i++)
		f[i] = (hm3_u16)i;
	if (!(g[HM3_WSF] && g[HM3_BT] == 2))
		return;
	i = g[HM3_MIXED] ? 36 : 0;
	for (b = g[HM3_MIXED] ? 3 : 0; b < 13; b++) {
		int s = hm3_sfb_s[sr][b], n = hm3_sfb_s[sr][b + 1] - s;

		for (win = 0; win < 3; win++)
			for (j = 0; j < n && i < 576; j++, i++)
				f[i] = (hm3_u16)(3 * (s + j) + win);
	}
}

/* una grandezza: unario fino a 15, poi Elias gamma per l'eccedenza; max viene dalla tabella in uso */
struct hm3_magctx { int i, a1, a2, p0, p1, p2, o, o1, band, kind, maxc; };

static inline int hm3_code_mag(struct hm3_ws *k, int m, int max, const struct hm3_magctx *c)
{
	const hm3_u32 near = hm3_qmag(c->a1 + c->a2);
	const hm3_u32 prev = hm3_qmag((c->p0 + 2 * c->p1 + c->p2 + 2) / 4);
	const hm3_u32 both = hm3_qmag((2 * c->a1 + c->a2 + 2 * c->p1 + c->p2 + 2 * c->o + c->o1 + 4) / 5);
	int cap = HM3_MIN(max, 15), v = 0, n;

	for (n = 0; n < cap; n++) {
		hm3_u32 u = (hm3_u32)n;
		hm3_u32 keys[HM3_NIN - 1] = {
			u + 16 * ((hm3_u32)c->i + 576u * (hm3_u32)c->kind),
			u + 16 * ((hm3_u32)HM3_MIN(c->a1, 17) + 18u * (hm3_u32)HM3_MIN(c->a2, 17) + 324u * (hm3_u32)c->maxc),
			u + 16 * (near + 16u * prev + 256u * (hm3_u32)c->band),
			u + 16 * ((hm3_u32)HM3_MIN(c->p1, 17) + 18u * (hm3_u32)HM3_MIN(c->p2, 17) + 324u * (hm3_u32)HM3_MIN(c->a1, 17)),
			u + 16 * ((hm3_u32)HM3_MIN(c->o, 17) + 18u * (hm3_u32)HM3_MIN(c->a1, 17) + 324u * (hm3_u32)HM3_MIN(c->o1, 8)),
			u + 16 * (both + 16u * (hm3_u32)c->maxc + 256u * (hm3_u32)(c->i / 6)),
			u + 16 * ((hm3_u32)HM3_MIN(c->a1, 3) + 4u * (hm3_u32)HM3_MIN(c->a2, 3) + 16u * (hm3_u32)HM3_MIN(c->p0, 3) +
				  64u * (hm3_u32)HM3_MIN(c->p1, 3) + 256u * (hm3_u32)HM3_MIN(c->p2, 3) + 1024u * (hm3_u32)HM3_MIN(c->o, 3)),
			u + 16 * (near + 16u * (hm3_u32)hm3_qmag(c->o + c->o1) + 256u * prev + 4096u * (hm3_u32)c->kind)};

		if (!hm3_mixed(k, m > n, keys, u + 16 * both + 256 * (hm3_u32)HM3_MIN(c->maxc, 15)))
			return n;
		v = n + 1;
	}
	if (v < max && v == 15)
		v = 15 + (int)hm3_number(k, (hm3_u32)(m - 15), 0x300u + both);
	return HM3_MIN(v, max);
}

struct hm3_gstate { int i, a1, a2, shortb, dg_scale, c, has_other; };

/* la grandezza e il segno del coefficiente st->i */
static inline void hm3_one(struct hm3_ws *k, struct hm3_gstate *st, int max, const hm3_u16 *other)
{
	struct hm3_granule *q = &k->q;
	const int i = st->i, c = st->c, fr = k->fmap[i], step = st->shortb ? 3 : 1;
	struct hm3_magctx m;
	int v, x, p[3], n;

	for (n = 0; n < 3; n++) {
		x = fr + (n - 1) * step;
		p[n] = x < 0 || x > 575 ? 0 : HM3_MIN(8191, (k->mag[c][x] * st->dg_scale + 128) >> 8);
	}
	m.i = i; m.a1 = st->a1; m.a2 = st->a2; m.p0 = p[0]; m.p1 = p[1]; m.p2 = p[2];
	m.o = other ? other[fr] : 0;
	m.o1 = other && fr + step < 576 ? other[fr + step] : 0;
	m.band = i / 18;
	m.kind = (st->shortb ? 2 : 0) + (other ? 1 : 0);
	m.maxc = max > 15 ? 8 + HM3_MIN(7, (max - 15) >> 6) : max == 15 ? 7 : max;
	v = hm3_code_mag(k, k->enc ? (q->x[i] < 0 ? -q->x[i] : q->x[i]) : 0, max, &m);
	if (v) {		/* il segno: stessa riga nel canale 0 e nei due granuli precedenti */
		const hm3_u32 key = (c ? k->first_sign[fr] : 3u) + 4u * k->signs[c][fr];
		int neg = hm3_bit(k, q->x[i] < 0, 0x1000000u + key, 127);

		k->sign[fr] = (hm3_u8)(1 + neg);
		q->x[i] = (hm3_i16)(neg ? -v : v);
	} else {
		q->x[i] = 0;
	}
	k->cur[i] = (hm3_u16)v;
	k->gmag[fr] = (hm3_u16)v;
	st->a2 = st->a1;
	st->a1 = v;
	st->i++;
}

/* In lettura k->q esce riempito; in scrittura deve contenere il granulo. */
static inline void hm3_code_granule(struct hm3_ws *k, const hm3_u16 *g, unsigned scfsi, int gr, int c, int sr, const hm3_u16 *other)
{
	/* il passo di quantizzazione sposta le grandezze attese di 2^(-3/16) per unita' di global_gain */
	static const hm3_u16 scale[33] = {2048,1798,1579,1387,1218,1070,939,825,724,636,558,490,431,378,332,292,256,225,197,173,
					  152,134,117,103,91,79,70,61,54,47,41,36,32};
	struct hm3_granule *q = &k->q;
	struct hm3_gstate st;
	int i, r1, r2, bv, n;
	hm3_u32 nr;

	if (!k->enc)
		hm3_sf_layout(g, scfsi, gr, q);
	for (i = 0; i < q->nsf; i++) {
		unsigned b = q->sfband[i];

		if (q->sfbits[i])
			q->sf[i] = (hm3_u8)hm3_bits(k, q->sf[i], q->sfbits[i], 0x1000u + 39u * ((hm3_u32)k->hsf[c][b] + 16u * (i ? q->sf[i - 1] : 16u)) + b);
		k->hsf[c][b] = q->sf[i];
	}
	hm3_freq_map(g, sr, k->fmap);
	st.shortb = g[HM3_WSF] && g[HM3_BT] == 2;
	st.dg_scale = scale[hm3_clamp((int)g[HM3_GAIN] - k->gain[c], -16, 16) + 16];	/* 256 = stesso guadagno */
	st.i = st.a1 = st.a2 = 0;
	st.c = c;
	hm3_regions(g, sr, &r1, &r2);
	bv = g[HM3_BV] * 2;
	if (bv > 576) { k->err = 1; return; }
	memset(k->gmag, 0, sizeof(k->gmag));
	memset(k->cur, 0, sizeof(k->cur));
	memset(k->sign, 0, sizeof(k->sign));

	while (st.i < bv) {
		int max = hm3_max_mag(hm3_big(hm3_table_at(g, st.i, r1, r2)));

		if (!max) { q->x[st.i] = 0; st.a2 = st.a1; st.a1 = 0; st.i++; continue; }
		hm3_one(k, &st, max, other);
	}
	/* numero di quadruple e bit avanzati: rari quelli avanzati */
	q->nquad = (hm3_u16)hm3_bits(k, q->nquad, 8, 0x2000u + (hm3_u32)(g[HM3_BV] / 16) * 4 + g[HM3_C1T]);
	if (bv + 4 * q->nquad > 576) { k->err = 1; return; }
	for (n = 0; n < 4 * q->nquad; n++)
		hm3_one(k, &st, 1, other);
	nr = hm3_number(k, q->nrest, 0x400u);
	if (nr > 4096) { k->err = 1; return; }
	q->nrest = (hm3_u16)nr;
	for (i = 0; i < (int)nr; i++)
		q->rest[i] = (hm3_u8)hm3_bit(k, q->rest[i], 0x500u, 60);

	for (i = 0; i < 576; i++)
		k->signs[c][i] = (hm3_u8)((k->signs[c][i] * 3 + k->sign[i]) % 9);
	if (!c)
		memcpy(k->first_sign, k->sign, sizeof(k->sign));
	memcpy(k->mag[c], k->gmag, sizeof(k->gmag));
	k->gain[c] = g[HM3_GAIN];
}

/* ------------------------------------------------------------------ informazioni di lato */
/* un campo nel contesto di cio' che lo predice */
static inline hm3_u32 hm3_field(struct hm3_ws *k, hm3_u32 v, unsigned n, hm3_u32 id, hm3_u32 a, hm3_u32 b)
{
	hm3_u32 key = ((((id * 0x01000193u) ^ a) * 0x01000193u) ^ b) * 0x9E3779B1u;

	return hm3_bits(k, v, n, key >> 13);
}

static inline void hm3_code_side(struct hm3_ws *k, struct hm3_frame *f)
{
	int gr, c;

	f->mdb = hm3_field(k, f->mdb, 9, 1, k->last_mdb >> 4, 0);
	k->last_mdb = f->mdb;
	f->priv = hm3_field(k, f->priv, f->nch == 1 ? 5 : 3, 2, 0, 0);
	for (c = 0; c < f->nch; c++)
		f->scfsi[c] = hm3_field(k, f->scfsi[c], 4, 3, c ? f->scfsi[0] : 16, 0);
	for (gr = 0; gr < 2; gr++)
		for (c = 0; c < f->nch; c++) {
			hm3_u16 *g = f->g[gr][c];
			const hm3_u16 *p = k->lastg[c], *o = c ? f->g[gr][0] : 0;
			hm3_u32 ref, d, ad;

#define HM3_V(i, n, a, b) (g[i] = (hm3_u16)hm3_field(k, g[i], n, 16u + (hm3_u32)(i) + 32u * (hm3_u32)c, a, b))
#define HM3_LIKE(i, n) HM3_V(i, n, p[i], o ? o[i] : 0x10000u)
			if (!f->parsed)	/* part2_3_length di un frame interpretato si ricava dai dati: non si scrive */
				HM3_V(HM3_P23, 12, 0, 0);
			HM3_LIKE(HM3_WSF, 1);
			if (g[HM3_WSF]) { HM3_LIKE(HM3_BT, 2); HM3_LIKE(HM3_MIXED, 1); }
			HM3_V(HM3_BV, 9, p[HM3_BV] >> 3, o ? o[HM3_BV] >> 2 : 0x10000u);
			/* il guadagno come differenza dal granulo precedente, guidata da quella dell'altro canale */
			ref = o ? o[HM3_GAIN] : p[HM3_GAIN];
			ad = 0;
			if (o)
				ad = o[HM3_GAIN] > p[HM3_GAIN] ? o[HM3_GAIN] - p[HM3_GAIN] : p[HM3_GAIN] - o[HM3_GAIN];
			d = hm3_field(k, (g[HM3_GAIN] - ref) & 255, 8, 64u + (hm3_u32)c, o ? HM3_MIN(16u, ad) : (hm3_u32)gr, 0);
			g[HM3_GAIN] = (hm3_u16)((ref + d) & 255);
			HM3_LIKE(HM3_SFC, 4);
			HM3_V(HM3_T0, 5, o ? o[HM3_T0] : p[HM3_T0], g[HM3_BV] >> 5);
			HM3_V(HM3_T1, 5, g[HM3_T0], o ? o[HM3_T1] : p[HM3_T1]);
			if (g[HM3_WSF]) {
				HM3_LIKE(HM3_SBG0, 3); HM3_LIKE(HM3_SBG1, 3); HM3_LIKE(HM3_SBG2, 3);
			} else {
				HM3_V(HM3_T2, 5, g[HM3_T1], o ? o[HM3_T2] : p[HM3_T2]);
				HM3_LIKE(HM3_R0, 4);
				HM3_V(HM3_R1, 3, g[HM3_R0], o ? o[HM3_R1] : p[HM3_R1]);
			}
			HM3_LIKE(HM3_PRE, 1); HM3_LIKE(HM3_SCALE, 1); HM3_LIKE(HM3_C1T, 1);
			memcpy(k->lastg[c], g, sizeof(k->lastg[c]));
#undef HM3_V
#undef HM3_LIKE
		}
}

/* ------------------------------------------------------------------ inizio di un blocco */
/* model: HM3_MODEL_SIZE byte, o 0. Azzera tutto lo stato adattivo. */
static inline void hm3_reset(struct hm3_ws *k, const hm3_u8 *model, int enc)
{
	int i, j;

	if (model) {
		memcpy(k->ctx, model + HM3_MODEL_HDR, sizeof(k->ctx));
		memcpy(k->mctx, model + HM3_MODEL_HDR + sizeof(k->ctx), sizeof(k->mctx));
	} else {
		for (i = 0; i < (int)HM3_SLOTS; i++) {
			k->ctx[i].p = k->mctx[i].p = 32768;
			k->ctx[i].n = k->mctx[i].n = 0;
		}
	}
	for (i = 0; i < 4096; i++)
		for (j = 0; j < HM3_NIN; j++)
			k->w[i][j] = 1 << 13;
	k->enc = enc;
	k->err = 0;
	k->lo = 0;
	k->hi = 0xffffffffu;
	k->x = 0;
	k->out_len = 0;
	memset(k->mag, 0, sizeof(k->mag));
	memset(k->gain, 0, sizeof(k->gain));
	memset(k->hsf, 0, sizeof(k->hsf));
	memset(k->signs, 0, sizeof(k->signs));
	memset(k->first_sign, 0, sizeof(k->first_sign));
	memset(k->lastg, 0, sizeof(k->lastg));
	k->last_mdb = 0;
	memset(&k->q, 0, sizeof(k->q));
}

/*
 * Il blocco intero. In scrittura: item[], frame[], main[] vengono dall'analisi (spazio utente) e src e' il blocco
 * originale. In lettura: scrive dst (dst_len byte). Errori in k->err.
 */
static inline int hm3_dec_granule(struct hm3_bitr *r, const hm3_u16 *g, unsigned scfsi, int gr, int sr, struct hm3_granule *q);

static inline void hm3_gap(struct hm3_ws *k, hm3_u32 *cursor, hm3_u32 to, hm3_u32 *hist)	/* bit presi come sono */
{
	for (; *cursor < to; (*cursor)++) {
		hm3_u32 cur = *cursor;
		int b = k->enc ? (k->main[cur >> 3] >> (7 - (cur & 7))) & 1 : 0;

		b = hm3_bit(k, b, 0x80000u + (*hist & 0xffff), 127);
		*hist = *hist << 1 | (hm3_u32)b;
		if (!k->enc && b)
			k->main[cur >> 3] |= (hm3_u8)(0x80 >> (cur & 7));
	}
}

static inline void hm3_code_block(struct hm3_ws *k, const hm3_u8 *src, hm3_u8 *dst, hm3_u32 dst_len)
{
	hm3_u32 nitems, n, lit_prev = 0, total = 0, off = 0, cursor = 0, gap_hist = 0, pos = 0, fi, nframes = 0;
	int i, gr, c;

	nitems = hm3_number(k, k->nitems, 0x600u);
	if (nitems > HM3_MAX_ITEMS) { k->err = 1; return; }
	/* 1. struttura: byte presi come sono, intestazioni, informazioni di lato */
	for (n = 0; n < nitems && !k->err; n++) {
		struct hm3_item *it = &k->item[n];

		if (hm3_bit(k, k->enc && it->frame >= 0, 0x700u, 60)) {
			struct hm3_frame *f;

			if (nframes >= HM3_MAX_FRAMES) { k->err = 1; return; }
			f = &k->frame[nframes++];
			if (!k->enc)
				memset(f, 0, sizeof(*f));
			for (i = 0; i < 4; i++)
				f->h[i] = (hm3_u8)hm3_bits(k, f->h[i], 8, 0x800u + (hm3_u32)i);
			if (!k->enc) {
				hm3_u8 h[4];

				memcpy(h, f->h, 4);
				if (!hm3_frame_header(h, f) || f->len > dst_len - pos) { k->err = 1; return; }
				f->out = pos;
				pos += f->len;
			}
			if (!(f->h[1] & 1))
				for (i = 0; i < 2; i++)
					f->crc[i] = (hm3_u8)hm3_bits(k, f->crc[i], 8, 0x804u);
			f->parsed = (hm3_u8)hm3_bit(k, f->parsed, 0x900u, 60);
			hm3_code_side(k, f);
			total += f->data_len;
			if (total > HM3_BLOCK) { k->err = 1; return; }
		} else {
			hm3_u32 len = hm3_number(k, k->enc ? it->len : 0, 0xa00u), j;

			if (!len || len > HM3_BLOCK || (!k->enc && len > dst_len - pos)) { k->err = 1; return; }
			for (j = 0; j < len; j++) {
				hm3_u32 b = hm3_bits(k, k->enc ? src[it->off + j] : 0, 8, 0x40000u + lit_prev);

				if (!k->enc)
					dst[pos + j] = (hm3_u8)b;
				lit_prev = b;
			}
			if (!k->enc)
				pos += len;
		}
	}
	if (k->err || (!k->enc && pos != dst_len)) { k->err = 1; return; }
	/* 2. dati principali: spazi fra i frame interpretati e granuli */
	if (!k->enc)
		memset(k->main, 0, sizeof(k->main));
	for (fi = 0; fi < nframes && !k->err; fi++) {
		struct hm3_frame *f = &k->frame[fi];
		int fits = off >= f->mdb;
		hm3_u32 start = off * 8 - f->mdb * 8;

		off += f->data_len;
		if (!f->parsed)
			continue;
		if (!fits || start < cursor) { k->err = 1; return; }
		hm3_gap(k, &cursor, start, &gap_hist);
		for (gr = 0; gr < 2; gr++)
			for (c = 0; c < f->nch; c++) {
				hm3_u16 *g = f->g[gr][c];

				if (k->enc) {
					struct hm3_bitr r = {k->main, total * 8, cursor, 0};

					if (!hm3_dec_granule(&r, g, f->scfsi[c], gr, f->sr, &k->q)) { k->err = 1; return; }
				}
				hm3_code_granule(k, g, f->scfsi[c], gr, c, f->sr, c ? k->first : 0);
				if (k->err)
					return;
				if (!c)
					memcpy(k->first, k->mag[0], sizeof(k->first));
				if (k->enc) {
					cursor += g[HM3_P23];
				} else {
					struct hm3_bitw w = {k->main, total * 8, cursor, 0};
					unsigned len = hm3_enc_granule(&w, g, f->sr, &k->q);

					if (w.over || len > 4095) { k->err = 1; return; }
					g[HM3_P23] = (hm3_u16)len;
					cursor = w.pos;
				}
			}
	}
	if (k->err)
		return;
	hm3_gap(k, &cursor, total * 8, &gap_hist);
	k->nframes = nframes;
	k->total = total;
}

/* lettura: rimette insieme intestazioni, informazioni di lato e dati principali */
static inline void hm3_assemble(struct hm3_ws *k, hm3_u8 *dst)
{
	hm3_u32 i, off = 0;

	for (i = 0; i < k->nframes; i++) {
		struct hm3_frame *f = &k->frame[i];
		hm3_u8 *p = dst + f->out;
		struct hm3_bitw w;
		unsigned sl = f->nch == 1 ? 17 : 32;

		memcpy(p, f->h, 4);
		p += 4;
		if (!(f->h[1] & 1)) {
			memcpy(p, f->crc, 2);
			p += 2;
		}
		memset(p, 0, sl);
		w.d = p; w.bits = sl * 8; w.pos = 0; w.over = 0;
		hm3_side_fields(f, 0, &w);
		memcpy(p + sl, k->main + off, f->data_len);
		off += f->data_len;
	}
}

/*
 * Lunghezza originale dichiarata da un contenuto compresso; 0 se non e' plausibile.
 */
static inline hm3_u32 hm3_orig_len(const hm3_u8 *in, hm3_u32 n)
{
	hm3_u32 len;

	if (n < 5)
		return 0;
	len = (hm3_u32)in[0] | (hm3_u32)in[1] << 8 | (hm3_u32)in[2] << 16 | (hm3_u32)in[3] << 24;
	return len && len <= HM3_BLOCK ? len : 0;
}

/* Ricostruisce il blocco: dst_len deve essere hm3_orig_len(in, n). 0 = riuscito. */
static inline int hm3_decode(struct hm3_ws *k, const hm3_u8 *model, const hm3_u8 *in, hm3_u32 n, hm3_u8 *dst, hm3_u32 dst_len)
{
	int i;

	if (hm3_orig_len(in, n) != dst_len || !dst_len)
		return -1;
	hm3_reset(k, model, 0);
	k->in = in + 4;
	k->in_end = in + n;
	for (i = 0; i < 4; i++)
		k->x = k->x << 8 | hm3_next(k);
	k->nitems = 0;
	hm3_code_block(k, 0, dst, dst_len);
	if (k->err)
		return -1;
	hm3_assemble(k, dst);
	return 0;
}

/*
 * Legge un granulo da r. Restituisce 0 se usa qualcosa che non si sa riscrivere. Serve all'analisi e alla scrittura
 * (spazio utente); nel modulo non viene mai chiamata (k->enc e' sempre 0).
 */
static inline unsigned hm3_huff_dec(struct hm3_bitr *r, const struct hm3_hc *t, unsigned n)
{
	hm3_u32 peek = 0, pos = r->pos;
	unsigned i, v;

	for (i = 0; i < 19; i++)		/* il codice piu' lungo; il codice e' a prefisso: una sola voce combacia */
		peek = peek << 1 | (pos + i < r->bits ? (r->d[(pos + i) >> 3] >> (7 - ((pos + i) & 7))) & 1u : 0u);
	for (v = 0; v < n; v++)
		if (peek >> (19 - t[v].len) == t[v].code) {
			for (i = 0; i < t[v].len; i++)
				hm3_get1(r);
			return v;
		}
	r->over = 1;
	return 0;
}

static inline int hm3_dec_granule(struct hm3_bitr *r, const hm3_u16 *g, unsigned scfsi, int gr, int sr, struct hm3_granule *q)
{
	hm3_u32 end = r->pos + g[HM3_P23];
	const struct hm3_hc *qt = g[HM3_C1T] ? htabB : htabA;
	int bv = g[HM3_BV] * 2, r1, r2, i, k;

	hm3_sf_layout(g, scfsi, gr, q);
	for (i = 0; i < q->nsf; i++)
		q->sf[i] = (hm3_u8)hm3_get(r, q->sfbits[i]);
	if (bv > 576 || r->pos > end)
		return 0;
	hm3_regions(g, sr, &r1, &r2);
	for (i = 0; i < bv; i += 2) {
		int t = hm3_table_at(g, i, r1, r2), v[2];
		struct hm3_huff h;
		unsigned s;

		if (t == 4 || t == 14)
			return 0;
		h = hm3_big(t);
		if (!h.t)
			continue;
		s = hm3_huff_dec(r, h.t, h.side * h.side);
		v[0] = (int)(s / h.side);
		v[1] = (int)(s % h.side);
		for (k = 0; k < 2; k++) {
			int m = v[k];

			if (m == 15 && h.linbits) m += (int)hm3_get(r, h.linbits);
			if (m && hm3_get1(r)) m = -m;
			q->x[i + k] = (hm3_i16)m;
		}
		if (r->pos > end)
			return 0;
	}
	while (r->pos < end && i + 4 <= 576) {
		hm3_u32 before = r->pos;
		unsigned s = hm3_huff_dec(r, qt, 16);
		hm3_i16 v[4] = {0, 0, 0, 0};

		for (k = 0; k < 4; k++)
			if (s & (8u >> k)) v[k] = hm3_get1(r) ? -1 : 1;
		if (r->pos > end) { r->pos = before; break; }	/* quadrupla a cavallo: resta come bit avanzati */
		memcpy(q->x + i, v, sizeof(v));
		i += 4;
		q->nquad++;
	}
	while (r->pos < end && q->nrest < 4096)
		q->rest[q->nrest++] = (hm3_u8)hm3_get1(r);
	return !r->over;
}

#endif

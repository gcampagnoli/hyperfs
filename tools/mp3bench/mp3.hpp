// Lettore e riscrittore di MPEG-1 Layer III, quanto basta per ricodificare i coefficienti
// e ricostruire i bit originali. Tutto ciò che non si interpreta resta com'è.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>
#include "tables.hpp"

using Bytes = std::vector<uint8_t>;

struct BitR {                                   // oltre la fine legge zeri e lo segnala
    const uint8_t* d; size_t bits, pos = 0; bool over = false;
    unsigned get1() { if (pos >= bits) { over = true; pos++; return 0; } unsigned b = (d[pos >> 3] >> (7 - (pos & 7))) & 1; pos++; return b; }
    uint32_t get(unsigned n) { uint32_t v = 0; while (n--) v = v << 1 | get1(); return v; }
};
struct BitW {
    Bytes& d; size_t pos;                       // d è già della misura giusta e azzerata
    void put(uint32_t v, unsigned n) {
        while (n--) { if (pos >= d.size() * 8) throw std::runtime_error("oltre il buffer"); if ((v >> n) & 1) d[pos >> 3] |= uint8_t(0x80 >> (pos & 7)); pos++; }
    }
};

// ---------------------------------------------------------------- tabelle derivate
struct Huff {
    const HC* t = nullptr; unsigned side = 0, linbits = 0; std::vector<int16_t> tree;   // nodo: due figli; <0 = foglia
    void build(const HC* tab, unsigned n, unsigned s, unsigned lb) {
        t = tab; side = s; linbits = lb; tree.assign(2, 0);
        for (unsigned v = 0; v < n; v++) {
            size_t node = 0;
            for (int i = tab[v].len - 1; i >= 0; i--) {
                size_t slot = node + ((tab[v].code >> i) & 1);
                if (i == 0) tree[slot] = int16_t(-1 - int(v));
                else { if (!tree[slot]) { tree[slot] = int16_t(tree.size()); tree.resize(tree.size() + 2, 0); } node = size_t(tree[slot]); }
            }
        }
    }
    unsigned dec(BitR& r) const { int n = 0; do n = tree[size_t(n) + r.get1()]; while (n > 0); return unsigned(-1 - n); }
    unsigned max_mag() const { return !t ? 0 : linbits ? 15 + (1u << linbits) - 1 : side - 1; }
};

struct Tables {
    Huff big[32], quad[2];
    Tables() {
        auto set = [&](int i, const HC* t, unsigned side, unsigned lb) { big[i].build(t, side * side, side, lb); };
        set(1, htab1, 2, 0); set(2, htab2, 3, 0); set(3, htab3, 3, 0); set(5, htab5, 4, 0); set(6, htab6, 4, 0);
        set(7, htab7, 6, 0); set(8, htab8, 6, 0); set(9, htab9, 6, 0); set(10, htab10, 8, 0); set(11, htab11, 8, 0);
        set(12, htab12, 8, 0); set(13, htab13, 16, 0); set(15, htab15, 16, 0);
        const unsigned a[8] = {1, 2, 3, 4, 6, 8, 10, 13}, b[8] = {4, 5, 6, 7, 8, 9, 11, 13};
        for (int i = 0; i < 8; i++) { set(16 + i, htab16, 16, a[i]); set(24 + i, htab24, 16, b[i]); }
        quad[0].build(htabA, 16, 4, 0); quad[1].build(htabB, 16, 4, 0);
    }
};
static const Tables& tables() { static const Tables t; return t; }

static const int SFB_L[3][23] = {
    {0,4,8,12,16,20,24,30,36,44,52,62,74,90,110,134,162,196,238,288,342,418,576},
    {0,4,8,12,16,20,24,30,36,42,50,60,72,88,106,128,156,190,230,276,330,384,576},
    {0,4,8,12,16,20,24,30,36,44,54,66,82,102,126,156,194,240,296,364,448,550,576}};
static const int SFB_S[3][14] = {
    {0,4,8,12,16,22,30,40,52,66,84,106,136,192},
    {0,4,8,12,16,22,28,38,50,64,80,100,126,192},
    {0,4,8,12,16,22,30,42,58,78,104,138,180,192}};

// ---------------------------------------------------------------- informazioni di lato
// campi di un granulo, nell'ordine in cui stanno nel flusso
enum { P23, BV, GAIN, SFC, WSF, BT, MIXED, T0, T1, T2, SBG0, SBG1, SBG2, R0, R1, PRE, SCALE, C1T, NF };

struct Side {
    unsigned mdb = 0, priv = 0, scfsi[2] = {0, 0}; uint16_t g[2][2][NF] = {};
};
template <class F> static void side_fields(Side& s, int nch, F&& f) {     // f(valore, bit)
    auto v = [&](uint16_t& x, unsigned n) { x = uint16_t(f(x, n)); };
    s.mdb = f(s.mdb, 9); s.priv = f(s.priv, nch == 1 ? 5 : 3);
    for (int c = 0; c < nch; c++) s.scfsi[c] = f(s.scfsi[c], 4);
    for (int gr = 0; gr < 2; gr++) for (int c = 0; c < nch; c++) {
        uint16_t* g = s.g[gr][c];
        v(g[P23], 12); v(g[BV], 9); v(g[GAIN], 8); v(g[SFC], 4); v(g[WSF], 1);
        if (g[WSF]) { v(g[BT], 2); v(g[MIXED], 1); v(g[T0], 5); v(g[T1], 5); v(g[SBG0], 3); v(g[SBG1], 3); v(g[SBG2], 3); }
        else { v(g[T0], 5); v(g[T1], 5); v(g[T2], 5); v(g[R0], 4); v(g[R1], 3); }
        v(g[PRE], 1); v(g[SCALE], 1); v(g[C1T], 1);
    }
}

// ---------------------------------------------------------------- granulo
struct Granule {
    uint8_t nsf = 0, sf[39] = {}, sfbits[39] = {}, sfband[39] = {};
    int16_t x[580] = {};                     // coefficienti quantizzati nell'ordine di Huffman
    uint16_t nquad = 0; Bytes rest;          // bit del granulo avanzati dopo l'ultima quadrupla (uno per byte)
};

static void sf_layout(const uint16_t* g, unsigned scfsi, int gr, Granule& q) {
    static const uint8_t S1[16] = {0,0,0,0,3,1,1,1,2,2,2,3,3,3,4,4}, S2[16] = {0,1,2,3,0,1,2,3,1,2,3,1,2,3,2,3};
    unsigned a = S1[g[SFC]], b = S2[g[SFC]]; q.nsf = 0;
    auto add = [&](unsigned bits, unsigned band) { q.sfbits[q.nsf] = uint8_t(bits); q.sfband[q.nsf] = uint8_t(band); q.nsf++; };
    if (g[WSF] && g[BT] == 2) {
        if (g[MIXED]) { for (int i = 0; i < 8; i++) add(a, i); for (int i = 0; i < 9; i++) add(a, 8 + i); for (int i = 0; i < 18; i++) add(b, 17 + i); }
        else for (int i = 0; i < 36; i++) add(i < 18 ? a : b, i);
    } else {
        static const int G[5] = {0, 6, 11, 16, 21};
        for (int k = 0; k < 4; k++) if (!gr || !(scfsi & (8u >> k))) for (int i = G[k]; i < G[k + 1]; i++) add(i < 11 ? a : b, i);
    }
}

// confini delle tre regioni di big_values, in righe
static void regions(const uint16_t* g, int sr, int& r1, int& r2) {
    if (g[WSF]) { r1 = 36; r2 = 576; }
    else { r1 = SFB_L[sr][std::min(g[R0] + 1, 22)]; r2 = SFB_L[sr][std::min(g[R0] + g[R1] + 2, 22)]; }
}
static int table_at(const uint16_t* g, int i, int r1, int r2) { return g[i < r1 ? T0 : i < r2 ? T1 : T2]; }

static bool dec_granule(BitR& r, const uint16_t* g, unsigned scfsi, int gr, int sr, Granule& q) {
    size_t start = r.pos, end = start + g[P23];
    q = Granule{}; sf_layout(g, scfsi, gr, q);
    for (int i = 0; i < q.nsf; i++) q.sf[i] = uint8_t(r.get(q.sfbits[i]));
    int bv = g[BV] * 2, r1, r2; if (bv > 576 || r.pos > end) return false;
    regions(g, sr, r1, r2);
    int i = 0;
    for (; i < bv; i += 2) {
        int t = table_at(g, i, r1, r2); if (t == 4 || t == 14) return false;
        const Huff& h = tables().big[t]; if (!h.t) continue;
        unsigned s = h.dec(r); int v[2] = {int(s / h.side), int(s % h.side)};
        for (int k = 0; k < 2; k++) {
            int m = v[k]; if (m == 15 && h.linbits) m += int(r.get(h.linbits));
            if (m && r.get1()) m = -m;
            q.x[i + k] = int16_t(m);
        }
        if (r.pos > end) return false;
    }
    const Huff& c = tables().quad[g[C1T]];
    while (r.pos < end && i + 4 <= 576) {
        size_t before = r.pos; unsigned s = c.dec(r); int16_t v[4] = {};
        for (int k = 0; k < 4; k++) if (s & (8u >> k)) v[k] = r.get1() ? -1 : 1;
        if (r.pos > end) { r.pos = before; break; }       // quadrupla a cavallo: resta come bit avanzati
        memcpy(q.x + i, v, sizeof v); i += 4; q.nquad++;
    }
    while (r.pos < end) q.rest.push_back(uint8_t(r.get1()));
    return !r.over;
}

// riscrive il granulo e restituisce part2_3_length
static unsigned enc_granule(BitW& w, const uint16_t* g, int sr, const Granule& q) {
    size_t start = w.pos;
    for (int i = 0; i < q.nsf; i++) w.put(q.sf[i], q.sfbits[i]);
    int bv = g[BV] * 2, r1, r2; regions(g, sr, r1, r2);
    int i = 0;
    for (; i < bv; i += 2) {
        const Huff& h = tables().big[table_at(g, i, r1, r2)]; if (!h.t) continue;
        unsigned m[2]; for (int k = 0; k < 2; k++) m[k] = unsigned(std::abs(q.x[i + k]));
        unsigned a = std::min(m[0], h.side - 1), b = std::min(m[1], h.side - 1); const HC& c = h.t[a * h.side + b];
        w.put(c.code, c.len);
        for (int k = 0; k < 2; k++) { if (h.linbits && m[k] >= 15) w.put(m[k] - 15, h.linbits); if (m[k]) w.put(q.x[i + k] < 0, 1); }
    }
    const Huff& c = tables().quad[g[C1T]];
    for (int n = 0; n < q.nquad; n++, i += 4) {
        unsigned s = 0; for (int k = 0; k < 4; k++) if (q.x[i + k]) s |= 8u >> k;
        w.put(c.t[s].code, c.t[s].len);
        for (int k = 0; k < 4; k++) if (q.x[i + k]) w.put(q.x[i + k] < 0, 1);
    }
    for (uint8_t b : q.rest) w.put(b, 1);
    return unsigned(w.pos - start);
}

// ---------------------------------------------------------------- file
struct Frame {
    uint8_t h[4] = {}; uint8_t crc[2] = {}; Side side; bool parsed = false;
    int nch = 2, sr = 0; size_t len = 0, data_len = 0;
    std::vector<Granule> gr;                  // 2 * nch, se parsed
};
struct Item { Bytes literal; int frame = -1; };     // o byte presi come sono, o un frame
struct Mp3 { std::vector<Item> items; std::vector<Frame> frames; Bytes main; };

static bool frame_header(const uint8_t* h, Frame& f) {
    static const int BR[16] = {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320,0}, SR[3] = {44100, 48000, 32000};
    if (h[0] != 0xff || (h[1] & 0xfe) != 0xfa) return false;
    int br = h[2] >> 4, sr = (h[2] >> 2) & 3; if (!br || br == 15 || sr == 3) return false;
    memcpy(f.h, h, 4); f.sr = sr; f.nch = (h[3] >> 6) == 3 ? 1 : 2;
    f.len = size_t(144000 * BR[br] / SR[sr]) + ((h[2] >> 1) & 1);
    size_t fixed = 4 + ((h[1] & 1) ? 0 : 2) + (f.nch == 1 ? 17 : 32);
    if (f.len <= fixed) return false;
    f.data_len = f.len - fixed;
    return true;
}

static Mp3 parse(const Bytes& d) {
    Mp3 m; size_t i = 0; Bytes lit;
    auto flush = [&] { if (!lit.empty()) { m.items.push_back({std::move(lit), -1}); lit.clear(); } };
    while (d.size() >= i + 10 && !memcmp(&d[i], "ID3", 3)) {
        size_t s = 0; for (int k = 6; k < 10; k++) s = s * 128 + (d[i + k] & 127);
        size_t e = std::min(d.size(), i + 10 + s); lit.insert(lit.end(), d.begin() + i, d.begin() + e); i = e;
    }
    while (i < d.size()) {
        Frame f;
        if (i + 4 <= d.size() && frame_header(&d[i], f) && i + f.len <= d.size()) {
            flush();
            const uint8_t* p = &d[i] + 4; if (!(f.h[1] & 1)) { f.crc[0] = p[0]; f.crc[1] = p[1]; p += 2; }
            size_t sl = f.nch == 1 ? 17 : 32; BitR r{p, sl * 8};
            side_fields(f.side, f.nch, [&](unsigned, unsigned n) { return r.get(n); });
            m.main.insert(m.main.end(), p + sl, p + sl + f.data_len);
            m.items.push_back({{}, int(m.frames.size())}); i += f.len; m.frames.push_back(std::move(f));
        } else lit.push_back(d[i++]);
    }
    flush();
    // interpreta i granuli; un frame che non torna identico resta fra i bit presi come sono
    size_t off = 0, cursor = 0; Bytes scratch;
    for (Frame& f : m.frames) {
        size_t start = off * 8 - size_t(f.side.mdb) * 8, limit = (off + f.data_len) * 8;
        bool ok = off >= f.side.mdb && start >= cursor;
        off += f.data_len;
        if (!ok) continue;
        BitR r{m.main.data(), limit, start}; f.gr.resize(size_t(2 * f.nch));
        for (int gr = 0; gr < 2 && ok; gr++) for (int c = 0; c < f.nch && ok; c++) {
            const uint16_t* g = f.side.g[gr][c]; size_t from = r.pos; Granule& q = f.gr[size_t(gr * f.nch + c)];
            ok = from + g[P23] <= limit && dec_granule(r, g, f.side.scfsi[c], gr, f.sr, q) && r.pos == from + g[P23];
            if (!ok) break;
            scratch.assign((g[P23] + 7) / 8 + 1024, 0); BitW w{scratch, 0};
            ok = enc_granule(w, g, f.sr, q) == g[P23];
            BitR a{m.main.data(), limit, from}, b{scratch.data(), scratch.size() * 8};
            for (unsigned k = 0; ok && k < g[P23]; k++) ok = a.get1() == b.get1();
        }
        if (ok) { f.parsed = true; cursor = r.pos; } else f.gr.clear();
    }
    return m;
}

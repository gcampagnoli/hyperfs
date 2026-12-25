// Codifica aritmetica binaria con contesti mescolati. La stessa funzione code_file scrive e legge:
// così i due versi non possono divergere. Solo aritmetica intera.
#pragma once
#include <array>
#include <cmath>
#include <memory>
#include "mp3.hpp"

struct Squash {
    int16_t st[4096]; int16_t sq[4096];
    Squash() {                                       // st = ln(p/(1-p)) in 1/256; sq l'inversa
        for (int i = 0; i < 4096; i++) sq[i] = int16_t(std::clamp(int(4096.0 / (1.0 + std::exp(-(i - 2048) / 256.0))), 1, 4095));
        int k = 0;
        for (int i = 0; i < 4096; i++) { while (k < 4095 && sq[k] < i) k++; st[i] = int16_t(k - 2048); }
    }
};
static const Squash& squash() { static const Squash s; return s; }

struct Counter { uint16_t p = 32768; uint16_t n = 0; };
static inline void update(Counter& c, int bit, int limit) {
    c.p = uint16_t(c.p + (((bit << 16) - bit - int(c.p)) * 2) / (2 * int(c.n) + 3));
    if (c.n < limit) c.n++;
}

struct RangeCoder {                                  // codificatore aritmetico senza riporto, come in PAQ
    bool enc; uint32_t lo = 0, hi = 0xffffffffu, x = 0; Bytes out; const uint8_t* in = nullptr, * end = nullptr;
    uint8_t next() { return in < end ? *in++ : 0; }
    void start_decode(const uint8_t* p, const uint8_t* e) { in = p; end = e; for (int i = 0; i < 4; i++) x = x << 8 | next(); }
    int code(int bit, uint32_t p1) {                 // p1 = probabilità di 1 su 16 bit
        uint32_t mid = lo + uint32_t((uint64_t(hi - lo) * p1) >> 16);
        if (!enc) bit = x <= mid;
        if (bit) hi = mid; else lo = mid + 1;
        while (!((lo ^ hi) & 0xff000000u)) { if (enc) out.push_back(uint8_t(hi >> 24)); else x = x << 8 | next(); lo <<= 8; hi = hi << 8 | 255; }
        return bit;
    }
    void finish() { for (int i = 0; i < 4; i++) { out.push_back(uint8_t(lo >> 24)); lo <<= 8; } }
};

constexpr int NIN = 9, HBITS = 22;

struct Coder {
    RangeCoder rc;
    std::vector<Counter> ctx = std::vector<Counter>(size_t(1) << HBITS), mctx = std::vector<Counter>(size_t(1) << HBITS);
    std::vector<std::array<int32_t, NIN>> w;
    Coder(bool enc) { rc.enc = enc; w.resize(4096); for (auto& a : w) a.fill(1 << 13); }

    static uint32_t slot(uint32_t key) { return (key * 0x9E3779B1u) >> (32 - HBITS); }

    // un bit con un solo contesto
    int bit(int b, uint32_t key, int limit = 60) {
        Counter& c = ctx[slot(key)];
        b = rc.code(b, std::clamp<uint32_t>(c.p, 32, 65503)); update(c, b, limit); return b;
    }
    uint32_t bits(uint32_t v, unsigned n, uint32_t key) {       // albero binario di n bit
        uint32_t node = 1;
        for (unsigned i = n; i--;) node = node << 1 | uint32_t(bit(int((v >> i) & 1), key * 0x2000u + node + (n << 27), 30));
        return node - (1u << n);
    }
    uint32_t number(uint32_t v, uint32_t key) {                 // intero senza limite (Elias gamma)
        unsigned n = 0; if (rc.enc) while ((uint64_t(v) + 1) >> (n + 1)) n++;
        unsigned k = 0; while (k < 32 && bit(int(k < n), key * 64 + k)) k++;
        if (k >= 32) throw std::runtime_error("flusso guasto");
        uint32_t x = 1; for (unsigned i = k; i--;) x = x << 1 | uint32_t(bit(int(((v + 1) >> i) & 1), key * 64 + 33 + (i > 8 ? 8 : i)));
        return x - 1;
    }
    // un bit con NIN - 1 contesti mescolati da una rete logistica
    int mixed(int b, const uint32_t (&keys)[NIN - 1], uint32_t set) {
        int16_t s[NIN]; Counter* c[NIN - 1];
        for (int i = 0; i < NIN - 1; i++) { c[i] = &mctx[slot(keys[i] * 16 + uint32_t(i))]; s[i] = squash().st[c[i]->p >> 4]; }
        s[NIN - 1] = 256;
        auto& wt = w[set & 4095]; int64_t dot = 0; for (int i = 0; i < NIN; i++) dot += int64_t(wt[i]) * s[i];
        int st = int(std::clamp<int64_t>(dot >> 16, -2047, 2047)); int p = squash().sq[st + 2048];
        b = rc.code(b, std::clamp<uint32_t>(uint32_t(p) << 4, 32, 65503));
        int err = (b << 12) - p;
        for (int i = 0; i < NIN; i++) wt[i] = std::clamp(wt[i] + ((s[i] * err) >> 13), -(1 << 20), 1 << 20);
        for (int i = 0; i < NIN - 1; i++) update(*c[i], b, 127);
        return b;
    }
};

// ---------------------------------------------------------------- coefficienti
struct History {                                   // granulo precedente dello stesso canale, per frequenza
    uint16_t mag[2][576] = {}; int gain[2] = {}; uint8_t sf[2][39] = {};
    uint8_t signs[2][576] = {};                    // ultimi due segni della riga, in base 3 (0 assente, 1 +, 2 -)
    uint8_t first_sign[576] = {};                  // segni del canale 0 nel granulo in corso
};

static inline int q_mag(int v) {                   // quantizzazione di una somma di grandezze
    static const uint8_t t[13] = {0, 1, 2, 3, 4, 5, 5, 6, 6, 7, 7, 8, 8};
    return v < 13 ? t[v] : v < 17 ? 9 : v < 23 ? 10 : v < 31 ? 11 : v < 47 ? 12 : v < 71 ? 13 : v < 135 ? 14 : 15;
}

static void freq_map(const uint16_t* g, int sr, uint16_t* f) {
    for (int i = 0; i < 576; i++) f[i] = uint16_t(i);
    if (!(g[WSF] && g[BT] == 2)) return;
    int i = g[MIXED] ? 36 : 0;
    for (int b = g[MIXED] ? 3 : 0; b < 13; b++) {
        int s = SFB_S[sr][b], n = SFB_S[sr][b + 1] - s;
        for (int win = 0; win < 3; win++) for (int j = 0; j < n; j++, i++) f[i] = uint16_t(3 * (s + j) + win);
    }
}

// una grandezza: unario fino a 15, poi Elias gamma per l'eccedenza; max viene dalla tabella in uso
struct MagCtx { int i, a1, a2, p0, p1, p2, o, o1, band, kind, maxc; };
static int code_mag(Coder& k, int m, int max, const MagCtx& c) {
    const uint32_t near = uint32_t(q_mag(c.a1 + c.a2));
    const uint32_t prev = uint32_t(q_mag((c.p0 + 2 * c.p1 + c.p2 + 2) / 4));
    const uint32_t both = uint32_t(q_mag((2 * c.a1 + c.a2 + 2 * c.p1 + c.p2 + 2 * c.o + c.o1 + 4) / 5));
    int cap = std::min(max, 15), v = 0;
    for (int n = 0; n < cap; n++) {
        uint32_t u = uint32_t(n);
        uint32_t keys[NIN - 1] = {
            u + 16 * (uint32_t(c.i) + 576u * uint32_t(c.kind)),
            u + 16 * (uint32_t(std::min(c.a1, 17)) + 18u * uint32_t(std::min(c.a2, 17)) + 324u * uint32_t(c.maxc)),
            u + 16 * (near + 16u * prev + 256u * uint32_t(c.band)),
            u + 16 * (uint32_t(std::min(c.p1, 17)) + 18u * uint32_t(std::min(c.p2, 17)) + 324u * uint32_t(std::min(c.a1, 17))),
            u + 16 * (uint32_t(std::min(c.o, 17)) + 18u * uint32_t(std::min(c.a1, 17)) + 324u * uint32_t(std::min(c.o1, 8))),
            u + 16 * (both + 16u * uint32_t(c.maxc) + 256u * uint32_t(c.i / 6)),
            u + 16 * (uint32_t(std::min(c.a1, 3)) + 4u * uint32_t(std::min(c.a2, 3)) + 16u * uint32_t(std::min(c.p0, 3)) + 64u * uint32_t(std::min(c.p1, 3))
                      + 256u * uint32_t(std::min(c.p2, 3)) + 1024u * uint32_t(std::min(c.o, 3))),
            u + 16 * (near + 16u * uint32_t(q_mag(c.o + c.o1)) + 256u * prev + 4096u * uint32_t(c.kind))};
        if (!k.mixed(int(m > n), keys, u + 16 * both + 256 * uint32_t(std::min(c.maxc, 15)))) return n;
        v = n + 1;
    }
    if (v < max && v == 15) v = 15 + int(k.number(uint32_t(m - 15), 0x300u + both));
    return std::min(v, max);
}

static void code_granule(Coder& k, const uint16_t* g, unsigned scfsi, int gr, int c, int sr, Granule& q, History& h, const uint16_t* other) {
    const bool enc = k.rc.enc;
    if (!enc) { q = Granule{}; sf_layout(g, scfsi, gr, q); }
    for (int i = 0; i < q.nsf; i++) {
        unsigned b = q.sfband[i];
        if (q.sfbits[i]) q.sf[i] = uint8_t(k.bits(q.sf[i], q.sfbits[i], 0x1000u + 39u * (uint32_t(h.sf[c][b]) + 16u * (i ? q.sf[i - 1] : 16u)) + b));
        h.sf[c][b] = q.sf[i];
    }
    uint16_t f[576]; freq_map(g, sr, f);
    const bool shortb = g[WSF] && g[BT] == 2;
    int r1, r2; regions(g, sr, r1, r2);
    const int bv = g[BV] * 2; if (bv > 576) throw std::runtime_error("flusso guasto");

    // il passo di quantizzazione sposta le grandezze attese di 2^(-3/16) per unità di global_gain
    static const int SCALE[33] = {2048,1798,1579,1387,1218,1070,939,825,724,636,558,490,431,378,332,292,256,225,197,173,152,134,117,103,91,79,70,61,54,47,41,36,32};
    const int dg = std::clamp(int(g[GAIN]) - h.gain[c], -16, 16);
    const int sc = SCALE[dg + 16];                               // 256 = stesso guadagno
    uint16_t mag[576] = {}, cur[580] = {}; uint8_t sign[576] = {};
    auto prev = [&](int x) { return x < 0 || x > 575 ? 0 : std::min(8191, (h.mag[c][x] * sc + 128) >> 8); };

    int i = 0, a1 = 0, a2 = 0;
    auto one = [&](int max) {
        const int fr = f[i]; const int step = shortb ? 3 : 1;
        MagCtx m;
        m.i = i; m.a1 = a1; m.a2 = a2; m.p0 = prev(fr - step); m.p1 = prev(fr); m.p2 = prev(fr + step);
        m.o = other ? other[fr] : 0; m.o1 = other && fr + step < 576 ? other[fr + step] : 0;
        m.band = i / 18; m.kind = (shortb ? 2 : 0) + (other ? 1 : 0); m.maxc = max > 15 ? 8 + std::min<int>(7, (max - 15) >> 6) : max == 15 ? 7 : max;
        int v = code_mag(k, enc ? std::abs(q.x[i]) : 0, max, m);
        if (v) {                  // il segno: stessa riga nel canale 0 e nei due granuli precedenti
            const uint32_t key = (c ? h.first_sign[fr] : 3u) + 4u * h.signs[c][fr];
            int neg = k.bit(q.x[i] < 0, 0x1000000u + key, 127); sign[fr] = uint8_t(1 + neg); q.x[i] = int16_t(neg ? -v : v);
        } else q.x[i] = 0;
        cur[i] = uint16_t(v); mag[fr] = uint16_t(v); a2 = a1; a1 = v; i++;
    };
    while (i < bv) {
        const Huff& t = tables().big[table_at(g, i, r1, r2)]; int max = int(t.max_mag());
        if (!max) { q.x[i] = 0; a2 = a1; a1 = 0; i++; continue; }
        one(max);
    }
    // numero di quadruple e bit avanzati: rari quelli avanzati
    q.nquad = uint16_t(k.bits(q.nquad, 8, 0x2000u + uint32_t(g[BV] / 16) * 4 + g[C1T]));
    if (bv + 4 * q.nquad > 576) throw std::runtime_error("flusso guasto");
    for (int n = 0; n < 4 * q.nquad; n++) one(1);
    uint32_t nr = k.number(uint32_t(q.rest.size()), 0x400u);
    if (nr > 4096) throw std::runtime_error("flusso guasto");
    q.rest.resize(nr); for (uint8_t& b : q.rest) b = uint8_t(k.bit(b, 0x500u));

    for (int j = 0; j < 576; j++) h.signs[c][j] = uint8_t((h.signs[c][j] * 3 + sign[j]) % 9);
    if (!c) memcpy(h.first_sign, sign, sizeof sign);
    memcpy(h.mag[c], mag, sizeof mag); h.gain[c] = g[GAIN];
}

// ---------------------------------------------------------------- file intero
struct SideHist { unsigned mdb = 0; uint16_t g[2][NF] = {}; };    // ultimo granulo di ogni canale

// un campo delle informazioni di lato, nel contesto di ciò che lo predice
static uint32_t field(Coder& k, uint32_t v, unsigned n, uint32_t id, uint32_t a, uint32_t b) {
    uint32_t key = ((((id * 0x01000193u) ^ a) * 0x01000193u) ^ b) * 0x9E3779B1u;
    return k.bits(v, n, key >> 13);
}

static void code_side(Coder& k, Frame& f, SideHist& h) {
    Side& s = f.side;
    s.mdb = field(k, s.mdb, 9, 1, h.mdb >> 4, 0); h.mdb = s.mdb;
    s.priv = field(k, s.priv, f.nch == 1 ? 5 : 3, 2, 0, 0);
    for (int c = 0; c < f.nch; c++) s.scfsi[c] = field(k, s.scfsi[c], 4, 3, c ? s.scfsi[0] : 16, 0);
    for (int gr = 0; gr < 2; gr++) for (int c = 0; c < f.nch; c++) {
        uint16_t* g = s.g[gr][c]; const uint16_t* p = h.g[c]; const uint16_t* o = c ? s.g[gr][0] : nullptr;
        auto v = [&](int i, unsigned n, uint32_t a, uint32_t b) { g[i] = uint16_t(field(k, g[i], n, 16u + uint32_t(i) + 32u * uint32_t(c), a, b)); };
        auto like = [&](int i, unsigned n) { v(i, n, p[i], o ? o[i] : 0x10000u); };
        // part2_3_length di un frame interpretato si ricava dai dati: non si scrive
        if (!f.parsed) v(P23, 12, 0, 0);
        like(WSF, 1); if (g[WSF]) { like(BT, 2); like(MIXED, 1); }
        v(BV, 9, p[BV] >> 3, o ? o[BV] >> 2 : 0x10000u);
        {   // il guadagno come differenza dal granulo precedente, guidata da quella dell'altro canale
            uint32_t ref = o ? o[GAIN] : p[GAIN];
            uint32_t d = field(k, (g[GAIN] - ref) & 255, 8, 64u + uint32_t(c), o ? std::min<uint32_t>(16, uint32_t(std::abs(int(o[GAIN]) - int(p[GAIN])))) : uint32_t(gr), 0);
            g[GAIN] = uint16_t((ref + d) & 255);
        }
        like(SFC, 4);
        v(T0, 5, o ? o[T0] : p[T0], g[BV] >> 5);
        v(T1, 5, g[T0], o ? o[T1] : p[T1]);
        if (g[WSF]) { like(SBG0, 3); like(SBG1, 3); like(SBG2, 3); }
        else { v(T2, 5, g[T1], o ? o[T2] : p[T2]); like(R0, 4); v(R1, 3, g[R0], o ? o[R1] : p[R1]); }
        like(PRE, 1); like(SCALE, 1); like(C1T, 1);
        memcpy(h.g[c], g, sizeof h.g[c]);
    }
}

static void code_file(Coder& k, Mp3& m) {
    const bool enc = k.rc.enc; SideHist last; uint32_t lit_prev = 0;
    // 1. struttura: byte presi come sono, intestazioni, informazioni di lato
    uint32_t nitems = k.number(uint32_t(m.items.size()), 0x600u);
    if (nitems > (1u << 24)) throw std::runtime_error("flusso guasto");
    size_t total = 0;
    for (uint32_t n = 0; n < nitems; n++) {
        if (!enc) m.items.emplace_back();
        Item& it = m.items[n];
        if (k.bit(it.frame >= 0, 0x700u)) {
            if (!enc) { it.frame = int(m.frames.size()); m.frames.emplace_back(); }
            Frame& f = m.frames[size_t(it.frame)];
            for (int i = 0; i < 4; i++) f.h[i] = uint8_t(k.bits(f.h[i], 8, 0x800u + uint32_t(i)));
            if (!enc) { uint8_t h[4]; memcpy(h, f.h, 4); if (!frame_header(h, f)) throw std::runtime_error("flusso guasto"); }
            if (!(f.h[1] & 1)) for (int i = 0; i < 2; i++) f.crc[i] = uint8_t(k.bits(f.crc[i], 8, 0x804u));
            f.parsed = k.bit(f.parsed, 0x900u);
            code_side(k, f, last);
            total += f.data_len; if (total > (1u << 28)) throw std::runtime_error("file troppo grande");
        } else {
            uint32_t len = k.number(uint32_t(it.literal.size()), 0xa00u);
            if (len > (1u << 28)) throw std::runtime_error("flusso guasto");
            it.literal.resize(len);
            for (uint8_t& b : it.literal) { b = uint8_t(k.bits(b, 8, 0x40000u + lit_prev)); lit_prev = b; }
        }
    }
    // 2. dati principali: spazi fra i frame interpretati e granuli
    if (!enc) m.main.assign(total, 0);
    size_t off = 0, cursor = 0; History h; uint32_t gap_hist = 0;
    auto gap = [&](size_t to) {                  // bit [cursor, to) presi come sono
        BitR r{m.main.data(), total * 8, cursor};
        for (; cursor < to; cursor++) {
            int b = enc ? int(r.get1()) : 0;
            b = k.bit(b, 0x80000u + (gap_hist & 0xffff), 127); gap_hist = gap_hist << 1 | uint32_t(b);
            if (!enc && b) m.main[cursor >> 3] |= uint8_t(0x80 >> (cursor & 7));
        }
    };
    for (Frame& f : m.frames) {
        size_t start = off * 8 - size_t(f.side.mdb) * 8;
        bool fits = off >= f.side.mdb;
        off += f.data_len;
        if (!f.parsed) continue;
        if (!fits || start < cursor) throw std::runtime_error("flusso guasto");
        gap(start);
        if (!enc) f.gr.assign(size_t(2 * f.nch), Granule{});
        BitW w{m.main, cursor};
        for (int gr = 0; gr < 2; gr++) {
            uint16_t first[576] = {};
            for (int c = 0; c < f.nch; c++) {
                uint16_t* g = f.side.g[gr][c]; Granule& q = f.gr[size_t(gr * f.nch + c)];
                code_granule(k, g, f.side.scfsi[c], gr, c, f.sr, q, h, c ? first : nullptr);
                if (!c) memcpy(first, h.mag[0], sizeof first);
                if (enc) continue;
                unsigned n = enc_granule(w, g, f.sr, q);
                if (n > 4095) throw std::runtime_error("flusso guasto");
                g[P23] = uint16_t(n);
            }
        }
        if (enc) { for (int gr = 0; gr < 2; gr++) for (int c = 0; c < f.nch; c++) { Granule& q = f.gr[size_t(gr * f.nch + c)]; Bytes tmp(2048, 0); BitW t{tmp, 0}; cursor += enc_granule(t, f.side.g[gr][c], f.sr, q); } }
        else cursor = w.pos;
    }
    gap(total * 8);
}

static Bytes assemble(Mp3& m) {
    Bytes o; size_t off = 0;
    for (Item& it : m.items) {
        if (it.frame < 0) { o.insert(o.end(), it.literal.begin(), it.literal.end()); continue; }
        Frame& f = m.frames[size_t(it.frame)];
        o.insert(o.end(), f.h, f.h + 4);
        if (!(f.h[1] & 1)) o.insert(o.end(), f.crc, f.crc + 2);
        Bytes si(f.nch == 1 ? 17 : 32, 0); BitW w{si, 0};
        side_fields(f.side, f.nch, [&](unsigned v, unsigned n) { w.put(v, n); return v; });
        o.insert(o.end(), si.begin(), si.end());
        o.insert(o.end(), m.main.begin() + off, m.main.begin() + off + f.data_len); off += f.data_len;
    }
    return o;
}

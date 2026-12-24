// Lettore/ricodificatore di JPEG sequenziali Huffman a 8 bit con ricostruzione identica al byte.
// Cio' che non e' supportato resta opaco (ok=false con il motivo).
#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace jb {
using Bytes = std::vector<uint8_t>;

struct BitReader {
    const uint8_t* d; size_t nbits; size_t pos = 0;
    BitReader(const uint8_t* p, size_t nbytes) : d(p), nbits(nbytes * 8) {}
    uint32_t peek(unsigned n) const {               // n <= 24; oltre la fine vale 1 (riempimento JPEG)
        size_t b = pos >> 3, nb = nbits >> 3; uint32_t v = 0;
        for (int i = 0; i < 4; i++) v = v << 8 | (b + i < nb ? d[b + i] : 0xffu);
        return n ? (v << (pos & 7)) >> (32 - n) : 0;
    }
    uint32_t get(unsigned n) { uint32_t v = peek(n); pos += n; if (pos > nbits) throw std::runtime_error("fine flusso"); return v; }
};

struct BitWriter {
    Bytes out; uint64_t acc = 0; unsigned n = 0; size_t total = 0;
    void put(uint32_t v, unsigned len) {            // len <= 32
        if (!len) return;
        acc = acc << len | (v & (len == 32 ? 0xffffffffu : (1u << len) - 1)); n += len; total += len;
        while (n >= 8) { n -= 8; out.push_back(uint8_t(acc >> n)); }
    }
    void copy(const uint8_t* src, size_t srcbytes, size_t from, size_t to) {
        BitReader r(src, srcbytes); r.pos = from;
        while (r.pos < to) { unsigned k = unsigned(std::min<size_t>(24, to - r.pos)); put(r.get(k), k); }
    }
    void clear() { out.clear(); acc = 0; n = 0; total = 0; }
    void flush() { if (n) { out.push_back(uint8_t(acc << (8 - n))); n = 0; } }
    Bytes finish() { if (n) { out.push_back(uint8_t(acc << (8 - n))); n = 0; } return std::move(out); }
};

struct Huff {
    bool set = false;
    std::vector<uint16_t> look;                     // 16 bit -> len<<8 | simbolo
    std::array<uint16_t, 256> code{}; std::array<uint8_t, 256> len{};
    unsigned escape = 17;                           // minimo numero di 1 che non e' prefisso di alcun codice
    void build(const uint8_t counts[16], const uint8_t* sym) {
        set = true; look.assign(65536, 0); code.fill(0); len.fill(0);
        uint32_t c = 0; int k = 0; unsigned maxones = 0;
        for (unsigned l = 1; l <= 16; l++) {
            for (int i = 0; i < counts[l - 1]; i++, k++, c++) {
                if (c >= (1u << l)) throw std::runtime_error("DHT non valida");
                uint8_t s = sym[k]; code[s] = uint16_t(c); len[s] = uint8_t(l);
                for (uint32_t x = c << (16 - l), e = x + (1u << (16 - l)); x < e; x++) look[x] = uint16_t(l << 8 | s);
                unsigned ones = 0; while (ones < l && (c >> (l - 1 - ones) & 1)) ones++;
                maxones = std::max(maxones, ones);
            }
            c <<= 1;
        }
        escape = maxones + 1;
    }
    uint8_t dec(BitReader& r) const {
        uint16_t e = look[r.peek(16)];
        if (!e) throw std::runtime_error("codice Huffman sconosciuto");
        r.get(e >> 8); return uint8_t(e);
    }
    void enc(BitWriter& w, uint8_t s) const { if (!len[s]) throw std::runtime_error("simbolo assente"); w.put(code[s], len[s]); }
};

using Block = std::array<int16_t, 64>;              // ordine zig-zag; [0] = DC assoluto

inline int extend(uint32_t v, unsigned s) { return s && v < (1u << (s - 1)) ? int(v) - int((1u << s) - 1) : int(v); }
inline unsigned cat(int v) { return std::bit_width(unsigned(v < 0 ? -v : v)); }

inline int dec_dc(BitReader& r, const Huff& h) { unsigned s = h.dec(r); if (s > 15) throw std::runtime_error("DC"); return extend(r.get(s), s); }
inline void enc_dc(BitWriter& w, const Huff& h, int diff) { unsigned s = cat(diff); h.enc(w, uint8_t(s)); w.put(uint32_t(diff < 0 ? diff - 1 : diff), s); }
inline void dec_ac(BitReader& r, const Huff& h, Block& b) {
    std::fill(b.begin() + 1, b.end(), 0);
    for (int k = 1; k < 64;) {
        uint8_t rs = h.dec(r); int run = rs >> 4; unsigned s = rs & 15;
        if (!s) { if (run == 15) { k += 16; continue; } if (!run) break; throw std::runtime_error("AC"); }
        k += run; if (k > 63) throw std::runtime_error("AC oltre il blocco");
        b[k++] = int16_t(extend(r.get(s), s));
    }
}
inline void enc_ac(BitWriter& w, const Huff& h, const Block& b) {
    int run = 0;
    for (int k = 1; k < 64; k++) {
        if (!b[k]) { run++; continue; }
        for (; run > 15; run -= 16) h.enc(w, 0xf0);
        unsigned s = cat(b[k]); h.enc(w, uint8_t(run << 4 | s)); w.put(uint32_t(b[k] < 0 ? b[k] - 1 : b[k]), s); run = 0;
    }
    if (run) h.enc(w, 0);
}

struct Comp { uint8_t id, h, v, tq; uint8_t td = 0, ta = 0; uint32_t bw = 0, bh = 0; };
struct Segment { uint8_t marker; size_t off, len; };

struct Header {
    uint32_t width = 0, height = 0, restart = 0, mcus = 0;
    std::vector<Comp> comps; std::vector<int> scan;          // indici dei componenti, in ordine di scansione
    std::vector<int> mcu_comp;                               // componente di ogni blocco della MCU
    std::array<Huff, 4> dc, ac; std::array<std::array<uint16_t, 64>, 4> qt{};
    bool progressive = false; size_t scan_begin = 0, meta_bytes = 0;
    std::vector<Segment> segs;
};

inline unsigned be16(const uint8_t* p) { return p[0] << 8 | p[1]; }

// Legge i segmenti fino al primo SOS. Lancia se il file non e' un JPEG supportato.
inline Header parse_header(const uint8_t* d, size_t n) {
    Header h; size_t i = 2;
    if (n < 4 || d[0] != 0xff || d[1] != 0xd8) throw std::runtime_error("non JPEG");
    h.segs.push_back({0xd8, 0, 2});
    for (;;) {
        if (i + 4 > n || d[i] != 0xff) throw std::runtime_error("marcatore mancante");
        uint8_t m = d[i + 1];
        if (m == 0xff) { h.segs.push_back({0xff, i, 1}); i++; continue; }
        size_t len = be16(d + i + 2);
        if (len < 2 || i + 2 + len > n) throw std::runtime_error("segmento troncato");
        const uint8_t* p = d + i + 4; const uint8_t* e = d + i + 2 + len;
        h.segs.push_back({m, i, 2 + len});
        if ((m >= 0xe0 && m <= 0xef) || m == 0xfe) h.meta_bytes += 2 + len;
        if (m == 0xc0 || m == 0xc1 || m == 0xc2) {
            h.progressive = m == 0xc2;
            if (len < 8 || p[0] != 8) throw std::runtime_error("precisione non a 8 bit");
            h.height = be16(p + 1); h.width = be16(p + 3); int nc = p[5];
            if (!h.width || !h.height || nc < 1 || nc > 4 || p + 6 + 3 * nc > e) throw std::runtime_error("SOF non valido");
            for (int c = 0; c < nc; c++) {
                const uint8_t* q = p + 6 + 3 * c; Comp k{q[0], uint8_t(q[1] >> 4), uint8_t(q[1] & 15), q[2]};
                if (!k.h || !k.v || k.h > 4 || k.v > 4 || k.tq > 3) throw std::runtime_error("campionamento");
                h.comps.push_back(k);
            }
        } else if (m >= 0xc3 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc) throw std::runtime_error("codifica non supportata");
        else if (m == 0xcc) throw std::runtime_error("aritmetica");
        else if (m == 0xc4) {
            while (p + 17 <= e) {
                int tc = p[0] >> 4, th = p[0] & 15, cnt = 0; for (int k = 0; k < 16; k++) cnt += p[1 + k];
                if (tc > 1 || th > 3 || cnt > 256 || p + 17 + cnt > e) throw std::runtime_error("DHT");
                (tc ? h.ac : h.dc)[th].build(p + 1, p + 17); p += 17 + cnt;
            }
        } else if (m == 0xdb) {
            while (p + 65 <= e) {
                int pq = p[0] >> 4, tq = p[0] & 15; p++;
                if (tq > 3 || pq > 1 || p + 64 * (pq + 1) > e) throw std::runtime_error("DQT");
                for (int k = 0; k < 64; k++, p += pq + 1) h.qt[tq][k] = uint16_t(pq ? be16(p) : p[0]);
            }
        } else if (m == 0xdd) { if (len >= 4) h.restart = be16(p); }
        else if (m == 0xda) {
            if (h.comps.empty()) throw std::runtime_error("SOS senza SOF");
            int ns = p[0];
            if (ns < 1 || ns > 4 || p + 1 + 2 * ns + 3 > e) throw std::runtime_error("SOS");
            for (int s = 0; s < ns; s++) {
                int c = -1; for (size_t k = 0; k < h.comps.size(); k++) if (h.comps[k].id == p[1 + 2 * s]) c = int(k);
                if (c < 0) throw std::runtime_error("SOS componente");
                h.comps[c].td = p[2 + 2 * s] >> 4; h.comps[c].ta = p[2 + 2 * s] & 15; h.scan.push_back(c);
            }
            h.scan_begin = i + 2 + len; break;
        }
        i += 2 + len;
    }
    int hmax = 1, vmax = 1; for (auto& c : h.comps) { hmax = std::max<int>(hmax, c.h); vmax = std::max<int>(vmax, c.v); }
    for (auto& c : h.comps) {
        uint32_t wc = (uint64_t(h.width) * c.h + hmax - 1) / hmax, hc = (uint64_t(h.height) * c.v + vmax - 1) / vmax;
        c.bw = (wc + 7) / 8; c.bh = (hc + 7) / 8;
    }
    if (h.progressive) return h;
    if (h.scan.size() != h.comps.size()) throw std::runtime_error("piu' scansioni sequenziali");
    for (int c : h.scan) { auto& k = h.comps[c]; if (k.td > 3 || k.ta > 3 || !h.dc[k.td].set || !h.ac[k.ta].set) throw std::runtime_error("tabella mancante"); }
    if (h.scan.size() == 1) { h.mcu_comp = {h.scan[0]}; h.mcus = h.comps[0].bw * h.comps[0].bh; }
    else {
        for (int c : h.scan) for (int k = 0; k < h.comps[c].h * h.comps[c].v; k++) h.mcu_comp.push_back(c);
        h.mcus = ((h.width + 8 * hmax - 1) / (8 * hmax)) * ((h.height + 8 * vmax - 1) / (8 * vmax));
    }
    if (h.mcu_comp.size() > 10 || h.mcus > (1u << 24)) throw std::runtime_error("dimensioni eccessive");
    return h;
}

// Posizione di un blocco nel flusso senza stuffing del suo intervallo di restart.
struct BlockPos { uint32_t interval, start, dc_end, end; uint8_t comp; bool canonical; };
struct Scan {
    std::vector<Bytes> iv;                  // flussi senza byte stuffing
    std::vector<BlockPos> pos; std::vector<Block> coef;
    size_t scan_end = 0;
};

inline uint32_t mcus_in(const Header& h, uint32_t i) { return h.restart ? std::min(h.restart, h.mcus - i * h.restart) : h.mcus; }

inline Scan decode_scan(const Header& h, const uint8_t* d, size_t n) {
    if (h.progressive) throw std::runtime_error("progressivo");
    Scan s; size_t i = h.scan_begin; s.iv.emplace_back(); unsigned rst = 0;
    for (;;) {
        const uint8_t* f = (const uint8_t*)memchr(d + i, 0xff, n - i);
        size_t j = f ? size_t(f - d) : n;
        s.iv.back().insert(s.iv.back().end(), d + i, d + j);
        if (j + 1 >= n) throw std::runtime_error("scansione troncata");
        if (d[j + 1] == 0) { s.iv.back().push_back(0xff); i = j + 2; }
        else if (d[j + 1] >= 0xd0 && d[j + 1] <= 0xd7) {
            if (d[j + 1] != 0xd0 + (rst++ & 7)) throw std::runtime_error("restart fuori ordine");
            s.iv.emplace_back(); i = j + 2;
        } else if (d[j + 1] == 0xff) throw std::runtime_error("byte di riempimento FF");
        else { s.scan_end = j; break; }
    }
    uint32_t want = h.restart ? (h.mcus + h.restart - 1) / h.restart : 1;
    if (s.iv.size() != want) throw std::runtime_error("numero di intervalli");
    for (uint32_t v = 0; v < want; v++) {
        BitReader r(s.iv[v].data(), s.iv[v].size()); int pred[4] = {0, 0, 0, 0};
        BitWriter w;
        for (uint32_t m = mcus_in(h, v); m; m--)
            for (int c : h.mcu_comp) {
                const Comp& k = h.comps[c]; Block b; BlockPos p; p.interval = v; p.comp = uint8_t(c); p.start = uint32_t(r.pos);
                pred[c] += dec_dc(r, h.dc[k.td]); if (pred[c] < -32768 || pred[c] > 32767) throw std::runtime_error("DC fuori scala");
                b[0] = int16_t(pred[c]); p.dc_end = uint32_t(r.pos);
                dec_ac(r, h.ac[k.ta], b); p.end = uint32_t(r.pos);
                w.clear();                                    // la codifica canonica coincide con l'originale?
                bool ok = true;
                try { enc_ac(w, h.ac[k.ta], b); } catch (const std::exception&) { ok = false; }
                if (ok && w.total == p.end - p.dc_end) {
                    w.flush(); BitReader x(w.out.data(), w.out.size()), y(s.iv[v].data(), s.iv[v].size()); y.pos = p.dc_end;
                    for (uint32_t left = p.end - p.dc_end; left && ok;) { unsigned q = std::min(24u, left); ok = x.get(q) == y.get(q); left -= q; }
                } else ok = false;
                p.canonical = ok; s.pos.push_back(p); s.coef.push_back(b);
            }
        if (s.iv[v].size() * 8 - r.pos >= 8) throw std::runtime_error("byte in eccesso nella scansione");
    }
    return s;
}

inline void stuff(Bytes& out, const Bytes& in) { for (uint8_t b : in) { out.push_back(b); if (b == 0xff) out.push_back(0); } }
}

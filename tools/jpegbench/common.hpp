// Base comune delle due prove: JPEG <-> coefficienti con ritorno identico al byte, archivio e misure.
#pragma once
#include "jpeg.hpp"
#include <algorithm>
#include <cmath>
#include <mutex>
#include <openssl/sha.h>
#include <zstd.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <functional>
#include <random>
#include <thread>

using jb::Bytes; using jb::Block; using Clock = std::chrono::steady_clock;

struct Plane { int w = 0, h = 0, hs = 1, vs = 1; std::array<uint16_t, 64> q{}; std::vector<Block> b; };   // blocchi in zig-zag
struct Img { Bytes head, tail; jb::Header h; std::vector<Plane> p; };

inline void layout(Img& m) {                                   // h gia' letto
    const auto& h = m.h; int hmax = 1, vmax = 1; for (auto& c : h.comps) { hmax = std::max<int>(hmax, c.h); vmax = std::max<int>(vmax, c.v); }
    m.p.assign(h.comps.size(), {});
    for (size_t c = 0; c < m.p.size(); c++) {
        Plane& p = m.p[c]; const auto& k = h.comps[c]; bool il = h.scan.size() > 1;
        p.hs = hmax / k.h; p.vs = vmax / k.v;
        p.w = il ? int((h.width + 8 * hmax - 1) / (8 * hmax)) * k.h : int(k.bw);
        p.h = il ? int((h.height + 8 * vmax - 1) / (8 * vmax)) * k.v : int(k.bh);
        p.q = h.qt[k.tq]; p.b.assign(size_t(p.w) * p.h, Block{});
    }
}
// Chiama f(componente, x, y, mcu) nell'ordine del flusso.
template <class F> inline void walk(const Img& m, F f) {
    const auto& h = m.h;
    if (h.scan.size() == 1) { const Plane& p = m.p[h.scan[0]]; for (uint32_t i = 0; i < h.mcus; i++) f(h.scan[0], int(i % p.w), int(i / p.w), i); return; }
    int mx = m.p[h.scan[0]].w / h.comps[h.scan[0]].h;
    for (uint32_t i = 0; i < h.mcus; i++)
        for (int c : h.scan) { const auto& k = h.comps[c]; for (int y = 0; y < k.v; y++) for (int x = 0; x < k.h; x++) f(c, int(i % mx) * k.h + x, int(i / mx) * k.v + y, i); }
}
inline Bytes assemble(const Img& m) {
    const auto& h = m.h; Bytes out = m.head; jb::BitWriter w; int pred[4] = {0, 0, 0, 0}; uint32_t cur = 0, rst = 0, last = UINT32_MAX;
    auto flush = [&] { unsigned pad = (8 - w.total % 8) % 8; w.put(0xff, pad); Bytes s = w.finish(); jb::stuff(out, s); w.clear(); };
    walk(m, [&](int c, int x, int y, uint32_t mcu) {
        if (h.restart && mcu != last && mcu && mcu % h.restart == 0) { flush(); out.push_back(0xff); out.push_back(uint8_t(0xd0 + (rst++ & 7))); std::fill(pred, pred + 4, 0); }
        last = mcu; (void)cur; const Block& b = m.p[c].b[size_t(y) * m.p[c].w + x]; const auto& k = h.comps[c];
        jb::enc_dc(w, h.dc[k.td], b[0] - pred[c]); pred[c] = b[0]; jb::enc_ac(w, h.ac[k.ta], b);
    });
    flush(); out.insert(out.end(), m.tail.begin(), m.tail.end()); return out;
}
// false: non sequenziale Huffman, oppure la riscrittura non sarebbe identica.
inline bool decompose(const Bytes& d, Img& m, bool check = true) {
    try {
        m.h = jb::parse_header(d.data(), d.size()); if (m.h.progressive) return false;
        jb::Scan s = jb::decode_scan(m.h, d.data(), d.size()); layout(m);
        m.head.assign(d.begin(), d.begin() + m.h.scan_begin); m.tail.assign(d.begin() + s.scan_end, d.end());
        size_t n = 0; walk(m, [&](int c, int x, int y, uint32_t) { m.p[c].b[size_t(y) * m.p[c].w + x] = s.coef.at(n++); });
        return !check || assemble(m) == d;
    } catch (const std::exception&) { return false; }
}
// intestazione e coda compresse, eventualmente usando quelle della base come prefisso
inline void put_v(Bytes& o, uint64_t v) { while (v >= 128) { o.push_back(uint8_t(v) | 128); v >>= 7; } o.push_back(uint8_t(v)); }
inline uint64_t get_v(const uint8_t*& p) { uint64_t v = 0; for (int s = 0; s < 64; s += 7) { uint8_t b = *p++; v |= uint64_t(b & 127) << s; if (!(b & 128)) break; } return v; }
inline void put_z(Bytes& o, const Bytes& in, const Bytes* prefix = nullptr) {
    ZSTD_CCtx* c = ZSTD_createCCtx(); ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, 19);
    if (prefix) ZSTD_CCtx_refPrefix(c, prefix->data(), prefix->size());
    Bytes z(ZSTD_compressBound(in.size())); size_t n = ZSTD_compress2(c, z.data(), z.size(), in.data(), in.size()); ZSTD_freeCCtx(c);
    if (ZSTD_isError(n)) throw std::runtime_error("zstd"); put_v(o, in.size()); put_v(o, n); o.insert(o.end(), z.begin(), z.begin() + n);
}
inline Bytes get_z(const uint8_t*& p, const Bytes* prefix = nullptr) {
    size_t n = get_v(p), z = get_v(p); Bytes out(n); ZSTD_DCtx* d = ZSTD_createDCtx();
    if (prefix) ZSTD_DCtx_refPrefix(d, prefix->data(), prefix->size());
    size_t r = ZSTD_decompressDCtx(d, out.data(), n, p, z); ZSTD_freeDCtx(d); p += z; if (r != n) throw std::runtime_error("zstd"); return out;
}
inline void put_shell(Bytes& o, const Img& m, const Img* base) { Bytes a, b; if (base) a = base->head, b = base->tail; put_z(o, m.head, base ? &a : nullptr); put_z(o, m.tail, base ? &b : nullptr); }
inline void get_shell(const uint8_t*& p, Img& m, const Img* base) {
    m.head = get_z(p, base ? &base->head : nullptr); m.tail = get_z(p, base ? &base->tail : nullptr);
    m.h = jb::parse_header(m.head.data(), m.head.size()); layout(m);
}

inline Bytes slurp(const std::string& p) {
    int fd = open(p.c_str(), O_RDONLY); if (fd < 0) throw std::runtime_error("apertura");
    off_t n = lseek(fd, 0, SEEK_END); Bytes d(n); size_t got = 0;
    while (got < d.size()) { ssize_t r = pread(fd, d.data() + got, d.size() - got, got); if (r <= 0) throw std::runtime_error("lettura"); got += r; }
    close(fd); return d;
}
inline void spit(const std::string& p, const Bytes& d) { std::ofstream o(p, std::ios::binary); o.write((const char*)d.data(), d.size()); if (!o.good()) throw std::runtime_error("scrittura"); }
inline std::string sha(const Bytes& d) {
    uint8_t h[32]; SHA256(d.data(), d.size(), h); static const char* x = "0123456789abcdef"; std::string s;
    for (uint8_t b : h) { s += x[b >> 4]; s += x[b & 15]; } return s;
}
inline void parallel(size_t n, unsigned t, const std::function<void(size_t)>& f) {
    std::atomic<size_t> next{0}; std::vector<std::thread> th;
    for (unsigned k = 0; k < t; k++) th.emplace_back([&] { for (size_t i; (i = next++) < n;) f(i); });
    for (auto& x : th) x.join();
}
inline double cpu() { rusage u; getrusage(RUSAGE_SELF, &u); return u.ru_utime.tv_sec + u.ru_stime.tv_sec + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6; }
inline long rss() { rusage u; getrusage(RUSAGE_SELF, &u); return u.ru_maxrss / 1024; }

struct Rec { std::string sha, path; bool coded = false; int parent = -1; size_t orig = 0, stored = 0; int depth = 0; };
struct Store {
    std::string dir; std::vector<Rec> u; std::vector<int> items;   // items: file del manifesto -> distinto
    void read_src(const std::string& src) {
        std::ifstream f(src); std::map<std::string, int> at;
        for (std::string l; std::getline(f, l);) {
            size_t a = l.find('\t'); std::string h = l.substr(a + 1);
            auto it = at.find(h); if (it == at.end()) { it = at.emplace(h, int(u.size())).first; u.push_back({h, l.substr(0, a)}); }
            items.push_back(it->second);
        }
    }
    std::string bin(int i) const { return dir + "/" + std::to_string(i) + ".bin"; }
    void save() const { std::ofstream o(dir + "/list"); for (auto& r : u) o << r.coded << ' ' << r.parent << ' ' << r.stored << ' ' << r.depth << '\n'; }
    void load() { std::ifstream f(dir + "/list"); for (auto& r : u) f >> r.coded >> r.parent >> r.stored >> r.depth; }
};
// decode(i): coefficienti del distinto i (ricorsivo sulla catena)
using Decode = std::function<Img(const Store&, int)>;
inline Bytes serve(const Store& s, int i, const Decode& dec) { return s.u[i].coded ? assemble(dec(s, i)) : slurp(s.u[i].path); }

inline void report_pack(Store& s, double secs, size_t errors, const char* extra) {
    size_t S = 0, A = 0, no = 0, delta = 0; int maxd = 0; double sumd = 0;
    for (auto& r : s.u) { S += r.orig; A += r.stored; no += !r.coded; delta += r.parent >= 0; maxd = std::max(maxd, r.depth); sumd += r.depth; }
    s.save();
    printf("{\"distinti\":%zu,\"originali\":%zu,\"archivio\":%zu,\"non_convertiti\":%zu,\"con_base\":%zu,\"catena_media\":%.2f,\"catena_max\":%d,\"ritorno_diverso\":%zu,\"secondi\":%.1f,\"cpu_secondi\":%.1f,\"peak_rss_mib\":%ld%s}\n",
           s.u.size(), S, A, no, delta, sumd / s.u.size(), maxd, errors, secs, cpu(), rss(), extra);
}
inline int measure(const std::string& cmd, Store& s, const Decode& dec, unsigned arg) {
    s.load();
    if (cmd == "latency") {
        std::mt19937 g(42); std::vector<double> ms; size_t bad = 0;
        for (unsigned k = 0; k < arg; k++) {
            int i = s.items[g() % s.items.size()]; auto t = Clock::now(); Bytes d = serve(s, i, dec);
            ms.push_back(std::chrono::duration<double>(Clock::now() - t).count() * 1000); if (sha(d) != s.u[i].sha) bad++;
        }
        std::sort(ms.begin(), ms.end()); auto q = [&](double p) { return ms[std::min<size_t>(ms.size() - 1, size_t(p * ms.size()))]; };
        printf("{\"requests\":%u,\"errors\":%zu,\"p50_ms\":%.3f,\"p95_ms\":%.3f,\"p99_ms\":%.3f,\"peak_rss_mib\":%ld}\n", arg, bad, q(.5), q(.95), q(.99), rss());
    } else {
        std::atomic<size_t> bytes{0}, bad{0}; auto t0 = Clock::now();
        parallel(s.items.size(), arg, [&](size_t k) { int i = s.items[k]; Bytes d = serve(s, i, dec); if (sha(d) != s.u[i].sha) bad++; else bytes += d.size(); });
        double secs = std::chrono::duration<double>(Clock::now() - t0).count();
        printf("{\"files\":%zu,\"errors\":%zu,\"seconds\":%.3f,\"mib_s\":%.1f,\"cpu_seconds\":%.1f,\"peak_rss_mib\":%ld,\"threads\":%u}\n", s.items.size(), bad.load(), secs, bytes / 1048576.0 / secs, cpu(), rss(), arg);
    }
    return 0;
}

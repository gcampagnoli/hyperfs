// jpegbench: conviene condividere coefficienti DCT quantizzati fra JPEG, ricostruendo file identici al byte?
// Banco di prova in spazio utente, indipendente da HyperFS. Vedi README.md in questa cartella.
#include "jpeg.hpp"
#include <cstdio>
#include <jpeglib.h>
#include <openssl/sha.h>
#include <parallel/algorithm>
#include <sys/resource.h>
#include <fcntl.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <thread>
#include <unordered_map>

namespace fs = std::filesystem;
using namespace jb;
using Sha = std::array<uint8_t, 32>;
using Clock = std::chrono::steady_clock;
static double secs(Clock::time_point a) { return std::chrono::duration<double>(Clock::now() - a).count(); }
static unsigned THREADS = 16;

static Sha sha(const uint8_t* p, size_t n) { Sha s; SHA256(p, n, s.data()); return s; }
static std::string hex(const uint8_t* p, size_t n) { static const char* h = "0123456789abcdef"; std::string s; for (size_t i = 0; i < n; i++) { s += h[p[i] >> 4]; s += h[p[i] & 15]; } return s; }
static Bytes read_file(const std::string& p) {
    std::ifstream f(p, std::ios::binary); if (!f) throw std::runtime_error("non leggibile: " + p);
    return Bytes((std::istreambuf_iterator<char>(f)), {});
}
static uint64_t mix(uint64_t x) { x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 29; x *= 0xc4ceb9fe1a85ec53ULL; return x ^ x >> 32; }
static uint64_t hash_block(const Block& b, int from, uint64_t seed) {
    uint64_t w[16]; std::memcpy(w, b.data(), 128); if (from) w[0] &= ~0xffffULL;
    uint64_t h = seed ^ 0x9e3779b97f4a7c15ULL; for (int i = 0; i < 16; i++) h = mix(h ^ w[i]) + i; return h;
}
static void parallel(size_t n, const std::function<void(size_t, unsigned)>& f) {
    std::atomic<size_t> next{0}; std::vector<std::thread> t; std::mutex m; std::string err;
    for (unsigned k = 0; k < THREADS; k++) t.emplace_back([&, k] {
        for (size_t i; (i = next++) < n;) try { f(i, k); } catch (const std::exception& e) { std::lock_guard g(m); err = e.what(); }
    });
    for (auto& x : t) x.join();
    if (!err.empty()) throw std::runtime_error(err);
}

// ---------------------------------------------------------------- manifesto
struct Item { uint32_t id; std::string root, rel; uint64_t bytes; std::string sha, when; };
static std::string jstr(const std::string& s) { std::string o = "\""; for (unsigned char c : s) { if (c == '"' || c == '\\') { o += '\\'; o += c; } else if (c < 32) { char b[8]; snprintf(b, 8, "\\u%04x", c); o += b; } else o += c; } return o + "\""; }
static std::string jget(const std::string& l, const std::string& k) {
    size_t p = l.find("\"" + k + "\":"); if (p == std::string::npos) return ""; p += k.size() + 3;
    if (l[p] != '"') return l.substr(p, l.find_first_of(",}", p) - p);
    std::string o; for (p++; p < l.size() && l[p] != '"'; p++) { if (l[p] == '\\') { p++; if (l[p] == 'u') { o += char(std::stoi(l.substr(p + 1, 4), nullptr, 16)); p += 4; continue; } } o += l[p]; }
    return o;
}
static std::string exif_time(const Bytes& d, const Header& h) {          // DateTimeOriginal: prima data nel segmento Exif
    for (auto& s : h.segs) {
        if (s.marker != 0xe1 || s.len < 30 || memcmp(&d[s.off + 4], "Exif", 4)) continue;
        for (size_t i = s.off; i + 19 <= s.off + s.len; i++) {
            const char* p = (const char*)&d[i];
            if (p[4] == ':' && p[7] == ':' && p[10] == ' ' && p[13] == ':' && p[16] == ':' && isdigit(p[0]) && isdigit(p[18])) return std::string(p, 19);
        }
    }
    return "";
}
static void cmd_inventory(const std::string& root, const std::string& out) {
    std::vector<std::string> rel;
    for (auto& e : fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied))
        if (e.is_regular_file() && !e.is_symlink()) rel.push_back(fs::relative(e.path(), root).string());
    std::sort(rel.begin(), rel.end());
    std::vector<std::string> lines(rel.size());
    parallel(rel.size(), [&](size_t i, unsigned) {
        Bytes d = read_file(root + "/" + rel[i]); Sha s = sha(d.data(), d.size());
        std::string j = "{\"id\":" + std::to_string(i) + ",\"root\":" + jstr(root) + ",\"rel\":" + jstr(rel[i]) + ",\"bytes\":" + std::to_string(d.size()) + ",\"sha256\":\"" + hex(s.data(), 32) + "\"";
        try {
            Header h = parse_header(d.data(), d.size());
            std::string samp, q, ht; int scans = 0;
            for (auto& c : h.comps) { samp += std::to_string(c.h) + "x" + std::to_string(c.v) + " "; q += hex(sha((const uint8_t*)h.qt[c.tq].data(), 128).data(), 6) + " "; }
            for (auto& g : h.segs) if (g.marker == 0xc4) ht += hex(sha(&d[g.off], g.len).data(), 6) + " ";
            for (size_t k = 0; k + 1 < d.size(); k++) if (d[k] == 0xff && d[k + 1] == 0xda) scans++;   // include eventuali miniature
            j += ",\"width\":" + std::to_string(h.width) + ",\"height\":" + std::to_string(h.height) + ",\"components\":" + std::to_string(h.comps.size()) +
                 ",\"sampling\":\"" + samp + "\",\"progressive\":" + (h.progressive ? "true" : "false") + ",\"dqt\":\"" + q + "\",\"dht\":\"" + ht +
                 "\",\"sos_markers\":" + std::to_string(scans) + ",\"restart\":" + std::to_string(h.restart) + ",\"metadata_bytes\":" + std::to_string(h.meta_bytes) +
                 ",\"time\":" + jstr(exif_time(d, h)) + ",\"shot_group\":null,\"status\":\"ok\"";
        } catch (const std::exception& e) { j += ",\"status\":" + jstr(e.what()); }
        lines[i] = j + "}";
    });
    std::ofstream o(out); for (auto& l : lines) o << l << "\n";
    fprintf(stderr, "inventario: %zu file\n", lines.size());
}
static std::vector<Item> load_manifest(const std::string& p, const std::string& order, uint32_t limit) {
    std::ifstream f(p); if (!f) throw std::runtime_error("manifesto mancante");
    std::vector<Item> v;
    for (std::string l; std::getline(f, l);) v.push_back({uint32_t(std::stoul(jget(l, "id"))), jget(l, "root"), jget(l, "rel"), std::stoull(jget(l, "bytes")), jget(l, "sha256"), jget(l, "time")});
    if (order == "random") { std::mt19937 g(42); std::shuffle(v.begin(), v.end(), g); }
    else if (order == "time") std::stable_sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.when < b.when; });
    if (limit && limit < v.size()) v.resize(limit);
    return v;
}

// ---------------------------------------------------------------- varint e dizionario
static void put_v(Bytes& o, uint64_t v) { while (v >= 128) { o.push_back(uint8_t(v) | 128); v >>= 7; } o.push_back(uint8_t(v)); }
static uint64_t get_v(const uint8_t*& p, const uint8_t* e) { uint64_t v = 0; for (int s = 0; p < e && s < 64; s += 7) { uint8_t b = *p++; v |= uint64_t(b & 127) << s; if (!(b & 128)) return v; } throw std::runtime_error("varint troncato"); }
static void put_b(Bytes& o, const uint8_t* p, size_t n) { put_v(o, n); o.insert(o.end(), p, p + n); }

static Huff std_ac() {                              // tabella AC di luminanza standard, presa da libjpeg
    jpeg_compress_struct c{}; jpeg_error_mgr e; c.err = jpeg_std_error(&e); jpeg_create_compress(&c);
    c.image_width = c.image_height = 8; c.input_components = 1; c.in_color_space = JCS_GRAYSCALE; jpeg_set_defaults(&c);
    Huff h; h.build(c.ac_huff_tbl_ptrs[0]->bits + 1, c.ac_huff_tbl_ptrs[0]->huffval); jpeg_destroy_compress(&c); return h;
}
struct Dict { bool full = false; unsigned w = 1; std::vector<Block> e; bool seq = false; std::vector<uint32_t> off; Bytes spec; bool romp = false; };   // off: inizio voci (solo seq); spec: tabelle comuni (HS)
static size_t entries(const Dict& d) { return d.seq ? d.off.size() - 1 : d.e.size(); }
static Bytes dict_bytes(const Dict& d, const Huff& std) {
    if (!d.spec.empty()) return d.spec;
    BitWriter w; size_t next = 0;
    for (size_t i = 0; i < d.e.size(); i++) {
        if (d.seq && i == d.off[next]) { w.put(d.off[next + 1] - d.off[next], 8); next++; }
        if (d.full) w.put(uint32_t(d.e[i][0] + 32768), 16);
        enc_ac(w, std, d.e[i]);
    }
    return w.finish();
}
static unsigned width_for(size_t n) { return n > 1 ? std::bit_width(n - 1) : 1; }

// ---------------------------------------------------------------- ricetta di un JPEG
// dc+ac letterali o riferimenti; full = la voce sostituisce anche il DC.
using Lookup = std::unordered_map<uint64_t, uint32_t>;
struct Parsed { Header h; Scan s; };

static Bytes make_recipe(const Bytes& d, const Parsed& p, const Dict* dict, const Lookup* ids, bool classed, uint64_t* refs_out);
static Bytes rebuild(const uint8_t* p, const uint8_t* e, const Dict* dict) {
    size_t hl = get_v(p, e); const uint8_t* head = p; if (hl > size_t(e - p)) throw std::runtime_error("ricetta"); p += hl;
    size_t tl = get_v(p, e); const uint8_t* tail = p; if (tl > size_t(e - p)) throw std::runtime_error("ricetta"); p += tl;
    if (p >= e) throw std::runtime_error("ricetta");
    bool flag = *p++, full = dict && dict->full;
    Header h = parse_header(head, hl);
    Bytes out(head, head + hl); uint32_t niv = h.restart ? (h.mcus + h.restart - 1) / h.restart : 1;
    for (uint32_t v = 0; v < niv; v++) {
        size_t bl = get_v(p, e); if (bl > size_t(e - p)) throw std::runtime_error("ricetta");
        BitReader r(p, bl); const uint8_t* src = p; p += bl; BitWriter w; int pred[4] = {0, 0, 0, 0};
        if (dict && dict->seq) {
            const Huff& t = h.dc[h.comps[h.mcu_comp[0]].td]; size_t mb = h.mcu_comp.size();
            for (uint32_t m = mcus_in(h, v); m;) {
                bool isref = false;
                if (flag) isref = r.get(1); else if (r.peek(t.escape) == (1u << t.escape) - 1) { r.get(t.escape); isref = true; }
                const Block* e = nullptr; size_t nb = mb;
                if (isref) {
                    uint32_t id = r.get(dict->w); if (id >= entries(*dict)) throw std::runtime_error("ID fuori dizionario");
                    e = dict->e.data() + dict->off[id]; nb = dict->off[id + 1] - dict->off[id];
                    if (!nb || nb % mb || nb / mb > m) throw std::runtime_error("voce incoerente");
                }
                for (size_t x = 0; x < nb; x++) {
                    int c = h.mcu_comp[x % mb]; const Huff& dc = h.dc[h.comps[c].td]; const Huff& ac = h.ac[h.comps[c].ta];
                    if (e) { enc_dc(w, dc, e[x][0] - pred[c]); pred[c] = e[x][0]; enc_ac(w, ac, e[x]); }
                    else { size_t a = r.pos; Block b; pred[c] += dec_dc(r, dc); dec_ac(r, ac, b); w.copy(src, bl, a, r.pos); }
                }
                m -= uint32_t(nb / mb);
            }
        } else
        for (uint32_t m = mcus_in(h, v); m; m--)
            for (int c : h.mcu_comp) {
                const Comp& k = h.comps[c]; const Huff& dc = h.dc[k.td]; const Huff& ac = h.ac[k.ta];
                if (!full) { size_t a = r.pos; pred[c] += dec_dc(r, dc); w.copy(src, bl, a, r.pos); }
                const Huff& t = full ? dc : ac;
                bool isref = false;
                if (dict) { if (flag) isref = r.get(1); else if (r.peek(t.escape) == (1u << t.escape) - 1) { r.get(t.escape); isref = true; } }
                if (isref) {
                    uint32_t id = r.get(dict->w); if (id >= dict->e.size()) throw std::runtime_error("ID fuori dizionario");
                    const Block& b = dict->e[id];
                    if (full) { enc_dc(w, dc, b[0] - pred[c]); pred[c] = b[0]; }
                    enc_ac(w, ac, b);
                } else {
                    size_t a = r.pos; Block b; if (full) pred[c] += dec_dc(r, dc); dec_ac(r, ac, b); w.copy(src, bl, a, r.pos);
                }
            }
        unsigned pad = r.get(3); if (pad) w.put(r.get(pad), pad);
        Bytes b = w.finish();
        if (v) { out.push_back(0xff); out.push_back(uint8_t(0xd0 + ((v - 1) & 7))); }
        stuff(out, b);
    }
    out.insert(out.end(), tail, tail + tl);
    return out;
}

// ---------------------------------------------------------------- costruzione del dizionario
struct Cand { uint64_t h; uint32_t cost; bool operator<(const Cand& o) const { return h < o.h; } };
static uint64_t class_seed(const Header& h, int comp) {
    return mix((comp ? 2 : 1) ^ hash_block(Block{}, 0, 0) ^ uint64_t(sha((const uint8_t*)h.qt[h.comps[comp].tq].data(), 128)[0]) << 8);
}
static bool load_parsed(const Bytes& d, Parsed& p) {
    try { p.h = parse_header(d.data(), d.size()); p.s = decode_scan(p.h, d.data(), d.size()); } catch (const std::exception&) { return false; }
    Bytes back; for (size_t v = 0; v < p.s.iv.size(); v++) { if (v) { back.push_back(0xff); back.push_back(uint8_t(0xd0 + ((v - 1) & 7))); } stuff(back, p.s.iv[v]); }
    return back.size() == p.s.scan_end - p.h.scan_begin && !memcmp(back.data(), d.data() + p.h.scan_begin, back.size());
}
static Dict build_dict(const std::vector<const std::string*>& paths, bool full, bool classed, Lookup& ids, bool par) {
    unsigned nt = par ? THREADS : 1; std::vector<std::vector<Cand>> per(nt);
    auto each = [&](size_t n, const std::function<void(size_t, unsigned)>& f) { if (par) parallel(n, f); else for (size_t i = 0; i < n; i++) f(i, 0); };
    each(paths.size(), [&](size_t i, unsigned t) {
        Bytes d = read_file(*paths[i]); Parsed p; if (!load_parsed(d, p)) return;
        for (size_t k = 0; k < p.s.pos.size(); k++) {
            const BlockPos& q = p.s.pos[k]; uint32_t cost = q.end - (full ? q.start : q.dc_end);
            if (q.canonical && cost > 12) per[t].push_back({hash_block(p.s.coef[k], full ? 0 : 1, classed ? class_seed(p.h, q.comp) : 0), cost});
        }
    });
    std::vector<Cand> all; size_t tot = 0; for (auto& v : per) tot += v.size(); all.reserve(tot);
    for (auto& v : per) { all.insert(all.end(), v.begin(), v.end()); std::vector<Cand>().swap(v); }
    if (par) __gnu_parallel::sort(all.begin(), all.end()); else std::sort(all.begin(), all.end());
    // ammissione: risparmio sugli usi meno il costo della voce, iterando sulla larghezza degli ID
    unsigned w = 20; std::vector<uint64_t> keep;
    for (int it = 0; it < 4; it++) {
        keep.clear();
        for (size_t i = 0, j; i < all.size(); i = j) {
            uint64_t sum = 0; for (j = i; j < all.size() && all[j].h == all[i].h; j++) sum += all[j].cost;
            uint64_t n = j - i; if (n < 2) continue;
            if (int64_t(sum) - int64_t(n * (w + 16)) - int64_t(all[i].cost + (full ? 16 : 0)) > 0) keep.push_back(all[i].h);
        }
        unsigned nw = width_for(keep.size()); if (nw == w) break; w = nw;
    }
    std::vector<Cand>().swap(all);
    Dict d; d.full = full; d.w = width_for(keep.size()); d.e.resize(keep.size()); ids.clear(); ids.reserve(keep.size() * 2);
    for (uint32_t i = 0; i < keep.size(); i++) ids[keep[i]] = i;
    if (keep.empty()) return d;
    std::vector<std::atomic<uint8_t>> have(keep.size()); std::mutex m;
    each(paths.size(), [&](size_t i, unsigned) {
        Bytes f = read_file(*paths[i]); Parsed p; if (!load_parsed(f, p)) return;
        for (size_t k = 0; k < p.s.pos.size(); k++) {
            const BlockPos& q = p.s.pos[k]; if (!q.canonical) continue;
            auto x = ids.find(hash_block(p.s.coef[k], full ? 0 : 1, classed ? class_seed(p.h, q.comp) : 0));
            if (x == ids.end()) continue;
            if (have[x->second].load(std::memory_order_acquire)) continue;
            std::lock_guard g(m); if (!have[x->second]) { have[x->second] = 1; d.e[x->second] = p.s.coef[k]; if (!full) d.e[x->second][0] = 0; }
        }
    });
    return d;
}

#include "seq.hpp"
#include "huff.hpp"
#include "romp.hpp"
#include "pdf.hpp"

static Bytes make_recipe(const Bytes& d, const Parsed& p, const Dict* dict, const Lookup* ids, bool classed, uint64_t* refs_out) {
    if (dict && dict->seq) return make_recipe_seq(d, p, *dict, *ids, refs_out);
    const Header& h = p.h; const Scan& s = p.s; bool full = dict && dict->full;
    std::vector<uint32_t> ref(s.pos.size(), UINT32_MAX); size_t refs = 0; uint64_t esc_cost = 0;
    if (dict && !dict->e.empty()) for (size_t i = 0; i < s.pos.size(); i++) {
        const BlockPos& q = s.pos[i]; const Comp& c = h.comps[q.comp];
        if (!q.canonical) continue;
        const Huff& t = full ? h.dc[c.td] : h.ac[c.ta];
        uint32_t cost = q.end - (full ? q.start : q.dc_end);
        if (cost <= dict->w + 1) continue;
        uint64_t seed = classed ? mix((q.comp ? 2 : 1) ^ hash_block(Block{}, 0, 0) ^ uint64_t(sha((const uint8_t*)h.qt[c.tq].data(), 128)[0]) << 8) : 0;
        auto it = ids->find(hash_block(s.coef[i], full ? 0 : 1, seed));
        if (it == ids->end()) continue;
        const Block& e = dict->e[it->second];
        if (memcmp(e.data() + (full ? 0 : 1), s.coef[i].data() + (full ? 0 : 1), full ? 128 : 126)) continue;   // collisione
        if (cost <= dict->w + t.escape) continue;
        ref[i] = it->second; refs++; esc_cost += t.escape;
    }
    bool flag = s.pos.size() < esc_cost;             // 1 bit per blocco oppure codice di fuga per ogni riferimento
    Bytes o; put_b(o, d.data(), h.scan_begin); put_b(o, d.data() + s.scan_end, d.size() - s.scan_end);
    o.push_back(flag);
    size_t i = 0;
    for (uint32_t v = 0; v < s.iv.size(); v++) {
        BitWriter w; size_t last = 0; const Bytes& iv = s.iv[v];
        for (; i < s.pos.size() && s.pos[i].interval == v; i++) {
            const BlockPos& q = s.pos[i]; const Comp& c = h.comps[q.comp]; bool r = ref[i] != UINT32_MAX;
            const Huff& t = full ? h.dc[c.td] : h.ac[c.ta];
            if (!full) w.copy(iv.data(), iv.size(), q.start, q.dc_end);
            if (dict) { if (flag) w.put(r, 1); else if (r) w.put((1u << t.escape) - 1, t.escape); }
            if (r) w.put(ref[i], dict->w); else w.copy(iv.data(), iv.size(), full ? q.start : q.dc_end, q.end);
            last = q.end;
        }
        unsigned pad = unsigned(iv.size() * 8 - last);
        w.put(pad, 3); BitReader rd(iv.data(), iv.size()); rd.pos = last; if (pad) w.put(rd.get(pad), pad);
        Bytes b = w.finish(); put_b(o, b.data(), b.size());
    }
    if (refs_out) *refs_out = refs;
    return o;
}

// ---------------------------------------------------------------- archivio
// "JPB1" | dizionari | chunk | indice dei file | payload. Un solo file autonomo.
enum Method : uint8_t { RAW = 0, RECIPE = 1, CHUNKS = 2, HUFF = 3, ROMP = 4, PDF = 5 };
struct Entry { std::string name; uint64_t size; Sha sh; uint8_t method; uint32_t dict; uint64_t off, len; };
struct Account { uint64_t payload = 0, dicts = 0, chunk_data = 0, index = 0, total = 0, fallback_files = 0, fallback_bytes = 0, refs = 0, entries = 0, unsupported = 0, unsupported_bytes = 0; };

struct Variant { std::string name; int kind; bool dict = false, full = false, classed = false; std::string scope = "all"; size_t block = 0; bool seq = false; };
static Variant variant(const std::string& n) {
    Variant v{n, 0};
    if (n == "B1") v.kind = 1;
    else if (n == "H") v.kind = 8;
    else if (n == "HS") v.kind = 9;
    else if (n == "R" || n == "R8") { v.kind = 10; v.block = n == "R" ? 20 : 8; }
    else if (n == "P" || n == "PR" || n == "PR8") { v.kind = 11; v.block = n == "P" ? 0 : n == "PR" ? 20 : 8; }      // PDF scomposti
    else if (n == "B2") v.kind = 2;
    else if (n == "B3-4k" || n == "B3-64k") { v.kind = 3; v.block = n == "B3-4k" ? 4096 : 65536; }
    else if (n == "D0") { v.kind = 4; v.scope = "none"; }
    else if (n == "D1") { v.kind = 4; v.dict = v.full = true; v.scope = "file"; }
    else if (n == "D2") { v.kind = 4; v.dict = v.full = true; }
    else if (n == "D7") v.kind = 7;
    else if (n == "D6" || n == "D6-file") { v.kind = 4; v.dict = v.full = v.seq = true; if (n == "D6-file") v.scope = "file"; }
    else if (n.rfind("D3", 0) == 0) {
        v.kind = 4; v.dict = true;
        if (n == "D3-file") v.scope = "file"; else if (n == "D3-dir") v.scope = "dir"; else if (n == "D3-1M") v.scope = "1"; else if (n == "D3-8M") v.scope = "8";
        else if (n == "D3-32M") v.scope = "32"; else if (n == "D3-dqt") v.classed = true; else if (n != "D3") throw std::runtime_error("variante sconosciuta");
    } else throw std::runtime_error("variante sconosciuta");
    return v;
}

static std::vector<std::pair<size_t, size_t>> split_segments(const Bytes& d) {   // B2: segmenti originali
    std::vector<std::pair<size_t, size_t>> out;
    try {
        Header h = parse_header(d.data(), d.size()); size_t end = 0;
        for (auto& s : h.segs) { out.push_back({s.off, s.len}); end = s.off + s.len; }
        size_t e = d.size(); for (size_t i = d.size() - 1; i > end; i--) if (d[i - 1] == 0xff && d[i] == 0xd9) { e = i - 1; break; }
        out.push_back({end, e - end}); if (e < d.size()) out.push_back({e, d.size() - e});
    } catch (const std::exception&) { out = {{0, d.size()}}; }
    return out;
}

static void cmd_pack(const std::vector<Item>& items, const Variant& v, const std::string& out, const std::vector<Item>* dict_from) {
    auto t0 = Clock::now(); Huff std = std_ac();
    std::vector<std::string> path; for (auto& it : items) path.push_back(it.root + "/" + it.rel);
    std::map<std::string, size_t> first; std::vector<size_t> uniq, canon(items.size());
    for (size_t i = 0; i < items.size(); i++) { auto [f, fresh] = first.try_emplace(items[i].sha, i); canon[i] = v.kind == 0 ? i : f->second; if (canon[i] == i) uniq.push_back(i); }
    std::vector<Bytes> payload(items.size()); std::vector<uint8_t> method(items.size(), RAW); std::vector<uint32_t> did(items.size(), 0);
    std::vector<Bytes> dictblob; std::vector<uint8_t> dictfull, dictw; std::vector<uint32_t> dictn;
    std::vector<Bytes> chunks; Account a; double t_dict = 0; std::mutex am;

    auto add_dict = [&](const Dict& d) { Bytes b = dict_bytes(d, std); a.entries += entries(d); dictblob.push_back(std::move(b)); dictfull.push_back(d.romp ? 4 : !d.spec.empty() ? 3 : d.seq ? 2 : d.full); dictw.push_back(uint8_t(d.w)); dictn.push_back(uint32_t(entries(d))); return uint32_t(dictblob.size()); };
    auto finish_file = [&](size_t i, const Bytes& d, Bytes&& r, uint32_t dict, uint64_t refs) {
        if (r.size() < d.size()) { payload[i] = std::move(r); method[i] = RECIPE; did[i] = dict; }
        else payload[i] = d;
        std::lock_guard g(am); a.refs += method[i] == RECIPE ? refs : 0;
    };

    if (v.kind == 1) parallel(uniq.size(), [&](size_t k, unsigned) { payload[uniq[k]] = read_file(path[uniq[k]]); });
    else if (v.kind == 2 || v.kind == 3) {
        std::map<std::pair<Sha, size_t>, uint32_t> seen;
        for (size_t i : uniq) {
            Bytes d = read_file(path[i]);
            std::vector<std::pair<size_t, size_t>> parts;
            if (v.kind == 2) parts = split_segments(d); else for (size_t o = 0; o < d.size(); o += v.block) parts.push_back({o, std::min(v.block, d.size() - o)});
            for (auto [o, n] : parts) {
                auto [it, fresh] = seen.try_emplace({sha(d.data() + o, n), n}, uint32_t(chunks.size()));
                if (fresh) chunks.emplace_back(d.begin() + o, d.begin() + o + n);
                put_v(payload[i], it->second);
            }
            method[i] = CHUNKS;
        }
    } else if (v.kind == 8 || v.kind == 9) {
        Tables shared; uint32_t sid = 0;
        if (v.kind == 9) {
            std::vector<std::string> src; std::set<std::string> once;
            if (dict_from) { for (auto& it : *dict_from) if (once.insert(it.sha).second) src.push_back(it.root + "/" + it.rel); }
            else for (size_t i : uniq) src.push_back(path[i]);
            std::vector<Freq> per(THREADS, Freq{});
            parallel(src.size(), [&](size_t k, unsigned t) { Bytes d = read_file(src[k]); Parsed p; if (load_parsed(d, p)) count_file(per[t], p); });
            Freq f{}; for (auto& x : per) for (int t = 0; t < 4; t++) for (int i = 0; i < 256; i++) f[t][i] += x[t][i];
            // ogni simbolo lecito ha un codice, anche se la sorgente non lo contiene
            for (int t = 0; t < 4; t += 2) { for (int i = 0; i < 16; i++) f[t][i]++; for (int r = 0; r < 16; r++) for (int z = 1; z < 16; z++) f[t + 1][r << 4 | z]++; f[t + 1][0]++; f[t + 1][0xf0]++; }
            Dict d; d.spec = table_specs(f); d.w = 0; load_tables(d.spec.data(), d.spec.data() + d.spec.size(), shared); sid = add_dict(d);
        }
        parallel(uniq.size(), [&](size_t k, unsigned) {
            size_t i = uniq[k]; Bytes d = read_file(path[i]); Parsed p;
            if (!load_parsed(d, p)) { std::lock_guard g(am); a.unsupported++; a.unsupported_bytes += d.size(); payload[i] = d; return; }
            Bytes r = make_recipe_huff(d, p, sid ? &shared : nullptr);
            if (r.size() >= d.size() || r == d) { payload[i] = std::move(d); return; }
            if (rebuild_huff(r.data(), r.data() + r.size(), sid ? &shared : nullptr) != d) throw std::runtime_error("ricostruzione diversa: id " + std::to_string(items[i].id));
            payload[i] = std::move(r); method[i] = HUFF; did[i] = sid;
        });
    } else if (v.kind == 10) {
        std::vector<std::string> src; std::set<std::string> once;
        if (dict_from) { for (auto& it : *dict_from) if (once.insert(it.sha).second) src.push_back(it.root + "/" + it.rel); }
        else for (size_t i : uniq) src.push_back(path[i]);
        auto td = Clock::now(); Dict d; d.romp = true; d.w = 0; d.spec = train_model(src.size(), [&](size_t i) { return read_file(src[i]); }, unsigned(v.block)); t_dict = secs(td);
        auto model = load_model(d.spec.data(), d.spec.data() + d.spec.size()); uint32_t sid = add_dict(d);
        parallel(uniq.size(), [&](size_t k, unsigned) {
            size_t i = uniq[k]; Bytes f = read_file(path[i]); Parsed p;
            if (!load_parsed(f, p)) { std::lock_guard g(am); a.unsupported++; a.unsupported_bytes += f.size(); payload[i] = f; return; }
            Bytes r = make_recipe_romp(f, p, *model);
            if (r.size() >= f.size() || r == f) { payload[i] = std::move(f); return; }
            if (rebuild_romp(r.data(), r.data() + r.size(), *model) != f) throw std::runtime_error("ricostruzione diversa: id " + std::to_string(items[i].id));
            payload[i] = std::move(r); method[i] = ROMP; did[i] = sid;
        });
    } else if (v.kind == 11) {
        // PDF scomposto: ogni flusso JPEG distinto si tiene una volta sola (originale o in variante R) fra i segmenti
        std::map<Sha, uint32_t> seen; std::vector<Bytes> streams;
        std::vector<std::vector<std::pair<size_t, size_t>>> cuts(items.size()); std::vector<std::vector<uint32_t>> ref(items.size());
        parallel(uniq.size(), [&](size_t k, unsigned) {
            size_t i = uniq[k]; Bytes d = read_file(path[i]); cuts[i] = pdf_jpegs(d);
            for (auto [o, n] : cuts[i]) {
                Sha s = sha(d.data() + o, n); std::lock_guard g(am);
                auto [it, fresh] = seen.try_emplace(s, uint32_t(streams.size()));
                if (fresh) streams.emplace_back(d.begin() + o, d.begin() + o + n);
                ref[i].push_back(it->second); a.refs++;
            }
        });
        a.entries = streams.size();
        std::vector<uint8_t> isr(streams.size(), 0); std::unique_ptr<Model> model; uint32_t sid = 0;
        if (v.block && !streams.empty()) {
            std::vector<Bytes> ext;
            if (dict_from) { std::set<Sha> once; for (auto& it : *dict_from) { Bytes d = read_file(it.root + "/" + it.rel); for (auto [o, n] : pdf_jpegs(d)) if (once.insert(sha(d.data() + o, n)).second) ext.emplace_back(d.begin() + o, d.begin() + o + n); } }
            const std::vector<Bytes>& src = dict_from ? ext : streams;
            auto td = Clock::now(); Dict d; d.romp = true; d.w = 0; d.spec = train_model(src.size(), [&](size_t i) { return src[i]; }, unsigned(v.block)); t_dict = secs(td);
            model = load_model(d.spec.data(), d.spec.data() + d.spec.size()); sid = add_dict(d); a.entries = streams.size();
        }
        uint64_t raw_streams = 0, raw_bytes = 0, stream_bytes = 0; for (auto& s : streams) stream_bytes += s.size();
        parallel(streams.size(), [&](size_t k, unsigned) {
            if (!model) return;
            Bytes& f = streams[k]; Parsed p;
            if (!load_parsed(f, p)) { std::lock_guard g(am); raw_streams++; raw_bytes += f.size(); return; }
            Bytes r = make_recipe_romp(f, p, *model);
            if (r.size() >= f.size() || r == f) { std::lock_guard g(am); raw_streams++; raw_bytes += f.size(); return; }
            if (rebuild_romp(r.data(), r.data() + r.size(), *model) != f) throw std::runtime_error("ricostruzione diversa: flusso " + std::to_string(k));
            f = std::move(r); isr[k] = 1;
        });
        a.unsupported = raw_streams; a.unsupported_bytes = raw_bytes;
        parallel(uniq.size(), [&](size_t k, unsigned) {
            size_t i = uniq[k]; Bytes d = read_file(path[i]);
            if (cuts[i].empty()) { payload[i] = std::move(d); return; }
            Bytes r; put_v(r, cuts[i].size()); size_t last = 0;
            for (size_t j = 0; j < cuts[i].size(); j++) {
                auto [o, n] = cuts[i][j];
                put_b(r, d.data() + last, o - last); put_v(r, uint64_t(ref[i][j]) << 1 | isr[ref[i][j]]); last = o + n;
            }
            put_b(r, d.data() + last, d.size() - last);
            payload[i] = std::move(r); method[i] = PDF; did[i] = sid;
        });
        chunks = std::move(streams);
        fprintf(stderr, "{\"variant\":\"%s\",\"streams\":%zu,\"unique_streams\":%zu,\"stream_bytes\":%lu,\"raw_streams\":%lu,\"raw_stream_bytes\":%lu}\n",
                v.name.c_str(), size_t(a.refs), chunks.size(), stream_bytes, v.block ? raw_streams : chunks.size(), v.block ? raw_bytes : stream_bytes);
    } else {
        // gruppi di ambito: tutta la raccolta, cartella, N MiB consecutivi o singolo file
        std::vector<std::vector<size_t>> groups; 
        if (v.scope == "all") groups = {uniq};
        else if (v.scope == "dir") { std::map<std::string, std::vector<size_t>> m; for (size_t i : uniq) m[fs::path(path[i]).parent_path().string()].push_back(i); for (auto& [k, g] : m) groups.push_back(g); }
        else if (v.scope == "file" || v.scope == "none") for (size_t i : uniq) groups.push_back({i});
        else { uint64_t lim = std::stoull(v.scope) << 20, cur = lim; for (size_t i : uniq) { if (cur >= lim) { groups.push_back({}); cur = 0; } groups.back().push_back(i); cur += items[i].bytes; } }
        auto one = [&](size_t i, const Dict* dict, const Lookup* ids, uint32_t dictid) {
            Bytes d = read_file(path[i]); Parsed p;
            if (!load_parsed(d, p)) { static std::mutex m; std::lock_guard g(m); a.unsupported++; a.unsupported_bytes += d.size(); payload[i] = d; return; }
            if (dict && dict->e.empty()) { dict = nullptr; dictid = 0; }
            uint64_t refs = 0; Bytes r = make_recipe(d, p, dict, ids, v.classed, &refs);
            if (rebuild(r.data(), r.data() + r.size(), dict) != d) throw std::runtime_error("ricostruzione diversa: id " + std::to_string(items[i].id));
            finish_file(i, d, std::move(r), dictid, refs);
        };
        bool small = groups.size() >= THREADS * 2;       // molti gruppi: un gruppo per thread
        std::vector<Dict> gd(groups.size()); std::vector<Lookup> gi(groups.size());
        auto make = [&](size_t g, bool par) {
            std::vector<const std::string*> src;
            if (dict_from) { static std::vector<std::string> ext; ext.clear(); std::set<std::string> once; for (auto& it : *dict_from) if (once.insert(it.sha).second) ext.push_back(it.root + "/" + it.rel); for (auto& s : ext) src.push_back(&s); }
            else for (size_t i : groups[g]) src.push_back(&path[i]);
            gd[g] = v.seq ? build_seq(src, gi[g], par) : build_dict(src, v.full, v.classed, gi[g], par);
        };
        if (v.kind == 7) {
            // per file il meno costoso fra originale, dizionario locale e dizionario comune (costi condivisi contati)
            Lookup ids; std::vector<const std::string*> src; for (size_t i : uniq) src.push_back(&path[i]);
            Dict shared = build_dict(src, false, false, ids, true); uint32_t sid = shared.e.empty() ? 0 : add_dict(shared);
            Lookup sids; Dict seqs = build_seq(src, sids, true); uint32_t qid = seqs.e.empty() ? 0 : add_dict(seqs);
            parallel(uniq.size(), [&](size_t k, unsigned) {
                size_t i = uniq[k]; Bytes d = read_file(path[i]); Parsed p; if (!load_parsed(d, p)) { std::lock_guard g(am); a.unsupported++; a.unsupported_bytes += d.size(); payload[i] = d; return; }
                uint64_t r1 = 0, r2 = 0; Bytes x = make_recipe(d, p, sid ? &shared : nullptr, &ids, false, &r1);
                Lookup li; Dict local = build_dict({&path[i]}, false, false, li, false); Bytes y = make_recipe(d, p, &local, &li, false, &r2);
                size_t ly = y.size() + dict_bytes(local, std).size() + 42;
                if (!local.e.empty() && ly < x.size() && ly < d.size()) { std::lock_guard g(am); uint32_t id = add_dict(local); payload[i] = std::move(y); method[i] = RECIPE; did[i] = id; a.refs += r2; }
                else finish_file(i, d, std::move(x), sid, r1);
                if (qid) { uint64_t r3 = 0; Bytes z = make_recipe(d, p, &seqs, &sids, false, &r3); if (z.size() < payload[i].size()) { std::lock_guard g(am); payload[i] = std::move(z); method[i] = RECIPE; did[i] = qid; a.refs += r3; } }
            });
        } else if (!v.dict) parallel(uniq.size(), [&](size_t k, unsigned) { one(uniq[k], nullptr, nullptr, 0); });
        else if (small) {
            std::mutex m;
            parallel(groups.size(), [&](size_t g, unsigned) {
                make(g, false); uint32_t id = 0; if (!gd[g].e.empty()) { std::lock_guard l(m); id = add_dict(gd[g]); }
                for (size_t i : groups[g]) one(i, &gd[g], &gi[g], id);
                gd[g] = Dict{}; Lookup().swap(gi[g]);
            });
        } else for (size_t g = 0; g < groups.size(); g++) {
            auto td = Clock::now(); make(g, true); t_dict += secs(td); uint32_t id = gd[g].e.empty() ? 0 : add_dict(gd[g]);
            parallel(groups[g].size(), [&](size_t k, unsigned) { one(groups[g][k], &gd[g], &gi[g], id); });
            gd[g] = Dict{}; Lookup().swap(gi[g]);
        }
    }

    auto tw = Clock::now();
    Bytes head{'J', 'P', 'B', '1'};
    put_v(head, dictblob.size());
    for (size_t k = 0; k < dictblob.size(); k++) {
        head.push_back(dictfull[k]); head.push_back(dictw[k]); put_v(head, dictn[k]); put_b(head, dictblob[k].data(), dictblob[k].size());
        Sha s = sha(dictblob[k].data(), dictblob[k].size()); head.insert(head.end(), s.begin(), s.end());
        a.dicts += dictblob[k].size();
    }
    put_v(head, chunks.size()); for (auto& c : chunks) put_v(head, c.size());
    for (auto& c : chunks) a.chunk_data += c.size();
    put_v(head, items.size());
    uint64_t off = 0; std::vector<uint64_t> offs(items.size());
    for (size_t i : uniq) { offs[i] = off; off += payload[i].size(); a.payload += payload[i].size(); if (v.kind >= 4 && method[i] == RAW) { a.fallback_files++; a.fallback_bytes += payload[i].size(); } }
    for (size_t i = 0; i < items.size(); i++) {
        size_t c = canon[i]; const std::string& n = items[i].rel;
        put_b(head, (const uint8_t*)n.data(), n.size()); put_v(head, items[i].bytes);
        for (int k = 0; k < 32; k++) head.push_back(uint8_t(std::stoi(items[i].sha.substr(2 * k, 2), nullptr, 16)));
        head.push_back(method[c]); put_v(head, did[c]); put_v(head, offs[c]); put_v(head, payload[c].size());
    }
    std::ofstream o(out, std::ios::binary);
    o.write((char*)head.data(), head.size());
    for (auto& c : chunks) o.write((char*)c.data(), c.size());
    for (size_t i : uniq) o.write((char*)payload[i].data(), payload[i].size());
    o.close(); if (!o) throw std::runtime_error("scrittura fallita");
    a.total = fs::file_size(out); a.index = a.total - a.payload - a.dicts - a.chunk_data;
    uint64_t S = 0, Su = 0; for (auto& it : items) S += it.bytes; for (size_t i : uniq) Su += items[i].bytes;
    rusage ru; getrusage(RUSAGE_SELF, &ru);
    printf("{\"variant\":\"%s\",\"files\":%zu,\"unique\":%zu,\"S\":%lu,\"S_unique\":%lu,\"A\":%lu,\"payload\":%lu,\"dicts\":%lu,\"chunks\":%lu,\"index\":%lu,"
           "\"entries\":%lu,\"refs\":%lu,\"fallback_files\":%lu,\"fallback_bytes\":%lu,\"unsupported_files\":%lu,\"unsupported_bytes\":%lu,"
           "\"seconds\":%.2f,\"dict_seconds\":%.2f,\"write_seconds\":%.2f,\"cpu_seconds\":%.1f,\"peak_rss_mib\":%ld,\"threads\":%u}\n",
           v.name.c_str(), items.size(), uniq.size(), S, Su, a.total, a.payload, a.dicts, a.chunk_data, a.index, a.entries, a.refs,
           a.fallback_files, a.fallback_bytes, a.unsupported, a.unsupported_bytes, secs(t0), t_dict, secs(tw),
           ru.ru_utime.tv_sec + ru.ru_stime.tv_sec + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6, ru.ru_maxrss / 1024, THREADS);
}

struct Archive {
    int fd = -1; std::vector<Dict> dicts; std::vector<std::shared_ptr<Tables>> tables; std::vector<std::shared_ptr<Model>> models; std::vector<bool> bad; std::vector<std::pair<uint64_t, uint32_t>> chunks; std::vector<Entry> files; uint64_t base = 0, head_bytes = 0;
    ~Archive() { if (fd >= 0) close(fd); }
    void open(const std::string& p, bool ignore_bad) {
        fd = ::open(p.c_str(), O_RDONLY); if (fd < 0) throw std::runtime_error("archivio");
        size_t total = fs::file_size(p), have = std::min<size_t>(total, 1 << 20); Bytes h(have); pread_all(h.data(), have, 0);
        for (;;) {
            try { parse(h, ignore_bad); return; }
            catch (const std::out_of_range&) { if (have == total) throw std::runtime_error("indice troncato"); size_t nh = std::min(total, have * 4); h.resize(nh); pread_all(h.data() + have, nh - have, have); have = nh; }
        }
    }
    void pread_all(uint8_t* b, size_t n, uint64_t off) const { while (n) { ssize_t r = pread(fd, b, n, off); if (r <= 0) throw std::runtime_error("lettura"); b += r; off += r; n -= r; } }
    void parse(const Bytes& h, bool ignore_bad) {
        dicts.clear(); tables.clear(); models.clear(); bad.clear(); chunks.clear(); files.clear();
        const uint8_t* p = h.data(); const uint8_t* e = p + h.size();
        auto need = [&](size_t n) { if (size_t(e - p) < n) throw std::out_of_range("corto"); };
        auto vv = [&] { try { return get_v(p, e); } catch (const std::runtime_error&) { throw std::out_of_range("corto"); } };
        need(4); if (memcmp(p, "JPB1", 4)) throw std::runtime_error("formato"); p += 4;
        Huff std = std_ac();
        for (uint64_t n = vv(), k = 0; k < n; k++) {
            need(2); Dict d; bool huf = p[0] == 3, rom = p[0] == 4; d.seq = p[0] == 2; d.full = p[0] != 0; d.w = p[1]; p += 2; uint64_t ne = vv(), bl = vv(); need(bl + 32);
            bool ok = !memcmp(sha(p, bl).data(), p + bl, 32);
            if (!ok && !ignore_bad) throw std::runtime_error("dizionario " + std::to_string(k) + " corrotto (SHA-256)");
            tables.emplace_back(); models.emplace_back();
            if (rom) {
                try { models.back() = load_model(p, p + bl); } catch (const std::exception&) { if (ok) throw; }
                p += bl + 32; dicts.push_back(std::move(d)); bad.push_back(!ok); continue;
            }
            if (huf) {
                tables.back() = std::make_shared<Tables>();
                try { load_tables(p, p + bl, *tables.back()); } catch (const std::exception&) { if (ok) throw; tables.back().reset(); }      // tabelle illeggibili: i file falliscono
                p += bl + 32; dicts.push_back(std::move(d)); bad.push_back(!ok); continue;
            }
            BitReader r(p, bl);
            try {
                if (d.seq) d.off.push_back(0);
                for (uint64_t x = 0; x < ne; x++) {
                    unsigned nb = d.seq ? r.get(8) : 1;
                    for (unsigned y = 0; y < nb; y++) { Block b{}; if (d.full) b[0] = int16_t(int(r.get(16)) - 32768); dec_ac(r, std, b); d.e.push_back(b); }
                    if (d.seq) d.off.push_back(uint32_t(d.e.size()));
                }
            }
            catch (const std::exception&) { if (ok) throw; }
            p += bl + 32; dicts.push_back(std::move(d)); bad.push_back(!ok);
        }
        uint64_t nc = vv(), off = 0; for (uint64_t k = 0; k < nc; k++) { uint64_t l = vv(); chunks.push_back({off, uint32_t(l)}); off += l; }
        uint64_t nf = vv();
        for (uint64_t k = 0; k < nf; k++) {
            Entry f; uint64_t nl = vv(); need(nl); f.name.assign((const char*)p, nl); p += nl; f.size = vv(); need(32); memcpy(f.sh.data(), p, 32); p += 32;
            need(1); f.method = *p++; f.dict = uint32_t(vv()); f.off = vv(); f.len = vv(); files.push_back(std::move(f));
        }
        head_bytes = p - h.data(); base = head_bytes + off;
    }
    Bytes extract(size_t i, uint64_t* read_bytes = nullptr) const {
        const Entry& f = files[i]; Bytes pl(f.len); pread_all(pl.data(), f.len, base + f.off); uint64_t rd = f.len; Bytes o;
        if (f.method == RAW) o = std::move(pl);
        else if (f.method == CHUNKS) {
            const uint8_t* p = pl.data(); const uint8_t* e = p + pl.size();
            while (p < e) { uint64_t id = get_v(p, e); if (id >= chunks.size()) throw std::runtime_error("chunk"); size_t at = o.size(); o.resize(at + chunks[id].second); pread_all(o.data() + at, chunks[id].second, head_bytes + chunks[id].first); rd += chunks[id].second; }
        } else if (f.method == ROMP) {
            if (!f.dict || f.dict > dicts.size() || !models[f.dict - 1]) throw std::runtime_error("modello");
            o = rebuild_romp(pl.data(), pl.data() + pl.size(), *models[f.dict - 1]);
        } else if (f.method == PDF) {
            const uint8_t* p = pl.data(); const uint8_t* e = p + pl.size();
            auto copy = [&] { uint64_t l = get_v(p, e); if (l > size_t(e - p)) throw std::runtime_error("ricetta PDF"); o.insert(o.end(), p, p + l); p += l; };
            for (uint64_t n = get_v(p, e), j = 0; j < n; j++) {
                copy(); uint64_t x = get_v(p, e), id = x >> 1; if (id >= chunks.size()) throw std::runtime_error("flusso");
                Bytes c(chunks[id].second); pread_all(c.data(), c.size(), head_bytes + chunks[id].first); rd += c.size();
                if (x & 1) {
                    if (!f.dict || f.dict > dicts.size() || !models[f.dict - 1]) throw std::runtime_error("modello");
                    c = rebuild_romp(c.data(), c.data() + c.size(), *models[f.dict - 1]);
                }
                o.insert(o.end(), c.begin(), c.end());
                if (o.size() > f.size) throw std::runtime_error("ricetta PDF");
            }
            copy();
        } else if (f.method == HUFF) {
            if (f.dict > dicts.size() || (f.dict && !tables[f.dict - 1])) throw std::runtime_error("tabelle");
            o = rebuild_huff(pl.data(), pl.data() + pl.size(), f.dict ? tables[f.dict - 1].get() : nullptr);
        } else {
            if (f.dict > dicts.size()) throw std::runtime_error("dizionario");
            o = rebuild(pl.data(), pl.data() + pl.size(), f.dict ? &dicts[f.dict - 1] : nullptr);
        }
        if (read_bytes) *read_bytes = rd;
        return o;
    }
};

static void cmd_unpack(const std::string& arc, const std::string& out, bool ignore_bad, bool nowrite) {
    auto t0 = Clock::now(); Archive a; a.open(arc, ignore_bad); double topen = secs(t0);
    std::atomic<uint64_t> bytes{0}, fail{0}, shans{0};
    auto t1 = Clock::now();
    parallel(a.files.size(), [&](size_t i, unsigned) {
        try {
            Bytes d = a.extract(i); auto s = Clock::now(); bool ok = d.size() == a.files[i].size && sha(d.data(), d.size()) == a.files[i].sh;
            shans += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - s).count();
            if (!ok) { fail++; return; }
            bytes += d.size();
            if (!nowrite) { fs::path p = fs::path(out) / a.files[i].name; fs::create_directories(p.parent_path()); std::ofstream f(p, std::ios::binary); f.write((char*)d.data(), d.size()); }
        } catch (const std::exception&) { fail++; }
    });
    double t = secs(t1); rusage ru; getrusage(RUSAGE_SELF, &ru);
    printf("{\"files\":%zu,\"bytes\":%lu,\"errors\":%lu,\"open_seconds\":%.3f,\"extract_seconds\":%.3f,\"sha_cpu_seconds\":%.3f,\"mib_s\":%.1f,\"peak_rss_mib\":%ld,\"threads\":%u}\n",
           a.files.size(), bytes.load(), fail.load(), topen, t, shans.load() / 1e9, bytes / 1048576.0 / t, ru.ru_maxrss / 1024, THREADS);
}

static void cmd_verify(const std::vector<Item>& items, const std::string& dir) {
    std::atomic<uint64_t> bad{0};
    parallel(items.size(), [&](size_t i, unsigned) {
        std::string q = dir + "/" + items[i].rel;
        if (!fs::exists(q)) { bad++; return; }
        Bytes a = read_file(items[i].root + "/" + items[i].rel), b = read_file(q);
        Sha s = sha(b.data(), b.size());
        if (a != b || hex(s.data(), 32) != items[i].sha) { size_t k = 0; while (k < a.size() && k < b.size() && a[k] == b[k]) k++; bad++; fprintf(stderr, "diverso: id %u dal byte %zu\n", items[i].id, k); }
    });
    size_t n = 0; for (auto& e : fs::recursive_directory_iterator(dir)) n += e.is_regular_file();
    printf("{\"verified\":%zu,\"different_or_missing\":%lu,\"restored_files\":%zu}\n", items.size(), bad.load(), n);
    if (bad || n != items.size()) exit(1);
}

static void cmd_latency(const std::string& arc, unsigned n, bool reopen, bool cold) {
    Archive a; a.open(arc, false); std::mt19937 g(42); std::vector<double> ms; uint64_t rd = 0, ret = 0; std::set<size_t> distinct;
    for (unsigned k = 0; k < n; k++) {
        size_t i = g() % a.files.size(); distinct.insert(i); uint64_t r = 0; Bytes d;
        if (cold) posix_fadvise(a.fd, 0, 0, POSIX_FADV_DONTNEED);      // solo le pagine di questo archivio
        auto t = Clock::now();
        if (reopen) { Archive b; b.open(arc, false); d = b.extract(i, &r); r += b.head_bytes; } else d = a.extract(i, &r);
        ms.push_back(secs(t) * 1000); rd += r; ret += d.size();
    }
    std::sort(ms.begin(), ms.end()); auto q = [&](double p) { return ms[std::min<size_t>(ms.size() - 1, size_t(p * ms.size()))]; };
    printf("{\"cold\":%s,\"requests\":%u,\"distinct\":%zu,\"reopen\":%s,\"p50_ms\":%.3f,\"p95_ms\":%.3f,\"p99_ms\":%.3f,\"read_per_returned\":%.4f}\n", cold ? "true" : "false", n, distinct.size(), reopen ? "true" : "false", q(.5), q(.95), q(.99), double(rd) / ret);
}

// riferimento B0: stesse richieste servite leggendo direttamente i file originali
static void cmd_latency_direct(const std::vector<Item>& items, unsigned n, bool cold) {
    std::mt19937 g(42); std::vector<double> ms; std::set<size_t> distinct;
    for (unsigned k = 0; k < n; k++) {
        size_t i = g() % items.size(); distinct.insert(i); std::string p = items[i].root + "/" + items[i].rel;
        if (cold) { int fd = ::open(p.c_str(), O_RDONLY); if (fd >= 0) { posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED); ::close(fd); } }
        auto t = Clock::now();
        {   // lettura a blocco unico, come fa l'archivio
            int fd = ::open(p.c_str(), O_RDONLY); Bytes d(items[i].bytes); size_t got = 0;
            while (got < d.size()) { ssize_t r = pread(fd, d.data() + got, d.size() - got, got); if (r <= 0) throw std::runtime_error("lettura"); got += r; }
            ::close(fd);
        }
        ms.push_back(secs(t) * 1000);
    }
    std::sort(ms.begin(), ms.end()); auto q = [&](double p) { return ms[std::min<size_t>(ms.size() - 1, size_t(p * ms.size()))]; };
    printf("{\"cold\":%s,\"requests\":%u,\"distinct\":%zu,\"p50_ms\":%.3f,\"p95_ms\":%.3f,\"p99_ms\":%.3f}\n", cold ? "true" : "false", n, distinct.size(), q(.5), q(.95), q(.99));
}

#include "analyze.hpp"

int main(int argc, char** argv) try {
    std::map<std::string, std::string> o; std::string cmd = argc > 1 ? argv[1] : "";
    for (int i = 2; i < argc; i++) { std::string k = argv[i]; if (k.rfind("--", 0) == 0) o[k.substr(2)] = i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0 ? argv[++i] : "1"; }
    if (o.count("threads")) THREADS = std::stoul(o["threads"]);
    if (o.count("max-mem-gib")) { rlimit r{rlim_t(std::stoull(o["max-mem-gib"])) << 30, rlim_t(std::stoull(o["max-mem-gib"])) << 30}; setrlimit(RLIMIT_AS, &r); }
    auto man = [&] { return load_manifest(o.at("manifest"), o.count("order") ? o["order"] : "folder", o.count("limit") ? std::stoul(o["limit"]) : 0); };
    if (cmd == "inventory") cmd_inventory(fs::absolute(o.at("input")).string(), o.at("out"));
    else if (cmd == "analyze") cmd_analyze(man(), o.at("out"));
    else if (cmd == "pack") {
        std::vector<Item> from; if (o.count("dict-from")) from = load_manifest(o["dict-from"], "folder", 0);
        cmd_pack(man(), variant(o.at("variant")), o.at("out"), o.count("dict-from") ? &from : nullptr);
    } else if (cmd == "unpack") cmd_unpack(o.at("archive"), o.count("out") ? o["out"] : "", o.count("ignore-dict-sha"), o.count("no-write"));
    else if (cmd == "verify") cmd_verify(man(), o.at("restored"));
    else if (cmd == "latency" && o.count("manifest")) cmd_latency_direct(man(), o.count("n") ? std::stoul(o["n"]) : 1000, o.count("cold"));
    else if (cmd == "latency") cmd_latency(o.at("archive"), o.count("n") ? std::stoul(o["n"]) : 1000, o.count("reopen"), o.count("cold"));
    else if (cmd == "report") {     // aggregazione in Python, accanto all'eseguibile
        std::string py = (fs::canonical("/proc/self/exe").parent_path() / "report.py").string(), run = o.at("run"), out = o.at("out");
        execlp("python3", "python3", py.c_str(), run.c_str(), out.c_str(), (char*)nullptr); throw std::runtime_error("python3 non eseguibile");
    }
    else if (cmd == "selftest") cmd_selftest(man());
    else { fprintf(stderr, "uso: jpegbench inventory|analyze|pack|unpack|verify|latency|report|selftest (vedi README.md)\n"); return 2; }
    return 0;
} catch (const std::exception& e) { fprintf(stderr, "errore: %s\n", e.what()); return 1; }

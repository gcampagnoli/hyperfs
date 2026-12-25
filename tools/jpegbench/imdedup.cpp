// imDedup (Deng e altri, ICDE 2022): Feature Map per trovare la base, Idelta a blocchi DCT.
//   imdedup pack <sorgenti> <cartella> <thread> [catena massima, 0 = senza limite]
//   imdedup latency <sorgenti> <cartella> <richieste> | unpack <sorgenti> <cartella> <thread>
#include <cstddef>
#include <cstdio>
#include <jpeglib.h>
#include <zlib.h>
#include <functional>
#include "common.hpp"
#include <unordered_map>

static const int zz[64] = {0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63};
constexpr int N = 10, S = 16;                                  // 10 caratteristiche, finestra 2x2 di agenti da 16 bit
using Feat = std::array<uint64_t, N>;

static bool features(const Plane& p, Feat& f) {
    if (p.w < 2 || p.h < 2) return false;
    static const auto kb = [] { std::mt19937_64 g(7); std::array<std::pair<uint64_t, uint64_t>, N> a; for (auto& x : a) x = {g() | 1, g()}; return a; }();
    int zpos[64]; for (int k = 0; k < 64; k++) zpos[zz[k]] = k;
    std::vector<uint16_t> map(p.b.size());
    for (size_t i = 0; i < p.b.size(); i++) { unsigned t = 0; for (int k = 0; k < S; k++) t = t << 1 | (p.b[i][zpos[k]] & 1); map[i] = uint16_t(t); }
    f.fill(UINT64_MAX);
    for (int y = 0; y + 1 < p.h; y++) for (int x = 0; x + 1 < p.w; x++) {
        const uint16_t* a = &map[size_t(y) * p.w + x];
        uint64_t h = uint64_t(a[0]) << 48 | uint64_t(a[p.w]) << 32 | uint64_t(a[1]) << 16 | a[p.w + 1];
        for (int k = 0; k < N; k++) f[k] = std::min(f[k], kb[k].first * h + kb[k].second);
    }
    return true;
}
// i blocchi inseriti tornano a essere un JPEG (Huffman ottimizzato), un'immagine per componente
static Bytes jpeg_of(const std::vector<Block>& v) {
    jpeg_compress_struct c{}; jpeg_error_mgr e; c.err = jpeg_std_error(&e); jpeg_create_compress(&c);
    unsigned char* mem = nullptr; unsigned long len = 0; jpeg_mem_dest(&c, &mem, &len);
    JDIMENSION w = JDIMENSION(std::min<size_t>(v.size(), 1024)), h = JDIMENSION((v.size() + w - 1) / w);
    c.image_width = w * 8; c.image_height = h * 8; c.input_components = 1; c.in_color_space = JCS_GRAYSCALE; jpeg_set_defaults(&c); c.optimize_coding = TRUE; c.write_JFIF_header = FALSE;
    jvirt_barray_ptr arr = (*c.mem->request_virt_barray)((j_common_ptr)&c, JPOOL_IMAGE, TRUE, w, h, 1);
    jpeg_write_coefficients(&c, &arr);
    for (JDIMENSION y = 0; y < h; y++) {
        JBLOCKARRAY row = (*c.mem->access_virt_barray)((j_common_ptr)&c, arr, y, 1, TRUE);
        for (JDIMENSION x = 0; x < w; x++) { size_t i = size_t(y) * w + x; if (i < v.size()) for (int k = 0; k < 64; k++) row[0][x][zz[k]] = v[i][k]; }
    }
    jpeg_finish_compress(&c); jpeg_destroy_compress(&c); Bytes out(mem, mem + len); free(mem); return out;
}
static std::vector<Block> blocks_of(const uint8_t* p, size_t n, size_t count) {
    jpeg_decompress_struct d{}; jpeg_error_mgr e; d.err = jpeg_std_error(&e); jpeg_create_decompress(&d); jpeg_mem_src(&d, p, n); jpeg_read_header(&d, TRUE);
    jvirt_barray_ptr* a = jpeg_read_coefficients(&d); std::vector<Block> v(count); JDIMENSION w = d.comp_info[0].width_in_blocks;
    for (size_t i = 0; i < count;) {
        JBLOCKARRAY row = (*d.mem->access_virt_barray)((j_common_ptr)&d, a[0], JDIMENSION(i / w), 1, FALSE);
        for (JDIMENSION x = 0; x < w && i < count; x++, i++) for (int k = 0; k < 64; k++) v[i][k] = row[0][x][zz[k]];
    }
    jpeg_finish_decompress(&d); jpeg_destroy_decompress(&d); return v;
}
static uint32_t digest(const Block& b) { return uint32_t(adler32(1, (const Bytef*)b.data(), sizeof(Block))); }

static Bytes idelta(const Img& t, const Img& base, int parent) {
    Bytes o; put_v(o, parent); put_shell(o, t, &base);
    for (size_t c = 0; c < t.p.size(); c++) {
        const Plane& p = t.p[c]; const Plane* q = c < base.p.size() ? &base.p[c] : nullptr;
        std::unordered_map<uint32_t, std::vector<uint32_t>> idx;           // Algoritmo 2: dei blocchi uguali consecutivi solo il primo
        if (q) { uint32_t last = 0; bool any = false; for (size_t i = 0; i < q->b.size(); i++) { uint32_t f = digest(q->b[i]); if (!any || f != last) idx[f].push_back(uint32_t(i)); last = f; any = true; } }
        Bytes ins; std::vector<Block> lit; size_t pending = 0;
        auto close = [&] { if (pending) { put_v(ins, pending << 1); pending = 0; } };
        for (int y = 0; y < p.h; y++) for (int x = 0; x < p.w;) {
            const Block* row = &p.b[size_t(y) * p.w]; int best = 0; uint32_t at = 0;
            auto it = idx.find(digest(row[x]));
            if (it != idx.end()) for (uint32_t s : it->second) {
                int lim = std::min(p.w - x, q->w - int(s % q->w)), n = 0; while (n < lim && q->b[s + n] == row[x + n]) n++;
                if (n > best) best = n, at = s;
            }
            if (best) { close(); put_v(ins, uint64_t(best) << 1 | 1); put_v(ins, at); x += best; }
            else { lit.push_back(row[x]); pending++; x++; }
        }
        close(); put_z(o, ins); put_v(o, lit.size());
        if (!lit.empty()) { Bytes j = jpeg_of(lit); put_v(o, j.size()); o.insert(o.end(), j.begin(), j.end()); }
    }
    return o;
}
static Img decode(const Store& s, int i) {
    Img m;
    if (!s.u[i].coded) { if (!decompose(slurp(s.u[i].path), m, false)) throw std::runtime_error("base"); return m; }
    Bytes d = slurp(s.bin(i)); const uint8_t* r = d.data(); Img base = decode(s, int(get_v(r))); get_shell(r, m, &base);
    for (size_t c = 0; c < m.p.size(); c++) {
        Plane& p = m.p[c]; Bytes ins = get_z(r); size_t nl = get_v(r); std::vector<Block> lit;
        if (nl) { size_t len = get_v(r); lit = blocks_of(r, len, nl); r += len; }
        const uint8_t* a = ins.data(); size_t out = 0, l = 0;
        while (a < ins.data() + ins.size()) {
            uint64_t op = get_v(a); size_t n = op >> 1;
            if (out + n > p.b.size()) throw std::runtime_error("delta");
            if (op & 1) { size_t at = get_v(a); const auto& b = base.p.at(c).b; if (at + n > b.size()) throw std::runtime_error("delta"); std::copy_n(b.begin() + at, n, p.b.begin() + out); }
            else { if (l + n > lit.size()) throw std::runtime_error("delta"); std::copy_n(lit.begin() + l, n, p.b.begin() + out); l += n; }
            out += n;
        }
    }
    return m;
}
int main(int argc, char** argv) {
    if (argc < 5) return 2;
    std::string cmd = argv[1]; Store s; s.read_src(argv[2]); s.dir = argv[3]; unsigned arg = std::stoul(argv[4]);
    if (cmd != "pack") return measure(cmd, s, decode, arg);
    int maxdepth = argc > 5 ? std::stoi(argv[5]) : 0;
    auto t0 = Clock::now(); size_t n = s.u.size();
    std::vector<Feat> feat(n); std::vector<char> ok(n), has(n);
    parallel(n, arg, [&](size_t i) { Bytes d = slurp(s.u[i].path); s.u[i].orig = s.u[i].stored = d.size(); Img m; if ((ok[i] = decompose(d, m))) has[i] = features(m.p[0], feat[i]); });
    // Algoritmo 3, in ordine di arrivo: la base e' l'immagine precedente con piu' caratteristiche uguali
    std::array<std::unordered_map<uint64_t, std::vector<int>>, N> index; std::vector<int> base(n, -1), depth(n, 0); size_t similar = 0;
    for (size_t i = 0; i < n; i++) {
        if (!has[i]) continue;
        int best = 0, pick = -1;
        for (int k = 0; k < N; k++) { auto it = index[k].find(feat[i][k]); if (it == index[k].end()) continue;
            for (int j : it->second) { if (maxdepth && depth[j] >= maxdepth) continue; int m = 0; for (int z = 0; z < N; z++) m += feat[i][z] == feat[j][z]; if (m > best) best = m, pick = j; } }
        for (int k = 0; k < N; k++) { auto& v = index[k][feat[i][k]]; if (v.size() < 64) v.push_back(int(i)); }
        base[i] = pick; if (pick >= 0) depth[i] = depth[pick] + 1, similar++;     // provvisoria: se il delta non conviene torna 0
    }
    std::vector<Bytes> delta(n);
    parallel(n, arg, [&](size_t i) {
        if (base[i] < 0) return;
        Img t, b; decompose(slurp(s.u[i].path), t); decompose(slurp(s.u[base[i]].path), b);
        Bytes d = idelta(t, b, base[i]); if (d.size() < s.u[i].orig) delta[i] = std::move(d);
    });
    for (size_t i = 0; i < n; i++) if (!delta[i].empty()) {
        Rec& r = s.u[i]; r.coded = true; r.parent = base[i]; r.stored = delta[i].size(); r.depth = s.u[base[i]].depth + 1; spit(s.bin(int(i)), delta[i]);
    }
    std::atomic<size_t> errors{0};
    parallel(n, arg, [&](size_t i) { if (s.u[i].coded && sha(serve(s, int(i), decode)) != s.u[i].sha) errors++; });
    char extra[64]; snprintf(extra, sizeof extra, ",\"simili\":%zu", similar);
    report_pack(s, std::chrono::duration<double>(Clock::now() - t0).count(), errors.load(), extra);
}

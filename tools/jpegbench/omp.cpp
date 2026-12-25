// Prova che può bocciare l'idea: un blocco JPEG codificato com'è contro atomi + pesi + resto (OMP e ROMP).
// Tutto è stimato a favore del dizionario: entropia ideale, dizionario gratis, nessun contesto fra blocchi.
#include <cstddef>
#include <cstdio>
#include <jpeglib.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <vector>
using Vec = std::array<int16_t, 63>;
static const int ZZ[64] = {0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63};

struct Err { jpeg_error_mgr m; jmp_buf j; };
static void fail(j_common_ptr c) { longjmp(((Err*)c->err)->j, 1); }
static void quiet(j_common_ptr) {}
static bool blocks(const std::string& p, std::vector<Vec> out[2], size_t& zero, size_t& total) {
    FILE* f = fopen(p.c_str(), "rb"); if (!f) return false;
    jpeg_decompress_struct c; Err e; c.err = jpeg_std_error(&e.m); e.m.error_exit = fail; e.m.output_message = quiet;
    if (setjmp(e.j)) { jpeg_destroy_decompress(&c); fclose(f); return false; }
    jpeg_create_decompress(&c); jpeg_stdio_src(&c, f); jpeg_read_header(&c, TRUE);
    jvirt_barray_ptr* co = jpeg_read_coefficients(&c);
    for (int k = 0; k < c.num_components; k++) {
        auto& ci = c.comp_info[k];
        for (JDIMENSION y = 0; y < ci.height_in_blocks; y++) {
            JBLOCKARRAY r = c.mem->access_virt_barray((j_common_ptr)&c, co[k], y, 1, FALSE);
            for (JDIMENSION x = 0; x < ci.width_in_blocks; x++) {
                Vec v; int any = 0; for (int z = 1; z < 64; z++) { v[z - 1] = r[0][x][ZZ[z]]; any |= v[z - 1]; }
                total++; if (!any) { zero++; continue; }
                out[k ? 1 : 0].push_back(v);
            }
        }
    }
    jpeg_destroy_decompress(&c); fclose(f); return true;
}

// codificatore per contesto (classe, posizione, energia già vista), simboli (zeri, lunghezza) come nel JPEG
static int cat(int v) { return v ? 32 - __builtin_clz(unsigned(std::abs(v))) : 0; }
template <class F> static double walk(int cls, const Vec& v, F&& sym) {
    int k = 0, intra = 0; double raw = 0;
    auto ctx = [&] { int a = intra * 8 / (k + 1); return (cls * 63 + std::min(k, 62)) * 8 + std::min(a, 7); };
    for (int z = 0; z < 63; z++) {
        if (!v[z]) continue;
        while (z - k > 15) { sym(ctx(), 0xf0); k += 16; }
        int n = std::min(cat(v[z]), 15); sym(ctx(), (z - k) << 4 | n); raw += n; intra += n; k = z + 1;
    }
    if (k < 63) sym(ctx(), 0);
    return raw;
}
struct Model {
    static constexpr int NC = 2 * 63 * 8;
    std::vector<float> c = std::vector<float>(size_t(NC) * 256), n = std::vector<float>(NC), ck = std::vector<float>(size_t(2 * 63) * 256), nk = std::vector<float>(2 * 63);
    void add(int cls, const Vec& v) { walk(cls, v, [&](int x, int s) { c[size_t(x) * 256 + s]++; n[x]++; ck[size_t(x / 8) * 256 + s]++; nk[x / 8]++; }); }
    double bits(int cls, const Vec& v) const {
        double b = 0; double raw = walk(cls, v, [&](int x, int s) { double pk = (ck[size_t(x / 8) * 256 + s] + 0.05) / (nk[x / 8] + 12.8); b -= std::log2((c[size_t(x) * 256 + s] + 4 * pk) / (n[x] + 4)); });
        return b + raw;
    }
};

struct Dict { std::vector<std::array<int, 63>> A; std::vector<std::array<double, 63>> D; std::vector<double> norm;
    void add(const std::array<int, 63>& a) { double s = 0; for (int x : a) s += double(x) * x; if (s == 0) return; s = std::sqrt(s); std::array<double, 63> d; for (int i = 0; i < 63; i++) d[i] = a[i] / s; A.push_back(a); D.push_back(d); norm.push_back(s); } };
static double dot(const std::array<double, 63>& a, const std::array<double, 63>& b) { double s = 0; for (int i = 0; i < 63; i++) s += a[i] * b[i]; return s; }

// dizionario: blocchi campionati (medoidi), poi k-means sferico senza segno con centroidi arrotondati
static Dict train_dict(const std::vector<Vec>& t, int m, int iters, std::mt19937& rng) {
    std::vector<int> id(t.size()); for (size_t i = 0; i < id.size(); i++) id[i] = int(i); std::shuffle(id.begin(), id.end(), rng);
    Dict d; std::map<Vec, bool> seen;
    for (int i : id) { if (int(d.A.size()) >= m) break; if (!seen.emplace(t[i], 1).second) continue; std::array<int, 63> a; for (int k = 0; k < 63; k++) a[k] = t[i][k]; d.add(a); }
    for (int it = 0; it < iters; it++) {
        std::vector<std::array<double, 63>> sum(d.A.size(), std::array<double, 63>{});
        std::vector<int> who(t.size()); std::vector<double> sg(t.size());
        #pragma omp parallel for
        for (size_t i = 0; i < t.size(); i++) {
            std::array<double, 63> x; for (int k = 0; k < 63; k++) x[k] = t[i][k];
            double best = -1; for (size_t j = 0; j < d.D.size(); j++) { double y = dot(d.D[j], x); if (std::abs(y) > best) { best = std::abs(y); who[i] = int(j); sg[i] = y < 0 ? -1 : 1; } }
        }
        for (size_t i = 0; i < t.size(); i++) for (int k = 0; k < 63; k++) sum[who[i]][k] += sg[i] * t[i][k];
        Dict e; for (size_t j = 0; j < sum.size(); j++) { double s = 0; for (double v : sum[j]) s += v * v; if (s == 0) continue; std::array<int, 63> a; for (int k = 0; k < 63; k++) a[k] = int(std::lround(sum[j][k] / std::sqrt(s) * 64)); e.add(a); }
        d = std::move(e);
    }
    return d;
}

struct Step { std::vector<int> idx, q; Vec e; };
static constexpr int F = 4;
static bool solve(const Dict& d, const std::vector<int>& I, const std::array<double, 63>& x, std::vector<double>& a) {
    size_t n = I.size(); std::vector<double> G(n * n), b(n);
    for (size_t i = 0; i < n; i++) { b[i] = dot(d.D[I[i]], x); for (size_t j = 0; j < n; j++) G[i * n + j] = dot(d.D[I[i]], d.D[I[j]]); }
    for (size_t j = 0; j < n; j++) {
        double s = G[j * n + j]; for (size_t k = 0; k < j; k++) s -= G[j * n + k] * G[j * n + k];
        if (s < 1e-9) return false; G[j * n + j] = std::sqrt(s);
        for (size_t i = j + 1; i < n; i++) { double t = G[i * n + j]; for (size_t k = 0; k < j; k++) t -= G[i * n + k] * G[j * n + k]; G[i * n + j] = t / G[j * n + j]; }
    }
    for (size_t i = 0; i < n; i++) { for (size_t k = 0; k < i; k++) b[i] -= G[i * n + k] * b[k]; b[i] /= G[i * n + i]; }
    for (size_t i = n; i--;) { for (size_t k = i + 1; k < n; k++) b[i] -= G[k * n + i] * b[k]; b[i] /= G[i * n + i]; }
    a = b; return true;
}
static std::vector<Step> pursue(const Dict& d, const Vec& v, int s, bool romp) {
    std::vector<Step> out; std::array<double, 63> x, r; for (int k = 0; k < 63; k++) x[k] = v[k]; r = x;
    std::vector<int> I; std::vector<std::pair<double, int>> y(d.D.size());
    for (int it = 0; it < s; it++) {
        for (size_t j = 0; j < d.D.size(); j++) y[j] = {std::abs(dot(d.D[j], r)), int(j)};
        for (int j : I) y[j].first = 0;
        int want = romp ? s : 1; want = std::min<int>(want, int(y.size()));
        std::partial_sort(y.begin(), y.begin() + want, y.end(), [](auto& a, auto& b) { return a.first > b.first || (a.first == b.first && a.second < b.second); });
        while (want && y[want - 1].first < 1e-9) want--;
        if (!want) break;
        int lo = 0, hi = 1; double best = -1;                 // gruppo regolarizzato: max <= 2 * min, energia massima
        for (int i = 0; i < want; i++) { double e = 0; int j = i; for (; j < want && y[j].first * 2 >= y[i].first; j++) e += y[j].first * y[j].first; if (e > best) { best = e; lo = i; hi = j; } }
        std::vector<int> J = I; for (int i = lo; i < hi; i++) J.push_back(y[i].second);
        std::vector<double> a; if (!solve(d, J, x, a)) break;
        I = J; Step st; std::array<long long, 63> t{};
        for (size_t j = 0; j < I.size(); j++) { int q = int(std::lround((1 << F) * a[j] / d.norm[I[j]])); if (!q) continue; st.idx.push_back(I[j]); st.q.push_back(q); for (int k = 0; k < 63; k++) t[k] += (long long)d.A[I[j]][k] * q; }
        for (int k = 0; k < 63; k++) { long long u = (std::llabs(t[k]) + (1 << (F - 1))) >> F; st.e[k] = int16_t(v[k] - (t[k] < 0 ? -u : u)); }
        r = x; for (size_t j = 0; j < I.size(); j++) for (int k = 0; k < 63; k++) r[k] -= a[j] * d.D[I[j]][k];
        if (!st.idx.empty()) out.push_back(std::move(st));
        double rr = dot(r, r); if (rr < 1e-9 || int(I.size()) >= 2 * s) break;
    }
    return out;
}

int main(int argc, char** argv) {
    if (argc < 2) return 1;
    std::ifstream in(argv[1]); std::vector<std::string> path; std::map<std::string, std::string> uniq;
    auto get = [](const std::string& l, const std::string& k) { size_t p = l.find("\"" + k + "\":\"") + k.size() + 4; return l.substr(p, l.find('"', p) - p); };
    for (std::string l; std::getline(in, l);) uniq.emplace(get(l, "sha256"), get(l, "root") + "/" + get(l, "rel"));
    for (auto& [h, p] : uniq) path.push_back(p);
    std::mt19937 rng(42); std::shuffle(path.begin(), path.end(), rng);
    size_t ntest = path.size() / 5, zero = 0, total = 0;
    const size_t NTRAIN = 60000, NTEST = 20000;
    std::vector<std::pair<int, Vec>> set[2];          // 0 addestramento, 1 verifica
    for (int which = 0; which < 2; which++) {
        size_t a = which ? 0 : ntest, b = which ? ntest : path.size(), want = which ? NTEST : NTRAIN, quota = want / (b - a) + 1;
        std::vector<std::vector<std::pair<int, Vec>>> per(b - a); std::vector<size_t> z(b - a), t(b - a);
        #pragma omp parallel for schedule(dynamic)
        for (size_t i = a; i < b; i++) {
            std::vector<Vec> bl[2]; if (!blocks(path[i], bl, z[i - a], t[i - a])) continue;
            std::mt19937 r(uint32_t(1000 + i)); size_t n = bl[0].size() + bl[1].size();
            for (size_t q = 0; q < quota && n; q++) { size_t k = r() % n; int c = k >= bl[0].size(); per[i - a].push_back({c, bl[c][c ? k - bl[0].size() : k]}); }
        }
        for (size_t i = 0; i < per.size(); i++) { set[which].insert(set[which].end(), per[i].begin(), per[i].end()); if (which) { zero += z[i]; total += t[i]; } }
        std::shuffle(set[which].begin(), set[which].end(), rng); if (set[which].size() > want) set[which].resize(want);
    }
    Model orig; std::vector<Vec> tc[2]; for (auto& [c, v] : set[0]) { orig.add(c, v); tc[c].push_back(v); }
    double base = 0; for (auto& [c, v] : set[1]) base += orig.bits(c, v); base /= set[1].size();
    printf("{\"file_distinti\":%zu,\"blocchi_addestramento\":%zu,\"blocchi_verifica\":%zu,\"quota_blocchi_AC_nulli\":%.3f,\"bit_AC_per_blocco_non_nullo\":%.2f}\n", path.size(), set[0].size(), set[1].size(), double(zero) / total, base);
    for (int km : {0, 4}) for (int m : {256, 1024}) {
        Dict d[2] = {train_dict(tc[0], m, km, rng), train_dict(tc[1], m, km, rng)};
        for (int s : {1, 2, 4}) for (int romp = 0; romp < 2; romp++) {
            if (s == 1 && romp) continue;                    // con s = 1 coincide con OMP
            std::vector<std::vector<Step>> st[2];
            for (int w = 0; w < 2; w++) { st[w].resize(set[w].size());
                #pragma omp parallel for schedule(dynamic, 64)
                for (size_t i = 0; i < set[w].size(); i++) st[w][i] = pursue(d[set[w][i].first], set[w][i].second, s, romp); }
            Model res; std::array<double, 32> hw{}; double nw = 0;
            for (size_t i = 0; i < set[0].size(); i++) if (!st[0][i].empty()) { auto& x = st[0][i].back(); res.add(set[0][i].first, x.e); for (int q : x.q) { hw[cat(q)]++; nw++; } }
            auto side = [&](const Step& x) { double b = 3; for (int q : x.q) { int n = cat(q); b += std::log2(double(d[0].A.size())) - std::log2((hw[n] + 0.5) / (nw + 16)) + n; } return b; };
            {   // seconda passata: il codificatore dei resti impara solo dai resti davvero scelti
                Model r2; size_t n = 0;
                for (size_t i = 0; i < set[0].size(); i++) { auto& [c, v] = set[0][i]; double best = orig.bits(c, v); const Step* pick = nullptr;
                    for (auto& x : st[0][i]) { double b = side(x) + res.bits(c, x.e); if (b < best) { best = b; pick = &x; } }
                    if (pick) { r2.add(c, pick->e); n++; } }
                if (n > 500) res = std::move(r2);
            }
            double sum = 0, used = 0, atoms = 0, free_sum = 0;
            for (size_t i = 0; i < set[1].size(); i++) { auto& [c, v] = set[1][i]; double o = orig.bits(c, v), best = o, fr = o; const Step* pick = nullptr;
                for (auto& x : st[1][i]) { double rb = res.bits(c, x.e), b = side(x) + rb; fr = std::min(fr, rb); if (b < best) { best = b; pick = &x; } }
                sum += best; free_sum += fr; if (pick) { used++; atoms += pick->idx.size(); } }
            double p = used / set[1].size(), flag = p > 0 && p < 1 ? -p * std::log2(p) - (1 - p) * std::log2(1 - p) : 0, avg = sum / set[1].size() + flag;
            printf("{\"dizionario\":\"%s\",\"atomi\":%d,\"s\":%d,\"metodo\":\"%s\",\"usato_pct\":%.1f,\"atomi_medi\":%.2f,\"bit_per_blocco\":%.2f,\"guadagno_pct\":%.2f,\"guadagno_se_indici_e_pesi_fossero_gratis_pct\":%.1f}\n",
                   km ? "k-means" : "campioni", m, s, romp ? "ROMP" : "OMP", 100 * p, used ? atoms / used : 0, avg, 100 * (1 - avg / base), 100 * (1 - free_sum / set[1].size() / base));
            fflush(stdout);
        }
    }
}

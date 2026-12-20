#include "groups.hpp"
#include <zdict.h>
#include <zstd.h>
#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <stdexcept>
#include <unordered_map>
#ifdef HFS_HAVE_MTKAHYPAR
#include <mtkahypar.h>
#endif

namespace hfs {

static uint64_t mix(uint64_t x) {
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL; x ^= x >> 33;
    return x;
}

std::vector<uint64_t> sketch(std::span<const uint8_t> d, size_t k) {
    std::set<uint64_t> best;                 // i k valori piu' piccoli (bottom-k)
    for (size_t i = 0; i + 8 <= d.size(); i++) {
        uint64_t w;
        __builtin_memcpy(&w, d.data() + i, 8);
        uint64_t h = mix(w);
        if (best.size() < k) best.insert(h);
        else if (h < *best.rbegin() && !best.count(h)) { best.insert(h); best.erase(std::prev(best.end())); }
    }
    return {best.begin(), best.end()};
}

Hypergraph build_hypergraph(const std::vector<std::vector<uint64_t>>& sk) {
    Hypergraph g;
    g.n = (int)sk.size();
    std::unordered_map<uint64_t, std::vector<int>> by;
    for (int i = 0; i < g.n; i++) for (uint64_t h : sk[i]) by[h].push_back(i);
    // niente iperarchi che toccano piu' di meta' dei file: non distinguono nulla (come le parole troppo comuni in un indice)
    for (auto& [h, v] : by) if (v.size() >= 2 && (g.n < 4 || v.size() * 2 <= (size_t)g.n)) g.edges.push_back(std::move(v));
    std::sort(g.edges.begin(), g.edges.end());      // ordine deterministico
    return g;
}

uint64_t cut_cost(const Hypergraph& g, const std::vector<int>& part, int parts) {
    uint64_t c = 0;
    std::vector<char> seen(parts);
    for (auto& e : g.edges) {
        std::fill(seen.begin(), seen.end(), 0);
        int lam = 0;
        for (int v : e) if (!seen[part[v]]) { seen[part[v]] = 1; lam++; }
        c += lam - 1;
    }
    return c;
}

std::vector<int> partition_builtin(const Hypergraph& g, int parts, double eps) {
    std::vector<int> part(g.n, -1);
    if (parts <= 1 || g.n == 0) return std::vector<int>(g.n, 0);
    size_t cap = (size_t)std::ceil((double)g.n / parts * (1.0 + eps));
    std::vector<std::vector<int>> inc(g.n);
    for (size_t e = 0; e < g.edges.size(); e++) for (int v : g.edges[e]) inc[v].push_back((int)e);
    std::vector<int> order(g.n);
    for (int i = 0; i < g.n; i++) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return inc[a].size() > inc[b].size(); });
    std::vector<size_t> sz(parts, 0);
    // conteggio dei membri gia' assegnati per (iperarco, gruppo)
    std::vector<std::vector<int>> cnt(g.edges.size(), std::vector<int>(parts, 0));
    // Punteggio di inserimento: iperarchi gia' toccati dal gruppo p (ogni iperarco pesa uguale, come nella metrica di taglio),
    // con un piccolo contributo frazionario per distinguere a parita'.
    auto score = [&](int v, int p) {
        double s = 0;
        for (int e : inc[v]) if (cnt[e][p] > 0) s += 1.0 + 0.001 * (double)cnt[e][p] / (double)(g.edges[e].size() - 1);
        return s;
    };
    // semi: il primo e' il vertice di grado massimo, ogni successivo il piu' lontano (meno condivisioni) dai gia' scelti
    auto assign = [&](int v, int p) { part[v] = p; sz[p]++; for (int e : inc[v]) cnt[e][p]++; };
    {
        std::vector<double> near(g.n, 0.0);
        int seed = order[0];
        for (int p = 0; p < parts && p < g.n; p++) {
            assign(seed, p);
            for (int e : inc[seed]) for (int u : g.edges[e]) near[u] += 1.0 / (double)(g.edges[e].size() - 1);
            int nxt = -1;
            for (int u : order) if (part[u] < 0 && (nxt < 0 || near[u] < near[nxt])) nxt = u;
            if (nxt < 0) break;
            seed = nxt;
        }
    }
    for (int v : order) {
        if (part[v] >= 0) continue;
        int best = -1;
        double bs = -1;
        for (int p = 0; p < parts; p++) {
            if (sz[p] >= cap) continue;
            double s = score(v, p);
            if (s > bs || (s == bs && sz[p] < sz[best])) { bs = s; best = p; }
        }
        assign(v, best);
    }
    // passi di raffinamento con il guadagno esatto sulla metrica (connettivita' - 1)
    for (int pass = 0; pass < 10; pass++) {
        bool moved = false;
        for (int v : order) {
            int from = part[v], best = from;
            int lose = 0;
            for (int e : inc[v]) if (cnt[e][from] == 1) lose++;       // iperarchi che smettono di toccare `from`
            int bestgain = 0;
            for (int p = 0; p < parts; p++) {
                if (p == from || sz[p] >= cap) continue;
                int add = 0;
                for (int e : inc[v]) if (cnt[e][p] == 0) add++;       // iperarchi che iniziano a toccare p
                if (lose - add > bestgain) { bestgain = lose - add; best = p; }
            }
            if (best != from) {
                for (int e : inc[v]) { cnt[e][from]--; cnt[e][best]++; }
                sz[from]--; sz[best]++; part[v] = best;
                moved = true;
            }
        }
        if (!moved) break;
    }
    return part;
}

static unsigned g_threads = 4;
void set_partition_threads(unsigned n) { g_threads = n ? n : 1; }

std::vector<int> partition_mtkahypar(const Hypergraph& g, int parts, double eps) {
#ifdef HFS_HAVE_MTKAHYPAR
    if (g.n == 0 || g.edges.empty() || parts < 2 || g.n < parts) throw std::runtime_error("ipergrafo troppo piccolo per Mt-KaHyPar");
    static bool inited = false;
    if (!inited) {
        mt_kahypar_initialize(g_threads, true);
        inited = true;
    }
    mt_kahypar_set_seed(42);
    mt_kahypar_error_t err{};
    auto fail = [&](const char* what) {
        std::string m = std::string("Mt-KaHyPar: ") + what + (err.msg ? std::string(": ") + err.msg : "");
        mt_kahypar_free_error_content(&err);
        throw std::runtime_error(m);
    };
    mt_kahypar_context_t* ctx = mt_kahypar_context_from_preset(DETERMINISTIC);
    mt_kahypar_set_partitioning_parameters(ctx, parts, eps, KM1);
    std::vector<size_t> idx{0};
    std::vector<mt_kahypar_hypernode_id_t> pins;
    for (auto& e : g.edges) {
        for (int v : e) pins.push_back((mt_kahypar_hypernode_id_t)v);
        idx.push_back(pins.size());
    }
    mt_kahypar_hypergraph_t hg = mt_kahypar_create_hypergraph(ctx, g.n, g.edges.size(), idx.data(), pins.data(), nullptr, nullptr, &err);
    if (!hg.hypergraph) { mt_kahypar_free_context(ctx); fail("creazione dell'ipergrafo"); }
    mt_kahypar_partitioned_hypergraph_t ph = mt_kahypar_partition(hg, ctx, &err);
    if (!ph.partitioned_hg) { mt_kahypar_free_hypergraph(hg); mt_kahypar_free_context(ctx); fail("partizionamento"); }
    std::vector<mt_kahypar_partition_id_t> out(g.n);
    mt_kahypar_get_partition(ph, out.data());
    mt_kahypar_free_partitioned_hypergraph(ph);
    mt_kahypar_free_hypergraph(hg);
    mt_kahypar_free_context(ctx);
    return std::vector<int>(out.begin(), out.end());
#else
    (void)g; (void)parts; (void)eps;
    throw std::runtime_error("compilato senza Mt-KaHyPar");
#endif
}

std::vector<int> partition(const Hypergraph& g, int parts, double eps, const char** used) {
    try {
        auto r = partition_mtkahypar(g, parts, eps);
        if (used) *used = "Mt-KaHyPar";
        return r;
    } catch (const std::exception&) {
        if (used) *used = "interno";
        return partition_builtin(g, parts, eps);
    }
}

static size_t zsize(const std::vector<uint8_t>& f, ZSTD_CDict* cd) {
    std::vector<uint8_t> out(ZSTD_compressBound(f.size()));
    ZSTD_CCtx* cx = ZSTD_createCCtx();
    size_t n = cd ? ZSTD_compress_usingCDict(cx, out.data(), out.size(), f.data(), f.size(), cd)
                  : ZSTD_compressCCtx(cx, out.data(), out.size(), f.data(), f.size(), 3);
    ZSTD_freeCCtx(cx);
    return ZSTD_isError(n) ? f.size() : n;
}

DictReport train_and_eval(int group, const std::vector<std::vector<uint8_t>>& files, size_t dict_cap, double min_gain) {
    DictReport r;
    r.group = group;
    r.files = files.size();
    std::vector<uint8_t> samples;
    std::vector<size_t> sizes;
    std::vector<const std::vector<uint8_t>*> eval;
    for (size_t i = 0; i < files.size(); i++) {
        if (i % 2 == 0) { samples.insert(samples.end(), files[i].begin(), files[i].end()); sizes.push_back(files[i].size()); }
        else eval.push_back(&files[i]);
    }
    r.train = sizes.size();
    r.eval = eval.size();
    if (r.train < 8 || r.eval < 4 || samples.size() < 4096) return r;       // pochi campioni: nessun dizionario
    std::vector<uint8_t> dict(dict_cap);
    size_t n = ZDICT_trainFromBuffer(dict.data(), dict.size(), samples.data(), sizes.data(), (unsigned)sizes.size());
    if (ZDICT_isError(n)) return r;
    dict.resize(n);
    r.dict_size = n;
    ZSTD_CDict* cd = ZSTD_createCDict(dict.data(), dict.size(), 3);
    for (auto* f : eval) { r.eval_plain += zsize(*f, nullptr); r.eval_dict += zsize(*f, cd); }
    ZSTD_freeCDict(cd);
    r.accepted = r.gain() >= min_gain;
    return r;
}

} // namespace hfs

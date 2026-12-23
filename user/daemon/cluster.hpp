// Raggruppamento dei chunk per i dizionari (R-F36..R-F38): MinHash/LSH, k-means sferico, zstd iterativo.
// Solo calcolo: nessun accesso al volume. Lo usano hyperfsd (in simulazione) e il prototipo hyperfs-layers.
#pragma once
#include <zdict.h>
#include <zstd.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include "fastcdc.hpp"
#include "resources.hpp"

namespace hfs::clu {

using Bytes = std::vector<uint8_t>;

constexpr int K = 16, DIM = 256, HASHES = 32, ROWS = 4, CAND = 4, LEVEL = 3;
constexpr size_t BUDGET = 256u << 10;          // byte di dizionario in tutto, uguali per ogni variante

struct Chunk {
    std::string_view d;
    bool test = false;
    std::array<float, DIM> v{};
    std::array<uint32_t, HASHES> mh{};
};

inline uint64_t mix(uint64_t x) {
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL; x ^= x >> 33;
    return x;
}

inline void features(Chunk& c) {
    c.mh.fill(UINT32_MAX);
    for (size_t i = 0; i + 4 <= c.d.size(); i++) {
        uint32_t g;
        __builtin_memcpy(&g, c.d.data() + i, 4);
        uint64_t h = mix(g);
        c.v[h % DIM] += 1;
        if (i % 4 == 0)                        // un 4-gramma ogni 4 per MinHash: costo limitato
            for (int k = 0; k < HASHES; k++) c.mh[k] = std::min(c.mh[k], (uint32_t)(mix(h + 0x9e3779b97f4a7c15ULL * (k + 1)) >> 32));
    }
    float n = 0;
    for (auto& x : c.v) { x = std::sqrt(x); n += x * x; }
    if (n > 0) for (auto& x : c.v) x /= std::sqrt(n);
}

// ---------------------------------------------------------------- 2. k-means sferico
inline std::vector<int> kmeans(const std::vector<Chunk>& cs, const std::vector<int>& train) {
    std::mt19937 rng(7);
    std::uniform_int_distribution<size_t> pick(0, train.size() - 1);
    std::vector<std::array<float, DIM>> cen(1, cs[train[pick(rng)]].v);
    std::vector<double> far(train.size(), 1e9);            // k-means++: semi lontani fra loro
    while (cen.size() < K) {
        for (size_t i = 0; i < train.size(); i++) {
            float s = 0;
            for (int d = 0; d < DIM; d++) s += cen.back()[d] * cs[train[i]].v[d];
            far[i] = std::min(far[i], std::max(0.0, 1.0 - s));
        }
        std::discrete_distribution<size_t> next(far.begin(), far.end());
        cen.push_back(cs[train[next(rng)]].v);
    }
    auto nearest = [&](const std::array<float, DIM>& v) {
        int best = 0; float bs = -2;
        for (int k = 0; k < K; k++) {
            float s = 0;
            for (int i = 0; i < DIM; i++) s += cen[k][i] * v[i];
            if (s > bs) bs = s, best = k;
        }
        return best;
    };
    std::array<double, K> seen{};
    for (int it = 0; it < 40; it++)
        for (size_t n = 0; n < std::min<size_t>(8192, train.size()); n++) {
            const auto& v = cs[train[pick(rng)]].v;
            int k = nearest(v);
            float eta = (float)(1.0 / ++seen[k]), len = 0;
            for (int i = 0; i < DIM; i++) { cen[k][i] += eta * (v[i] - cen[k][i]); len += cen[k][i] * cen[k][i]; }
            if (len > 0) for (auto& x : cen[k]) x /= std::sqrt(len);
        }
    std::vector<int> lab(cs.size(), 0);
    for (size_t i = 0; i < cs.size(); i++) lab[i] = nearest(cs[i].v);
    return lab;
}

// ---------------------------------------------------------------- dizionari
struct Dicts {
    std::vector<std::unique_ptr<ZSTD_CDict, decltype(&ZSTD_freeCDict)>> d;
    std::vector<Bytes> raw;                  // i byte di ciascuno (vuoto = gruppo senza dizionario)
    size_t bytes = 0;
};

inline Dicts train_dicts(const std::vector<Chunk>& cs, const std::vector<int>& train, const std::vector<int>& lab, int groups) {
    Dicts out;
    for (int g = 0; g < groups; g++) {
        Bytes samples; std::vector<size_t> sizes;
        std::vector<int> mine;
        for (int i : train) if (lab[i] == g) mine.push_back(i);
        size_t step = std::max<size_t>(1, mine.size() * 4096 / (16u << 20));
        for (size_t j = 0; j < mine.size(); j += step) {
            samples.insert(samples.end(), cs[mine[j]].d.begin(), cs[mine[j]].d.end());
            sizes.push_back(cs[mine[j]].d.size());
        }
        Bytes dict(std::min<size_t>(BUDGET / groups, 32768));      // 32 KiB: il massimo che il volume accetta
        size_t n = sizes.size() < 8 ? (size_t)-1 : ZDICT_trainFromBuffer(dict.data(), dict.size(), samples.data(), sizes.data(), (unsigned)sizes.size());
        if (sizes.size() < 8 || ZDICT_isError(n)) { out.d.emplace_back(nullptr, &ZSTD_freeCDict); out.raw.emplace_back(); continue; }
        out.d.emplace_back(ZSTD_createCDict(dict.data(), n, LEVEL), &ZSTD_freeCDict);
        out.bytes += n;
        dict.resize(n);
        out.raw.push_back(std::move(dict));
    }
    return out;
}

inline ZSTD_CCtx* cctx() {
    static thread_local std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> c(ZSTD_createCCtx(), &ZSTD_freeCCtx);
    return c.get();
}

// Byte minimi per il chunk: grezzo, zstd semplice o uno dei dizionari candidati. 'who' = dizionario vincente (-1 nessuno).
inline size_t best_size(const Chunk& c, const Dicts& ds, const std::vector<int>* cand, int* who) {
    static thread_local Bytes t;
    t.resize(ZSTD_compressBound(c.d.size()));
    size_t best = std::min(c.d.size(), ZSTD_compressCCtx(cctx(), t.data(), t.size(), c.d.data(), c.d.size(), LEVEL));
    if (who) *who = -1;
    auto trial = [&](int g) {
        if (!ds.d[g]) return;
        size_t n = ZSTD_compress_usingCDict(cctx(), t.data(), t.size(), c.d.data(), c.d.size(), ds.d[g].get());
        if (!ZSTD_isError(n) && n < best) { best = n; if (who) *who = g; }
    };
    if (cand) for (int g : *cand) trial(g);
    else for (size_t g = 0; g < ds.d.size(); g++) trial((int)g);
    return best;
}

// ---------------------------------------------------------------- 1. LSH sui gruppi
struct Lsh {
    std::unordered_map<uint64_t, std::array<uint32_t, K>> b;
    static uint64_t key(const Chunk& c, int band) {
        uint64_t h = band + 1;
        for (int r = 0; r < ROWS; r++) h = mix(h ^ c.mh[band * ROWS + r]);
        return h;
    }
    void add(const Chunk& c, int g) {
        for (int band = 0; band < HASHES / ROWS; band++) b[key(c, band)][g]++;
    }
    std::vector<int> candidates(const Chunk& c) const {
        std::array<std::pair<uint64_t, int>, K> score{};
        for (int g = 0; g < K; g++) score[g] = {0, g};
        for (int band = 0; band < HASHES / ROWS; band++)
            if (auto it = b.find(key(c, band)); it != b.end())
                for (int g = 0; g < K; g++) score[g].first += it->second[g];
        std::sort(score.rbegin(), score.rend());
        std::vector<int> out;
        for (int i = 0; i < CAND; i++) out.push_back(score[i].second);
        return out;
    }
};

// ---------------------------------------------------------------- corpus di chunk
struct Corpus {
    std::vector<Chunk> cs;                       // chunk unici (confronto dei byte)
    std::vector<std::vector<int>> files;         // per ogni file, i suoi chunk
    std::vector<int> train, test;                // verifica: chunk presenti solo nei file uno-ogni-5
    uint64_t test_raw = 0;
};

// I dati devono restare vivi quanto il Corpus. Calcola le caratteristiche e toglie la media dell'addestramento.
inline Corpus make_corpus(const std::vector<std::string_view>& data, const std::function<void()>& tick = [] {}) {
    Corpus co;
    std::unordered_map<std::string_view, int> index;
    std::vector<bool> in_train;
    co.files.resize(data.size());
    for (size_t f = 0; f < data.size(); f++) {
        tick();
        std::span<const uint8_t> d((const uint8_t*)data[f].data(), data[f].size());
        for (auto c : hfs::cdc::split(d)) {
            std::string_view v(data[f].data() + c.off, c.len);
            auto [it, fresh] = index.try_emplace(v, (int)co.cs.size());
            if (fresh) { co.cs.push_back({v}); in_train.push_back(false); }
            co.files[f].push_back(it->second);
            if (f % 5) in_train[it->second] = true;
        }
    }
    for (size_t i = 0; i < co.cs.size(); i++) {
        (in_train[i] ? co.train : co.test).push_back((int)i);
        if (!in_train[i]) co.test_raw += co.cs[i].d.size();
    }
    for (size_t i = 0; i < co.cs.size(); i++) {
        if (i % 1024 == 0) tick();
        features(co.cs[i]);
    }
    if (co.train.empty()) return co;
    std::array<double, DIM> mean{};          // i vettori si somigliano quasi tutti: si toglie la media e si rinormalizza
    for (int i : co.train) for (int d = 0; d < DIM; d++) mean[d] += co.cs[i].v[d] / co.train.size();
    for (auto& c : co.cs) {
        float n = 0;
        for (int d = 0; d < DIM; d++) { c.v[d] -= (float)mean[d]; n += c.v[d] * c.v[d]; }
        if (n > 0) for (auto& x : c.v) x /= std::sqrt(n);
    }
    return co;
}

inline bool enough(const Corpus& co) { return co.train.size() >= 64 && co.test.size() >= 16; }

// Byte compressi dei chunk di verifica; con 'lsh' si provano solo i dizionari candidati.
inline uint64_t eval_test(const Corpus& co, const Dicts& ds, const Lsh* lsh, const std::function<void()>& tick = [] {}) {
    uint64_t n = 0;
    for (size_t j = 0; j < co.test.size(); j++) {
        if (j % 256 == 0) tick();
        const Chunk& c = co.cs[co.test[j]];
        std::vector<int> cand;
        if (lsh) cand = lsh->candidates(c);
        n += best_size(c, ds, lsh ? &cand : nullptr, nullptr);
    }
    return n;
}

// Gruppi di oggi: i file divisi per chiave (tipo) e peso da res::partition; il chunk segue il file.
inline std::vector<int> labels_by_file(const Corpus& co, const std::vector<std::string>& keys, const std::vector<uint64_t>& sizes, int parts = K) {
    std::vector<res::PartItem> items(co.files.size());
    for (size_t f = 0; f < items.size(); f++) { items[f].key = keys[f]; items[f].size = sizes[f]; }
    auto groups = res::partition(items, parts);
    std::vector<int> lab(co.cs.size(), 0);
    for (size_t g = 0; g < groups.size(); g++)
        for (size_t f : groups[g])
            for (int i : co.files[f]) lab[i] = (int)g;
    return lab;
}

// 3. raffinamento con la compressione vera: ogni chunk al dizionario migliore, si riaddestra finche' si risparmia almeno
// lo 0,5%. Il criterio si misura sull'addestramento (la verifica resta intatta). Restituisce le etichette migliori.
inline std::vector<int> refine(const Corpus& co, std::vector<int> lab, const std::function<void()>& tick = [] {},
                               const std::function<void(int, uint64_t)>& note = [](int, uint64_t) {}) {
    Dicts cur = train_dicts(co.cs, co.train, lab, K);
    uint64_t best_total = UINT64_MAX;
    std::vector<int> best_lab = lab;
    for (int round = 0; round < 8; round++) {
        std::vector<int> next = lab;
        uint64_t sum = cur.bytes;
        for (size_t j = 0; j < co.train.size(); j++) {
            if (j % 256 == 0) tick();
            int i = co.train[j], who;
            sum += best_size(co.cs[i], cur, nullptr, &who);
            if (who >= 0) next[i] = who;
        }
        note(round, sum);
        bool small = sum >= best_total - best_total / 200;
        if (sum < best_total) best_total = sum, best_lab = lab;
        if (small) break;
        lab = next;
        tick();
        cur = train_dicts(co.cs, co.train, lab, K);
    }
    return best_lab;
}

}  // namespace hfs::clu

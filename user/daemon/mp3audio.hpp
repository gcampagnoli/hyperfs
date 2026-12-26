// SPDX-License-Identifier: GPL-2.0-or-later
// HyperFS: lato spazio utente del codec MP3 (analisi, codifica, modelli) e somiglianza fra brani.
// La somiglianza e' sull'audio, non sui byte: si ricava lo spettro dai coefficienti quantizzati, dai fattori di scala e
// dal guadagno (senza sintesi), e si riassume il brano per bande di frequenza, variazione nel tempo e ritmo. Due
// codifiche diverse dello stesso brano danno quindi vettori vicini.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <span>
#include <stdexcept>
#include <vector>
#include "hfs_mp3.h"

namespace hfs::mp3 {

constexpr int BANDS = 20, TEMPI = 12, DIM = 2 * BANDS + 1 + TEMPI;
using Features = std::array<float, DIM>;
using Bytes = std::vector<uint8_t>;
using Workspace = std::unique_ptr<hm3_ws>;

inline Workspace workspace() { return Workspace(new hm3_ws); }

// Il file e' un MP3 che vale la pena aprire? (tre frame coerenti, o ID3v2)
inline bool looks_mp3(std::span<const uint8_t> d) {
    if (d.size() >= 10 && !memcmp(d.data(), "ID3", 3)) return true;
    size_t at = 0;
    for (int i = 0; i < 3; i++) {
        hm3_frame f{};
        if (at + 4 > d.size() || !hm3_frame_header(d.data() + at, &f)) return false;
        at += f.len;
    }
    return true;
}

// Divide il blocco (al piu' HM3_BLOCK byte) in frame e byte presi come sono, e stabilisce quali frame si riscrivono
// identici. false se il blocco non e' rappresentabile.
inline bool parse(hm3_ws& k, std::span<const uint8_t> d) {
    if (d.empty() || d.size() > HM3_BLOCK) return false;
    size_t i = 0, lit = 0, total = 0;
    k.nframes = k.nitems = 0;
    auto flush = [&](size_t end) {
        if (end > lit) k.item[k.nitems++] = {(hm3_u32)lit, (hm3_u32)(end - lit), -1};
    };
    while (d.size() >= i + 10 && !memcmp(&d[i], "ID3", 3)) {
        size_t s = 0;
        for (int j = 6; j < 10; j++) s = s * 128 + (d[i + j] & 127);
        i = std::min(d.size(), i + 10 + s);
    }
    while (i < d.size()) {
        hm3_frame f{};
        if (i + 4 <= d.size() && hm3_frame_header(&d[i], &f) && i + f.len <= d.size()) {
            if (k.nframes >= HM3_MAX_FRAMES || k.nitems + 3 >= HM3_MAX_ITEMS) return false;
            flush(i);
            const uint8_t* p = &d[i] + 4;
            if (!(f.h[1] & 1)) { f.crc[0] = p[0]; f.crc[1] = p[1]; p += 2; }
            const size_t sl = f.nch == 1 ? 17 : 32;
            hm3_bitr r{p, (hm3_u32)(sl * 8), 0, 0};
            hm3_side_fields(&f, &r, nullptr);
            memcpy(k.main + total, p + sl, f.data_len);
            total += f.data_len;
            k.item[k.nitems++] = {0, 0, (hm3_i32)k.nframes};
            i += f.len;
            lit = i;
            k.frame[k.nframes++] = f;
        } else {
            i++;
        }
    }
    flush(d.size());
    // interpreta i granuli; un frame che non torna identico resta fra i bit presi come sono
    size_t off = 0, cursor = 0;
    std::vector<uint8_t> scratch;
    for (hm3_u32 n = 0; n < k.nframes; n++) {
        hm3_frame& f = k.frame[n];
        const size_t start = off * 8 - (size_t)f.mdb * 8, limit = (off + f.data_len) * 8;
        bool ok = off >= f.mdb && start >= cursor;
        off += f.data_len;
        if (!ok) continue;
        hm3_bitr r{k.main, (hm3_u32)limit, (hm3_u32)start, 0};
        for (int gr = 0; gr < 2 && ok; gr++)
            for (int c = 0; c < f.nch && ok; c++) {
                const hm3_u16* g = f.g[gr][c];
                const uint32_t from = r.pos, p23 = g[HM3_P23];
                ok = from + p23 <= limit && hm3_dec_granule(&r, g, f.scfsi[c], gr, f.sr, &k.q) && r.pos == from + p23;
                if (!ok) break;
                scratch.assign((p23 + 7) / 8 + 1024, 0);
                hm3_bitw w{scratch.data(), (hm3_u32)(scratch.size() * 8), 0, 0};
                ok = hm3_enc_granule(&w, g, f.sr, &k.q) == p23 && !w.over;
                hm3_bitr a{k.main, (hm3_u32)limit, from, 0}, b{scratch.data(), (hm3_u32)(scratch.size() * 8), 0, 0};
                for (uint32_t j = 0; ok && j < p23; j++) ok = hm3_get1(&a) == hm3_get1(&b);
            }
        if (ok) f.parsed = 1, cursor = r.pos;
    }
    return true;
}

// Codifica un blocco: lunghezza originale + flusso. Vuoto se non rende o non si ricostruisce identico.
inline Bytes encode(hm3_ws& k, const uint8_t* model, std::span<const uint8_t> d, size_t cap) {
    if (!parse(k, d)) return {};
    Bytes o(std::min(cap, d.size()));
    if (o.size() < 16) return {};
    for (int i = 0; i < 4; i++) o[i] = (uint8_t)(d.size() >> (8 * i));
    hm3_reset(&k, model, 1);
    k.out = o.data() + 4;
    k.out_cap = (hm3_u32)o.size() - 4;
    hm3_code_block(&k, d.data(), nullptr, 0);
    for (int i = 0; i < 4; i++) { hm3_emit(&k, (uint8_t)(k.lo >> 24)); k.lo <<= 8; }
    if (k.err || k.out_len > k.out_cap) return {};
    o.resize(4 + k.out_len);
    Bytes back(d.size());
    if (hm3_decode(&k, model, o.data(), (hm3_u32)o.size(), back.data(), (hm3_u32)back.size()) || memcmp(back.data(), d.data(), d.size()))
        return {};
    return o;
}

// ---------------------------------------------------------------- modelli
// Intestazione (HM3_MODEL_HDR byte): sigla, versione, numero di brani, centroide delle caratteristiche.
struct ModelInfo { uint32_t tracks = 0; Features centroid{}; };
inline bool model_info(std::span<const uint8_t> m, ModelInfo& out) {
    uint32_t h[3];
    if (m.size() != HM3_MODEL_SIZE) return false;
    memcpy(h, m.data(), sizeof h);
    if (h[0] != HM3_MODEL_MAGIC || h[1] != HM3_MODEL_VERSION) return false;
    out.tracks = h[2];
    memcpy(out.centroid.data(), m.data() + 16, sizeof(float) * DIM);
    return true;
}

// Allena un modello sull'inizio di ciascun brano (al piu' `per_file` byte, `budget` in tutto).
inline Bytes train(hm3_ws& k, const std::vector<std::span<const uint8_t>>& heads, const Features& centroid, uint32_t tracks) {
    hm3_reset(&k, nullptr, 1);
    uint8_t sink[64];
    for (auto h : heads)
        for (size_t off = 0; off < h.size(); off += HM3_BLOCK) {
            auto part = h.subspan(off, std::min<size_t>(HM3_BLOCK, h.size() - off));
            if (!parse(k, part)) continue;
            // le statistiche dei contesti restano da un blocco all'altro; il resto riparte come in decodifica
            auto ctx = std::make_unique<Bytes>((const uint8_t*)k.ctx, (const uint8_t*)k.ctx + sizeof k.ctx);
            auto mctx = std::make_unique<Bytes>((const uint8_t*)k.mctx, (const uint8_t*)k.mctx + sizeof k.mctx);
            hm3_reset(&k, nullptr, 1);
            memcpy(k.ctx, ctx->data(), sizeof k.ctx);
            memcpy(k.mctx, mctx->data(), sizeof k.mctx);
            k.out = sink;
            k.out_cap = 0;
            hm3_code_block(&k, part.data(), nullptr, 0);
        }
    Bytes m(HM3_MODEL_SIZE, 0);
    const uint32_t h[3] = {HM3_MODEL_MAGIC, HM3_MODEL_VERSION, tracks};
    memcpy(m.data(), h, sizeof h);
    static_assert(16 + sizeof(float) * DIM <= HM3_MODEL_HDR);
    memcpy(m.data() + 16, centroid.data(), sizeof(float) * DIM);
    memcpy(m.data() + HM3_MODEL_HDR, k.ctx, sizeof k.ctx);
    memcpy(m.data() + HM3_MODEL_HDR + sizeof k.ctx, k.mctx, sizeof k.mctx);
    return m;
}

// ---------------------------------------------------------------- caratteristiche dell'audio
class Analyzer {
public:
    // Aggiunge i blocchi di un tratto del file (chiamare in ordine).
    void add(hm3_ws& k, std::span<const uint8_t> d) {
        for (size_t off = 0; off < d.size(); off += HM3_BLOCK)
            if (parse(k, d.subspan(off, std::min<size_t>(HM3_BLOCK, d.size() - off)))) block(k);
    }
    bool enough() const { return env_.size() >= 400; }        // circa 5 secondi
    Features finish() const {
        Features f{};
        if (env_.empty()) return f;
        const double n = (double)env_.size();
        for (int b = 0; b < BANDS; b++) {
            f[b] = (float)(sum_[b] / n);
            f[BANDS + b] = (float)std::sqrt(std::max(0.0, sum2_[b] / n - (sum_[b] / n) * (sum_[b] / n)));
        }
        double flux = 0, mean = 0;
        std::vector<double> on(env_.size(), 0.0);
        for (size_t i = 1; i < env_.size(); i++) on[i] = std::max(0.0f, env_[i] - env_[i - 1]), flux += on[i];
        f[2 * BANDS] = (float)(flux / n);
        mean = flux / n;
        double e0 = 1e-9;
        for (double v : on) e0 += (v - mean) * (v - mean);
        // autocorrelazione degli attacchi per ritardi fra 180 e 60 battiti al minuto (granuli a circa 76 al secondo)
        for (int t = 0; t < TEMPI; t++) {
            const size_t lag = (size_t)std::llround(25.0 * std::pow(3.0, (double)t / (TEMPI - 1)));
            double s = 0;
            for (size_t i = lag; i < on.size(); i++) s += (on[i] - mean) * (on[i - lag] - mean);
            f[2 * BANDS + 1 + t] = (float)(s / e0);
        }
        return f;
    }

private:
    void block(hm3_ws& k) {
        static const int pretab[22] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 3, 2, 0};
        static const float sr_hz[3] = {44100, 48000, 32000};
        uint32_t off = 0;
        for (uint32_t n = 0; n < k.nframes; n++) {
            hm3_frame& f = k.frame[n];
            const uint32_t start = off * 8 - f.mdb * 8, limit = (off + f.data_len) * 8;
            off += f.data_len;
            if (!f.parsed) continue;
            hm3_bitr r{k.main, limit, start, 0};
            for (int gr = 0; gr < 2; gr++) {
                double e[BANDS] = {};
                for (int c = 0; c < f.nch; c++) {
                    const hm3_u16* g = f.g[gr][c];
                    if (!hm3_dec_granule(&r, g, f.scfsi[c], gr, f.sr, &k.q)) return;
                    hm3_u16 fm[576];
                    hm3_freq_map(g, f.sr, fm);
                    const bool shortb = g[HM3_WSF] && g[HM3_BT] == 2;
                    const double gain = std::pow(2.0, ((int)g[HM3_GAIN] - 210) / 2.0), step = g[HM3_SCALE] ? 1.0 : 0.5;
                    // fattore di scala della riga (blocchi lunghi; nei corti lo si trascura)
                    double sfg[22];
                    for (int b = 0, at = 0; b < 22; b++) {
                        int v = 0;
                        if (!shortb && b < 21) {
                            // con scfsi il secondo granulo riusa quelli del primo, qui non ripetuti: si usa 0
                            if (at < k.q.nsf && k.q.sfband[at] == b) v = k.q.sf[at++];
                        }
                        sfg[b] = std::pow(2.0, -2.0 * step * (v + (g[HM3_PRE] ? pretab[b] : 0)));
                    }
                    for (int i = 0, b = 0; i < 576; i++) {
                        while (b < 21 && i >= hm3_sfb_l[f.sr][b + 1]) b++;
                        const int x = k.q.x[i];
                        if (!x) continue;
                        const double a = std::pow((double)std::abs(x), 8.0 / 3.0) * gain * (shortb ? 1.0 : sfg[b]);
                        const double hz = (fm[i] + 0.5) * sr_hz[f.sr] / 1152.0;
                        if (hz >= 16000) continue;                 // oltre dipende dal codificatore, non dal brano
                        const int band = std::clamp((int)(BANDS * std::log(std::max(hz, 40.0) / 40.0) / std::log(400.0)), 0, BANDS - 1);
                        e[band] += a;
                    }
                }
                double l[BANDS], avg = 0, tot = 0;
                for (int b = 0; b < BANDS; b++) l[b] = std::log10(e[b] + 1e-9), avg += l[b] / BANDS, tot += e[b];
                if (tot < 1e-7) continue;                        // silenzio
                for (int b = 0; b < BANDS; b++) sum_[b] += l[b] - avg, sum2_[b] += (l[b] - avg) * (l[b] - avg);
                env_.push_back((float)std::log10(tot));
            }
        }
    }
    double sum_[BANDS] = {}, sum2_[BANDS] = {};
    std::vector<float> env_;
};

// ---------------------------------------------------------------- somiglianza
// Ogni dimensione portata a media zero e varianza uno sull'insieme dato.
inline std::vector<Features> standardize(std::vector<Features> v) {
    for (int d = 0; d < DIM && !v.empty(); d++) {
        double m = 0, s = 0;
        for (auto& f : v) m += f[d] / v.size();
        for (auto& f : v) s += (f[d] - m) * (f[d] - m) / v.size();
        const double sd = std::sqrt(s) > 1e-9 ? std::sqrt(s) : 1.0;
        // ritmo e flusso: meno dimensioni delle bande, ma non devono pesare di piu' ciascuna
        const double w = d > 2 * BANDS ? 0.7 : 1.0;
        for (auto& f : v) f[d] = (float)(w * (f[d] - m) / sd);
    }
    return v;
}
inline double distance(const Features& a, const Features& b) {
    double s = 0;
    for (int d = 0; d < DIM; d++) s += (a[d] - b[d]) * (double)(a[d] - b[d]);
    return std::sqrt(s);
}
// Un iperarco per brano: se stesso e i suoi k vicini piu' simili (indici).
inline std::vector<std::vector<int>> neighbours(const std::vector<Features>& raw, int knn = 6) {
    const auto v = standardize(raw);
    std::vector<std::vector<int>> edges;
    for (size_t i = 0; i < v.size(); i++) {
        std::vector<std::pair<double, int>> d;
        for (size_t j = 0; j < v.size(); j++)
            if (j != i) d.push_back({distance(v[i], v[j]), (int)j});
        const size_t n = std::min<size_t>(knn, d.size());
        std::partial_sort(d.begin(), d.begin() + n, d.end());
        std::vector<int> e{(int)i};
        for (size_t j = 0; j < n; j++) e.push_back(d[j].second);
        if (e.size() > 1) edges.push_back(std::move(e));
    }
    return edges;
}

}  // namespace hfs::mp3

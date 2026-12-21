// Dedup gerarchica ricorsiva (politica): trova nelle liste di riferimenti di primo livello dei file PACKED successioni
// che si ripetono e le raccoglie in sequenze condivise (nodi annidati fino a HFS_SEQ_MAX_DEPTH). Il kernel esegue e verifica
// (HYPERFS_IOC_SEQ_APPLY); qui si decide solo cosa fattorizzare.
//
// Algoritmo (Re-Pair con estensione di corsa): a ogni giro si contano le coppie adiacenti di simboli; per le piu' frequenti si
// raccolgono le occorrenze ancora valide, si estende la corsa a destra e a sinistra finche' il guadagno cresce, si scelgono
// occorrenze che non si sovrappongono e, se il guadagno netto basta, si crea il nodo e si sostituiscono. I nodi creati
// diventano simboli dei giri successivi: cosi' nascono i livelli superiori (una copia di un file grande diventa un solo
// riferimento a un nodo di profondita' 2-3). Costo di un'occorrenza risparmiata: 12 byte per riferimento; costo di un nodo:
// 64 byte di elemento + 12 per figlio.
#pragma once
#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <unordered_map>
#include <vector>
#include "hyperfs_ctl.hpp"
#include "hyperfs_format.h"

namespace hfs {

struct SeqOpts {
    uint64_t min_gain = 256;                 // byte netti sotto i quali un nodo non si crea
    unsigned max_rounds = 12;
    unsigned max_depth = HFS_SEQ_MAX_DEPTH;
    unsigned max_kids = HFS_SEQ_MAX_REFS;
    unsigned min_reuse_kids = 4;             // una sequenza esistente di profondita' 1 si riusa solo se ha almeno tanti figli (ogni riuso risparmia (figli-1) x 12 byte)
};

// Sequenza gia' presente nel volume (letta con SEQ_READ): il planner ne riconosce le successioni nei file.
struct SeqKnown { uint64_t id = 0; uint32_t len = 0; uint8_t depth = 1; std::vector<hfs_ref_info> kids; };

struct SeqPlanOp { uint32_t file, start, count, node; };      // start: indice nel vettore del file AL MOMENTO dell'operazione
struct SeqNode { std::vector<uint32_t> kids; uint8_t depth = 1; uint64_t len = 0; uint32_t uses = 0; uint64_t existing = 0; };   // existing != 0: sequenza gia' nel volume (seq_id)
struct SeqSymInfo { uint64_t id = 0; uint32_t len = 0; uint8_t kind = HFS_REF_CHUNK, depth = 0; int32_t node = -1; };

struct SeqPlan {
    std::vector<SeqSymInfo> syms;
    std::vector<SeqNode> nodes;
    std::vector<SeqPlanOp> ops;              // nell'ordine di applicazione (per file, l'ordine e' quello da rispettare)
    std::vector<std::vector<uint32_t>> final_lists;   // dopo il piano (per i controlli)
    uint64_t refs_before = 0, refs_after = 0, node_bytes = 0, saved_bytes = 0, reused_nodes = 0, reused_ops = 0;
    int64_t net() const { return (int64_t)saved_bytes - (int64_t)node_bytes; }
};

namespace seqdetail {
struct Fenwick {
    std::vector<int32_t> t;
    void init(size_t n) { t.assign(n + 1, 0); for (size_t i = 1; i <= n; i++) { t[i] += 1; size_t j = i + (i & -i); if (j <= n) t[j] += t[i]; } }
    void add(size_t i, int d) { for (i++; i < t.size(); i += i & -i) t[i] += d; }
    int sum_before(size_t i) const { int s = 0; for (; i > 0; i -= i & -i) s += t[i]; return s; }   // celle vive in [0, i)
};
struct Cell { uint32_t sym; int32_t nxt, prv; bool dead = false; };
inline int64_t gain(uint64_t n, uint64_t k) { return (int64_t)n * (int64_t)(k - 1) * 12 - (int64_t)(64 + 12 * k); }
}

// files[i] = riferimenti di primo livello del file i (chunk e sequenze gia' esistenti, come simboli opachi).
inline SeqPlan seq_plan(const std::vector<std::vector<hfs_ref_info>>& files, const SeqOpts& o = {}, const std::vector<SeqKnown>& known = {}) {
    using namespace seqdetail;
    SeqPlan P;
    std::map<std::pair<uint8_t, uint64_t>, uint32_t> symidx;
    std::vector<std::vector<Cell>> F(files.size());
    std::vector<Fenwick> fw(files.size());
    auto sym_of = [&](const hfs_ref_info& r) {
        auto key = std::make_pair((uint8_t)r.kind, r.id);
        auto it = symidx.find(key);
        if (it != symidx.end()) return it->second;
        uint32_t s = (uint32_t)P.syms.size();
        P.syms.push_back({r.id, r.len, r.kind, r.kind == HFS_REF_SEQ ? r.depth : uint8_t(0), -1});
        symidx[key] = s;
        return s;
    };
    for (size_t f = 0; f < files.size(); f++) {
        size_t n = files[f].size();
        F[f].resize(n);
        for (size_t i = 0; i < n; i++) F[f][i] = {sym_of(files[f][i]), i + 1 < n ? int32_t(i + 1) : -1, int32_t(i) - 1, false};
        fw[f].init(n);
        P.refs_before += n;
    }
    // 0. Riconoscimento delle sequenze esistenti: dal livello piu' basso, le corse di riferimenti che coincidono con i figli di una
    //    sequenza gia' nel volume si sostituiscono con essa (nessun nodo nuovo: il kernel verifica la successione appiattita).
    if (!known.empty()) {
        std::vector<size_t> order;
        for (size_t i = 0; i < known.size(); i++) if (known[i].kids.size() >= 2 && (known[i].depth > 1 || known[i].kids.size() >= o.min_reuse_kids)) order.push_back(i);   // i livelli alti raccolgono solo simboli gia' riusati
        std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return known[a].depth < known[b].depth; });
        std::map<uint64_t, uint32_t> node_of;
        for (size_t at = 0; at < order.size();) {
            size_t end = at; while (end < order.size() && known[order[end]].depth == known[order[at]].depth) end++;
            struct K { size_t k; std::vector<uint32_t> ks; uint32_t sidx; };
            std::unordered_map<uint32_t, std::vector<K>> by_first;
            for (size_t i = at; i < end; i++) {
                const auto& kn = known[order[i]];
                K k; k.k = order[i];
                for (auto& r : kn.kids) k.ks.push_back(sym_of(r));
                hfs_ref_info self{}; self.id = kn.id; self.len = kn.len; self.kind = HFS_REF_SEQ; self.depth = kn.depth;
                k.sidx = sym_of(self);
                by_first[k.ks[0]].push_back(std::move(k));
            }
            for (auto& [s, v] : by_first) std::sort(v.begin(), v.end(), [](const K& a, const K& b) { return a.ks.size() > b.ks.size(); });
            for (size_t f = 0; f < F.size(); f++)
                for (int32_t c = F[f].empty() ? -1 : 0; c >= 0; c = F[f][c].nxt) {
                    auto it = by_first.find(F[f][c].sym);
                    if (it == by_first.end()) continue;
                    for (auto& k : it->second) {
                        int32_t x = c; size_t m = 0;
                        while (m < k.ks.size() && x >= 0 && F[f][x].sym == k.ks[m]) { x = F[f][x].nxt; m++; }
                        if (m != k.ks.size()) continue;
                        const auto& kn = known[k.k];
                        auto nit = node_of.find(kn.id);
                        if (nit == node_of.end()) {
                            SeqNode nd; nd.kids = k.ks; nd.depth = kn.depth; nd.len = kn.len; nd.existing = kn.id;
                            nit = node_of.emplace(kn.id, (uint32_t)P.nodes.size()).first;
                            P.nodes.push_back(nd);
                            P.reused_nodes++;
                        }
                        P.ops.push_back({(uint32_t)f, (uint32_t)fw[f].sum_before(c), (uint32_t)k.ks.size(), nit->second});
                        P.nodes[nit->second].uses++;
                        P.reused_ops++;
                        P.saved_bytes += (uint64_t)(k.ks.size() - 1) * 12;
                        int32_t d = F[f][c].nxt;
                        F[f][c].sym = k.sidx;
                        for (size_t i = 1; i < k.ks.size(); i++) { int32_t nx = F[f][d].nxt; fw[f].add(d, -1); F[f][d].dead = true; d = nx; }
                        F[f][c].nxt = d;
                        if (d >= 0) F[f][d].prv = c;
                        break;
                    }
                }
            at = end;
        }
    }
    auto pair_depth = [&](uint32_t a, uint32_t b) { return 1u + std::max(P.syms[a].depth, P.syms[b].depth); };
    for (unsigned round = 0; round < o.max_rounds; round++) {
        // 1. conteggio delle coppie (corse di simboli uguali: solo coppie non sovrapposte)
        std::unordered_map<uint64_t, uint32_t> cnt;
        for (size_t f = 0; f < F.size(); f++) {
            int32_t last_taken = -2;
            for (int32_t c = F[f].empty() ? -1 : 0; c >= 0; c = F[f][c].nxt) {
                int32_t nx = F[f][c].nxt;
                if (nx < 0) break;
                uint32_t a = F[f][c].sym, b = F[f][nx].sym;
                int32_t pv = F[f][c].prv;
                if (a == b && pv >= 0 && last_taken == pv && F[f][pv].sym == a) { last_taken = -2; continue; }
                cnt[(uint64_t)a << 32 | b]++;
                last_taken = c;
            }
        }
        std::vector<std::pair<uint32_t, uint64_t>> cand;
        for (auto& [k, n] : cnt)
            if (n >= 2 && pair_depth(uint32_t(k >> 32), uint32_t(k)) <= o.max_depth) cand.push_back({n, k});
        if (cand.empty()) break;
        std::sort(cand.begin(), cand.end(), [](auto& x, auto& y) { return x.first != y.first ? x.first > y.first : x.second < y.second; });
        if (cand.size() > 65536) cand.resize(65536);
        std::unordered_map<uint64_t, std::vector<std::pair<uint32_t, int32_t>>> occ;
        for (auto& [n, k] : cand) occ[k].reserve(n);
        for (size_t f = 0; f < F.size(); f++)
            for (int32_t c = F[f].empty() ? -1 : 0; c >= 0; c = F[f][c].nxt) {
                int32_t nx = F[f][c].nxt;
                if (nx < 0) break;
                auto it = occ.find((uint64_t)F[f][c].sym << 32 | F[f][nx].sym);
                if (it != occ.end()) it->second.push_back({(uint32_t)f, c});
            }
        bool made = false;
        for (auto& [n0, k0] : cand) {
            uint32_t a = uint32_t(k0 >> 32), b = uint32_t(k0);
            // occorrenze ancora valide
            std::vector<std::pair<uint32_t, int32_t>> cur;
            for (auto& [f, c] : occ[k0]) {
                if (F[f][c].dead || F[f][c].sym != a) continue;
                int32_t nx = F[f][c].nxt;
                if (nx >= 0 && F[f][nx].sym == b) cur.push_back({f, c});
            }
            if (cur.size() < 2) continue;
            std::vector<uint32_t> run{a, b};
            // ogni occorrenza: prima cella e ultima cella della corsa
            struct Occ { uint32_t f; int32_t first, last; };
            std::vector<Occ> oc;
            for (auto& [f, c] : cur) oc.push_back({f, c, F[f][c].nxt});
            auto run_len = [&] { uint64_t l = 0; for (auto s : run) l += P.syms[s].len; return l; };
            auto run_depth = [&] { unsigned d = 0; for (auto s : run) d = std::max<unsigned>(d, P.syms[s].depth); return d + 1; };
            for (int dir = 0; dir < 2; dir++) {                  // 0 = destra, 1 = sinistra
                while (run.size() < o.max_kids) {
                    std::unordered_map<uint32_t, uint32_t> g;
                    for (auto& x : oc) {
                        int32_t nx = dir == 0 ? F[x.f][x.last].nxt : F[x.f][x.first].prv;
                        if (nx >= 0) g[F[x.f][nx].sym]++;
                    }
                    uint32_t best = ~0u, bn = 0;
                    for (auto& [s, n] : g) if (n > bn || (n == bn && s < best)) { best = s; bn = n; }
                    if (bn < 2) break;
                    if (std::max<unsigned>(run_depth(), 1 + P.syms[best].depth) > o.max_depth) break;
                    if (run_len() + P.syms[best].len >= 0x80000000ull) break;
                    if (gain(bn, run.size() + 1) <= gain(oc.size(), run.size())) break;
                    std::vector<Occ> keep;
                    for (auto& x : oc) {
                        int32_t nx = dir == 0 ? F[x.f][x.last].nxt : F[x.f][x.first].prv;
                        if (nx >= 0 && F[x.f][nx].sym == best) { if (dir == 0) x.last = nx; else x.first = nx; keep.push_back(x); }
                    }
                    oc.swap(keep);
                    if (dir == 0) run.push_back(best); else run.insert(run.begin(), best);
                }
            }
            // niente sovrapposizioni (le celle sono in ordine di posizione originale)
            std::vector<Occ> sel;
            for (auto& x : oc)
                if (sel.empty() || sel.back().f != x.f || x.first > sel.back().last) sel.push_back(x);
            if (sel.size() < 2 || gain(sel.size(), run.size()) < (int64_t)o.min_gain) continue;
            // nodo nuovo
            uint32_t node = (uint32_t)P.nodes.size();
            SeqNode nd; nd.kids = run; nd.depth = (uint8_t)run_depth(); nd.len = run_len();
            P.nodes.push_back(nd);
            uint32_t sidx = (uint32_t)P.syms.size();
            P.syms.push_back({0, (uint32_t)nd.len, HFS_REF_SEQ, nd.depth, (int32_t)node});
            for (auto& x : sel) {
                uint32_t f = x.f;
                int32_t start = fw[f].sum_before(x.first);
                P.ops.push_back({f, (uint32_t)start, (uint32_t)run.size(), node});
                // la prima cella diventa il nodo, le altre muoiono
                int32_t c = F[f][x.first].nxt;
                F[f][x.first].sym = sidx;
                for (size_t i = 1; i < run.size(); i++) { int32_t nx = F[f][c].nxt; fw[f].add(c, -1); F[f][c].dead = true; c = nx; }
                F[f][x.first].nxt = c;
                if (c >= 0) F[f][c].prv = x.first;
            }
            P.nodes[node].uses = (uint32_t)sel.size();
            P.saved_bytes += (uint64_t)sel.size() * (run.size() - 1) * 12;
            P.node_bytes += 64 + 12 * run.size();
            made = true;
        }
        if (!made) break;
    }
    P.final_lists.resize(F.size());
    for (size_t f = 0; f < F.size(); f++) {
        for (int32_t c = 0; c >= 0; c = F[f][c].nxt) P.final_lists[f].push_back(F[f][c].sym);
        P.refs_after += P.final_lists[f].size();
    }
    return P;
}

struct SeqApplyStats { uint64_t files = 0, ops = 0, nodes = 0, failed_files = 0; std::string last_error; };

// Esegue il piano nel kernel, file per file, nell'ordine dei file; per ogni nodo la prima operazione (in questo ordine)
// lo crea, le altre lo riusano (il kernel ne verifica la successione). Un file che cambia o e' aperto si salta con
// le sue operazioni: i nodi che avrebbe creato li creera' il primo file successivo che li usa.
inline SeqApplyStats seq_apply_plan(Control& c, const std::vector<uint64_t>& inos, const std::vector<uint64_t>& gens, const SeqPlan& P,
                                    const std::function<void()>& pause = {}) {
    SeqApplyStats st;
    std::vector<std::vector<const SeqPlanOp*>> per(inos.size());
    for (auto& op : P.ops) per[op.file].push_back(&op);
    std::vector<uint32_t> real(P.nodes.size(), 0);
    for (size_t i = 0; i < P.nodes.size(); i++) real[i] = (uint32_t)P.nodes[i].existing;
    for (size_t f = 0; f < inos.size(); f++) {
        if (per[f].empty()) continue;
        if (pause) pause();
        bool failed = false;
        for (size_t at = 0; at < per[f].size() && !failed; at += HFS_SEQ_OPS_MAX) {
            size_t n = std::min<size_t>(HFS_SEQ_OPS_MAX, per[f].size() - at);
            std::vector<hfs_seq_op> ops(n);
            for (size_t i = 0; i < n; i++) {
                auto* o = per[f][at + i];
                ops[i] = {o->start, o->count, real[o->node], 0};
            }
            try {
                int err = 0;
                uint32_t done = c.seq_apply(inos[f], gens[f], ops, &err);
                for (uint32_t i = 0; i < done; i++) { auto* o = per[f][at + i]; if (!real[o->node]) st.nodes++; real[o->node] = ops[i].out_id; }
                st.ops += done;
                if (done < n) failed = true;
            } catch (const std::exception& e) { failed = true; st.last_error = e.what(); }
        }
        if (failed) st.failed_files++; else st.files++;
    }
    return st;
}

}  // namespace hfs

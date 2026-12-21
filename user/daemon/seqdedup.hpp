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
#include <set>
#include <string>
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
        for (int32_t c = F[f].empty() ? -1 : 0; c >= 0; c = F[f][c].nxt) P.final_lists[f].push_back(F[f][c].sym);
        P.refs_after += P.final_lists[f].size();
    }
    return P;
}

struct SeqApplyStats { uint64_t files = 0, ops = 0, nodes = 0, failed_files = 0, reused_ops = 0, saved_bytes = 0, node_bytes = 0; std::string last_error; };

// Esegue il piano nel kernel, file per file, nell'ordine dei file; per ogni nodo la prima operazione (in questo ordine)
// lo crea, le altre lo riusano (il kernel ne verifica la successione). Un file che cambia o e' aperto si salta con
// le sue operazioni: i nodi che avrebbe creato li creera' il primo file successivo che li usa.
template <class Ctl>
inline SeqApplyStats seq_apply_plan(Ctl& c, const std::vector<uint64_t>& inos, const std::vector<uint64_t>& gens, const SeqPlan& P,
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
                for (uint32_t i = 0; i < done; i++) {
                    auto* o = per[f][at + i];
                    if (!real[o->node]) { st.nodes++; st.node_bytes += 64 + 12 * P.nodes[o->node].kids.size(); }
                    real[o->node] = ops[i].out_id;
                    st.saved_bytes += uint64_t(o->count - 1) * 12;
                    if (P.nodes[o->node].existing) st.reused_ops++;
                }
                st.ops += done;
                if (done < n) failed = true;
            } catch (const std::exception& e) { failed = true; st.last_error = e.what(); }
        }
        if (failed) st.failed_files++; else st.files++;
    }
    return st;
}

// ------------------------------------------------------------------ simulazione fedele
// In simulazione il volume non cambia: i file gia' pianificati e le sequenze nuove si tengono qui, con identificativi
// temporanei (bit 63, mai scambiabili con quelli del volume), e i lotti successivi li leggono al posto del volume.
inline constexpr uint64_t SEQ_VIRTUAL = 1ull << 63;
struct SeqSim {
    std::unordered_map<uint64_t, std::vector<hfs_ref_info>> files;     // ino -> riferimenti di primo livello simulati
    uint64_t next_id = SEQ_VIRTUAL, refs = 0;                          // refs: riferimenti tenuti in memoria (file + figli)
    uint64_t bytes() const { return refs * sizeof(hfs_ref_info); }

    void set(uint64_t ino, std::vector<hfs_ref_info> v) {
        auto& L = files[ino];
        refs -= L.size(); L = std::move(v); refs += L.size();
    }
    // `pos` != nullptr: le liste del piano sono finestre di un solo file, e la finestra [*pos, *pos + len) si sostituisce
    // (il file deve gia' essere in `files`).
    void apply(const std::vector<uint64_t>& inos, const SeqPlan& P, std::map<uint64_t, SeqKnown>& cache, const uint64_t* pos = nullptr, uint64_t len = 0) {
        std::vector<std::vector<const SeqPlanOp*>> per(inos.size());
        for (auto& op : P.ops) per[op.file].push_back(&op);
        std::vector<uint64_t> id(P.nodes.size(), 0), fresh;
        for (size_t n = 0; n < P.nodes.size(); n++) id[n] = P.nodes[n].existing;
        for (auto& v : per) for (auto* op : v) if (!id[op->node]) { id[op->node] = next_id++; fresh.push_back(op->node); }   // stesso ordine dell'applicazione
        auto ref = [&](uint32_t s) {
            hfs_ref_info r{};
            const SeqSymInfo& x = P.syms[s];
            if (x.node < 0) { r.id = x.id; r.len = x.len; r.kind = x.kind; r.depth = x.depth; }
            else { r.id = id[x.node]; r.len = (uint32_t)P.nodes[x.node].len; r.kind = HFS_REF_SEQ; r.depth = P.nodes[x.node].depth; }
            return r;
        };
        for (uint64_t n : fresh) {
            SeqKnown k; k.id = id[n]; k.len = (uint32_t)P.nodes[n].len; k.depth = P.nodes[n].depth;
            for (uint32_t s : P.nodes[n].kids) k.kids.push_back(ref(s));
            refs += k.kids.size();
            cache.emplace(k.id, std::move(k));
        }
        for (size_t f = 0; f < inos.size(); f++) {
            if (per[f].empty()) continue;
            std::vector<hfs_ref_info> L;
            for (uint32_t s : P.final_lists[f]) L.push_back(ref(s));
            if (pos) {
                auto& all = files.at(inos[f]);
                refs -= all.size();
                all.erase(all.begin() + (long)*pos, all.begin() + (long)(*pos + len));
                all.insert(all.begin() + (long)*pos, L.begin(), L.end());
                refs += all.size();
            } else set(inos[f], std::move(L));
        }
    }
};

// ------------------------------------------------------------------ passata incrementale con memoria limitata
// Il planner tiene in memoria tutte le liste del lotto (celle, indici di Fenwick, conteggi delle coppie, occorrenze: ~96 byte per
// riferimento). Con molti file non entrano: si pianifica a LOTTI. I file si ordinano per il piu' piccolo id di chunk che
// contengono (un min-hash: i file che condividono contenuto tendono a stare vicini), si tagliano lotti entro il tetto, e
// ogni lotto applicato lascia nel volume sequenze che i lotti successivi riconoscono e riusano (F23): l'apprendimento passa da
// un lotto all'altro attraverso il volume, non attraverso la memoria. Si ripassa finche' una passata non produce piu' operazioni.
struct SeqRunOpts {
    SeqOpts plan;
    uint64_t mem_bytes = 256ull << 20;       // tetto di memoria del planner (per lotto)
    uint64_t bytes_per_ref = 96;             // stima conservativa
    uint64_t batch_refs = 0;                 // 0 = ricavato dal tetto di memoria (solo per le prove: lotti piccoli)
    unsigned max_passes = 3;
    uint32_t max_known = 20000;              // sequenze note tenute in memoria (oltre, si rileggono quando servono)
    bool apply = false;
    std::function<void()> pause;
    std::function<void(const std::string&)> log;
};
struct SeqRunResult {
    uint64_t files = 0, batches = 0, passes = 0, ops = 0, reused_ops = 0, created = 0, failed_files = 0, skipped_big = 0, planned_nodes = 0;
    uint64_t windowed_files = 0, windows = 0;      // file oltre il tetto, lavorati a finestre
    uint64_t deferred = 0;                         // file rinviati; le prime ragioni sono in `reasons`
    std::vector<std::pair<uint64_t, std::string>> reasons;
    uint64_t refs_before = 0, refs_after = 0, peak_batch_refs = 0, known = 0;
    uint64_t planned_ops = 0;               // operazioni pianificate (ops = riuscite; in simulazione coincidono)
    bool partial = false;                   // simulazione interrotta: lo stato simulato superava il tetto di memoria
    int64_t net = 0;
    unsigned deepest = 0;
    std::string last_error;
};

template <class Ctl>                              // Control, o un volume finto nelle prove
inline SeqRunResult seq_run(Ctl& c, const std::vector<uint64_t>& inos, const SeqRunOpts& o) {
    SeqRunResult R;
    struct Ent { uint64_t ino, gen, n, minid; bool skip; };
    std::vector<Ent> ents;
    std::set<uint64_t> top_seqs;                      // sequenze di primo livello dei file (al piu' max_known)
    std::map<uint64_t, SeqKnown> cache;               // le sequenze sono immutabili finche' esistono
    SeqSim sim;                                       // solo in simulazione
    auto defer = [&](Ent& e, const std::string& why) {
        e.skip = true; R.deferred++;
        if (R.reasons.size() < 16) R.reasons.push_back({e.ino, why});
    };
    // una pagina della lista (simulata, se il file e' gia' stato pianificato)
    auto page = [&](uint64_t ino, uint64_t skip, uint64_t max, uint64_t* total) {
        auto it = sim.files.find(ino);
        if (it == sim.files.end()) return c.file_refs_page(ino, skip, (uint32_t)std::min<uint64_t>(max, 4096), total);
        const auto& L = it->second;
        if (total) *total = L.size();
        uint64_t from = std::min<uint64_t>(skip, L.size()), n = std::min<uint64_t>(max, L.size() - from);
        return std::vector<hfs_ref_info>(L.begin() + (long)from, L.begin() + (long)(from + n));
    };
    auto range = [&](uint64_t ino, uint64_t skip, uint64_t max) {
        std::vector<hfs_ref_info> v; uint64_t total = 0;
        do {
            auto p = page(ino, skip + v.size(), max - v.size(), &total);
            if (p.empty()) break;
            v.insert(v.end(), p.begin(), p.end());
        } while (v.size() < max && skip + v.size() < total);
        return v;
    };
    // conta i riferimenti a pagine, senza tenere la lista; falso se il file e' cambiato mentre lo si leggeva
    auto scan = [&](Ent& e) {
        e.gen = c.stats(e.ino).gen;
        e.n = 0; e.minid = ~0ull;
        uint64_t total = 0;
        do {
            auto p = page(e.ino, e.n, 4096, &total);
            if (p.empty()) break;
            e.n += p.size();
            for (auto& r : p) {
                if (r.kind != HFS_REF_SEQ) e.minid = std::min<uint64_t>(e.minid, r.id);
                else if (top_seqs.size() < o.max_known) top_seqs.insert(r.id);
            }
        } while (e.n < total);
        return c.stats(e.ino).gen == e.gen;
    };
    for (uint64_t ino : inos) {
        if (o.pause) o.pause();
        Ent e{ino, 0, 0, ~0ull, false};
        try { if (!scan(e)) { defer(e, "cambiato durante la lettura: riprende alla prossima passata"); continue; } }
        catch (const std::exception& x) { defer(e, std::string("lettura non riuscita (") + x.what() + "): riprende alla prossima passata"); continue; }
        if (e.n) { ents.push_back(e); R.refs_before += e.n; }
    }
    R.refs_after = R.refs_before;
    auto fetch_known = [&]() {
        std::vector<uint64_t> todo(top_seqs.begin(), top_seqs.end());
        std::set<uint64_t> seen(top_seqs.begin(), top_seqs.end());
        std::vector<SeqKnown> out;
        while (!todo.empty() && out.size() < o.max_known) {
            uint64_t id = todo.back(); todo.pop_back();
            auto it = cache.find(id);
            if (it == cache.end()) {
                try {
                    hfs_ioc_seq_read q{};
                    auto kids = c.seq_read(id, &q);
                    SeqKnown k; k.id = id; k.len = (uint32_t)q.len; k.depth = (uint8_t)q.depth; k.kids = std::move(kids);
                    it = cache.emplace(id, std::move(k)).first;
                } catch (const std::exception&) { continue; }          // sparita nel frattempo: simbolo opaco
            }
            for (auto& kid : it->second.kids) if (kid.kind == HFS_REF_SEQ && seen.insert(kid.id).second) todo.push_back(kid.id);
            out.push_back(it->second);
        }
        // oltre il doppio del tetto si buttano le sequenze vere (si rileggono); quelle simulate esistono solo qui
        if (cache.size() > 2ull * o.max_known) for (auto it = cache.begin(); it != cache.end() && it->first < SEQ_VIRTUAL;) it = cache.erase(it);
        return out;
    };
    uint64_t batch_refs = o.batch_refs ? o.batch_refs : std::max<uint64_t>(1000, o.mem_bytes / std::max<uint64_t>(1, o.bytes_per_ref));
    uint64_t pass_ops = 0;
    auto plan = [&](const std::vector<std::vector<hfs_ref_info>>& lists, uint64_t sum) {
        auto known = fetch_known();
        R.known = std::max<uint64_t>(R.known, known.size());
        auto P = seq_plan(lists, o.plan, known);
        R.batches++; R.peak_batch_refs = std::max(R.peak_batch_refs, sum);
        for (auto& n : P.nodes) { R.deepest = std::max<unsigned>(R.deepest, n.depth); if (!n.existing) R.planned_nodes++; }   // ogni nodo nuovo una volta sola
        R.planned_ops += P.ops.size();
        return P;
    };
    // esegue (o simula) il piano; falso se qualche file ha rifiutato
    auto run = [&](const std::vector<uint64_t>& bi, const std::vector<uint64_t>& bg, SeqPlan& P, const uint64_t* pos, uint64_t len) {
        if (P.ops.empty()) return true;
        if (!o.apply) {
            sim.apply(bi, P, cache, pos, len);
            R.ops += P.ops.size(); R.reused_ops += P.reused_ops; R.net += P.net(); pass_ops += P.ops.size();
            return true;
        }
        if (pos) for (auto& op : P.ops) op.start += (uint32_t)*pos;
        auto r = seq_apply_plan(c, bi, bg, P, o.pause);
        R.files += r.files; R.ops += r.ops; R.created += r.nodes; R.failed_files += r.failed_files; pass_ops += r.ops;
        R.reused_ops += r.reused_ops; R.net += (int64_t)r.saved_bytes - (int64_t)r.node_bytes;      // solo cio' che e' riuscito
        if (!r.last_error.empty()) R.last_error = r.last_error;
        return !r.failed_files;
    };
    auto update = [&](Ent& e) {                  // nuovo stato del file dopo il piano
        R.refs_after -= e.n;
        try { scan(e); } catch (const std::exception&) { e.n = 0; }
        R.refs_after += e.n;
    };
    // lo stato simulato ha lo stesso tetto del planner: oltre, il resto non si puo' simulare fedelmente
    auto sim_full = [&] { if (!o.apply && sim.bytes() > o.mem_bytes) R.partial = true; return R.partial; };
    // Un file piu' lungo del tetto si lavora a finestre consecutive: la finestra successiva comincia dopo quella gia'
    // fattorizzata, e riconosce le sequenze create dalle precedenti.
    auto windows = [&](Ent& e) {
        R.windowed_files++;
        const uint64_t files_before = R.files;
        if (!o.apply && !sim.files.count(e.ino)) {
            if (sim.bytes() + e.n * sizeof(hfs_ref_info) > o.mem_bytes) {
                defer(e, "troppo grande da simulare entro il tetto (" + std::to_string(e.n) + " riferimenti): riprende con un tetto piu' alto o in applicazione");
                return;
            }
            sim.set(e.ino, range(e.ino, 0, e.n));
        }
        for (uint64_t pos = 0; pos < e.n;) {
            if (o.pause) o.pause();
            if (c.stats(e.ino).gen != e.gen) { defer(e, "cambiato fra una finestra e l'altra: riprende alla prossima passata"); break; }
            std::vector<std::vector<hfs_ref_info>> one{range(e.ino, pos, batch_refs)};
            uint64_t len = one[0].size();
            if (len < 2) break;
            auto P = plan(one, len);
            R.windows++;
            uint64_t next = pos + P.final_lists[0].size();
            if (!run({e.ino}, {e.gen}, P, &pos, len)) { defer(e, "operazione rifiutata (" + R.last_error + "): riprende alla prossima passata"); break; }
            pos = next;
            uint64_t total = 0; page(e.ino, pos, 1, &total);
            if (pos >= total) break;
        }
        R.files = std::min(R.files, files_before + 1);      // le finestre sono di un solo file
        update(e);
    };
    for (unsigned pass = 0; pass < std::max(1u, o.max_passes) && !R.partial; pass++) {   // stesse passate in simulazione e applicazione
        std::vector<Ent*> cand;
        for (auto& e : ents) if (e.n >= 2 && !e.skip) cand.push_back(&e);
        std::sort(cand.begin(), cand.end(), [](Ent* a, Ent* b) { return a->minid != b->minid ? a->minid < b->minid : a->ino < b->ino; });
        pass_ops = 0;
        for (size_t at = 0; at < cand.size() && !R.partial;) {
            size_t end = at; uint64_t sum = 0;
            while (end < cand.size() && cand[end]->n <= batch_refs && sum + cand[end]->n <= batch_refs) { sum += cand[end]->n; end++; }
            if (end == at) {
                if (batch_refs < 2) { R.skipped_big++; defer(*cand[at], "tetto di memoria insufficiente per una finestra: riprende con un tetto piu' alto"); }
                else windows(*cand[at]);
                at++;
                if (sim_full()) break;
                continue;
            }
            if (o.pause) o.pause();
            std::vector<uint64_t> bi, bg; std::vector<std::vector<hfs_ref_info>> lists;
            for (size_t i = at; i < end; i++) {
                bi.push_back(cand[i]->ino); bg.push_back(cand[i]->gen);
                std::vector<hfs_ref_info> l;
                try { l = range(cand[i]->ino, 0, cand[i]->n); } catch (const std::exception&) {}
                if (l.size() != cand[i]->n) {           // troncato, riscritto o cancellato dopo la scansione: resta fuori dal lotto
                    l.clear(); defer(*cand[i], "cambiato dopo la scansione: riprende alla prossima passata");
                }
                lists.push_back(std::move(l));
            }
            auto P = plan(lists, sum);
            run(bi, bg, P, nullptr, 0);
            std::set<uint32_t> touched; for (auto& op : P.ops) touched.insert(op.file);
            lists.clear();
            for (uint32_t f : touched) update(*cand[at + f]);
            if (sim_full()) break;
            // l'ultimo file del lotto apre il successivo: i file che condividono contenuto stanno vicini nell'ordine, e uno a cavallo del
            // confine non resta senza controparte (dopo il primo lotto le sequenze create lo fanno riconoscere comunque)
            at = (end - at >= 2 && end < cand.size()) ? end - 1 : end;
        }
        R.passes++;
        if (!pass_ops) break;
        if (o.log && o.apply) o.log("passata " + std::to_string(pass + 1) + ": " + std::to_string(pass_ops) + " operazioni");
    }
    return R;
}

// Quando rifare la passata. Una passata COMPLETA non si ripete finche' i file non cambiano. Una incompleta (risultato
// parziale, file rinviati, operazioni rifiutate, memoria insufficiente) si riprova con attesa crescente (1, 2, 4 ... 64
// periodi); si anticipa se la memoria disponibile cresce o se i file cambiano.
struct SeqSchedule {
    static constexpr uint64_t MAX_WAIT = 64;
    uint64_t done = 0, partial_sig = 0, partial_budget = 0, next = 0, wait = 0;
    std::string why;                                   // motivo dell'ultima passata incompleta

    bool due(uint64_t sig, uint64_t period, uint64_t budget) const {
        if (wait && sig == partial_sig)
            return period >= next || budget > partial_budget + std::max<uint64_t>(partial_budget / 4, 1u << 20);
        return sig != done;
    }
    void incomplete(uint64_t sig, uint64_t period, uint64_t budget, const std::string& reason) {
        wait = wait && sig == partial_sig ? std::min(wait * 2, MAX_WAIT) : 1;
        partial_sig = sig; partial_budget = budget; next = period + wait; why = reason; done = 0;
    }
    void finished(uint64_t sig, uint64_t period, uint64_t budget, const SeqRunResult& R) {
        if (R.partial) incomplete(sig, period, budget, "simulazione parziale: lo stato simulato supera il tetto");
        else if (R.deferred) incomplete(sig, period, budget, std::to_string(R.deferred) + " file rinviati");
        else if (R.failed_files) incomplete(sig, period, budget, std::to_string(R.failed_files) + " file con operazioni rifiutate");
        else { done = sig; wait = 0; why.clear(); }
    }
};

}  // namespace hfs

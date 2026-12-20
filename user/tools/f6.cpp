// hyperfs-f6: analizzatore offline per le prove B-E del documento di progetto (la prova A usa ext4/HyperFS fuori da qui).
// Legge una cartella, non la modifica, e stampa un rapporto JSON ripetibile con ricostruzione integrale dei file.
//   B  deduplicazione FastCDC + BLAKE3 + zstd per blocco
//   C  B con sottoalberi condivisi (Re-Pair sulle sequenze di riferimenti, profondita' limitata)
//   D  B con dizionari per gruppi "semplici" (tipo di contenuto)
//   E  D con i gruppi di Mt-KaHyPar (stesso numero di gruppi e stesso budget di dizionario)
#include <sys/resource.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <unordered_map>
#include <zdict.h>
#include <zstd.h>
#include "chunkstore.hpp"
#include "groups.hpp"

namespace fs = std::filesystem;
using namespace hfs;

// Ipotesi di costo dei metadati (dal documento: riferimenti da 16 byte, 64 byte per voce d'indice, 64 byte per nodo condiviso).
static constexpr double REF_BYTES = 16, ENTRY_BYTES = 64, NODE_BYTES = 64;
static constexpr size_t DICT_BYTES = 32 * 1024;
static constexpr double MIN_DICT_GAIN = 0.05;

struct Clock {
    std::chrono::steady_clock::time_point w0 = std::chrono::steady_clock::now();
    double c0 = cpu();
    static double cpu() { rusage u; getrusage(RUSAGE_SELF, &u); return u.ru_utime.tv_sec + u.ru_stime.tv_sec + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6; }
    double wall() const { return std::chrono::duration<double>(std::chrono::steady_clock::now() - w0).count(); }
    double cpus() const { return cpu() - c0; }
};
static double peak_rss_mb() { rusage u; getrusage(RUSAGE_SELF, &u); return u.ru_maxrss / 1024.0; }

struct File {
    std::string rel;
    std::vector<uint8_t> data;
    std::string cat;                       // tipo di contenuto (raggruppamento semplice)
    std::vector<Hash> chunks;
};

static std::string content_type(const std::vector<uint8_t>& d) {
    std::string h((const char*)d.data(), std::min<size_t>(d.size(), 4096));
    auto p = h.find("Content-Type:");
    if (p == std::string::npos) return "altro";
    auto e = h.find_first_of(";\n", p + 13);
    std::string t = h.substr(p + 13, e - p - 13);
    t.erase(0, t.find_first_not_of(' '));
    return t;
}

static size_t zlen(const uint8_t* p, size_t n, ZSTD_CDict* cd, ZSTD_CCtx* cx) {
    static thread_local std::vector<uint8_t> out;
    out.resize(ZSTD_compressBound(n));
    size_t r = cd ? ZSTD_compress_usingCDict(cx, out.data(), out.size(), p, n, cd) : ZSTD_compressCCtx(cx, out.data(), out.size(), p, n, 3);
    if (ZSTD_isError(r)) return n;
    return std::min(r, n);                  // dati grezzi quando la compressione non conviene
}

struct UChunk { size_t off, len, file; uint32_t id; size_t plain; };   // chunk univoco: dov'e' la prima occorrenza

// Costo dei payload con dizionari per gruppo. `grp` assegna un gruppo a ogni file; ogni chunk univoco prende il gruppo del file in cui
// compare per primo. Addestramento sui chunk la cui prima occorrenza e' in un file di posto pari, valutazione su quelli di posto dispari.
struct DictResult { double payload = 0, dicts = 0, eval_plain = 0, eval_dict = 0; int accepted = 0, groups = 0; };
static DictResult dict_cost(const std::vector<File>& files, const std::vector<UChunk>& uniq, const std::vector<int>& grp, int ngroups) {
    DictResult r;
    r.groups = ngroups;
    std::vector<std::vector<const UChunk*>> bg(ngroups);
    for (auto& u : uniq) bg[grp[u.file]].push_back(&u);
    ZSTD_CCtx* cx = ZSTD_createCCtx();
    for (int g = 0; g < ngroups; g++) {
        double plain_all = 0, plain_eval = 0, dict_eval = 0;
        std::vector<uint8_t> samples;
        std::vector<size_t> sizes;
        std::vector<const UChunk*> eval;
        for (auto* u : bg[g]) {
            plain_all += u->plain;
            if (u->file % 2 == 0) {
                if (samples.size() < (16u << 20) && u->plain < u->len) { // solo chunk che gia' si comprimono: i dati casuali non insegnano nulla
                    const uint8_t* p = files[u->file].data.data() + u->off;
                    samples.insert(samples.end(), p, p + u->len);
                    sizes.push_back(u->len);
                }
            } else eval.push_back(u);
        }
        double gain = 0;
        size_t dsz = 0;
        if (sizes.size() >= 16 && samples.size() >= 8192 && eval.size() >= 8) {
            std::vector<uint8_t> dict(DICT_BYTES);
            size_t n = ZDICT_trainFromBuffer(dict.data(), dict.size(), samples.data(), sizes.data(), (unsigned)sizes.size());
            if (!ZDICT_isError(n)) {
                dict.resize(n);
                ZSTD_CDict* cd = ZSTD_createCDict(dict.data(), dict.size(), 3);
                for (auto* u : eval) {
                    const uint8_t* p = files[u->file].data.data() + u->off;
                    plain_eval += u->plain;
                    dict_eval += zlen(p, u->len, cd, cx);
                }
                ZSTD_freeCDict(cd);
                gain = plain_eval ? 1.0 - dict_eval / plain_eval : 0;
                dsz = n;
                r.eval_plain += plain_eval;
                r.eval_dict += dict_eval;
            }
        }
        if (gain >= MIN_DICT_GAIN) { r.accepted++; r.payload += plain_all * (1.0 - gain); r.dicts += dsz; }
        else r.payload += plain_all;
    }
    ZSTD_freeCCtx(cx);
    return r;
}

// Re-Pair sulle sequenze di chunk: sostituisce la coppia piu' frequente con un nodo condiviso finche' il guadagno stimato e' positivo.
struct RePair { size_t nodes = 0, refs_before = 0, refs_after = 0, max_depth = 0; double avg_depth = 0; };
static RePair repair(std::vector<std::vector<uint32_t>> seq, uint32_t nsym, size_t max_depth_allowed) {
    RePair r;
    for (auto& s : seq) r.refs_before += s.size();
    std::vector<size_t> depth(nsym, 0);
    auto key = [](uint32_t a, uint32_t b) { return ((uint64_t)a << 32) | b; };
    for (;;) {
        std::unordered_map<uint64_t, uint32_t> cnt;
        for (auto& s : seq)
            for (size_t i = 0; i + 1 < s.size(); i++) {
                if (s[i] == s[i + 1] && i + 2 < s.size() && s[i + 1] == s[i + 2]) continue;   // evita conteggi di sovrapposizioni
                if (depth[s[i]] >= max_depth_allowed || depth[s[i + 1]] >= max_depth_allowed) continue;
                cnt[key(s[i], s[i + 1])]++;
            }
        uint64_t best = 0; uint32_t bc = 0;
        for (auto& [k, c] : cnt) if (c > bc || (c == bc && k < best)) { best = k; bc = c; }
        // guadagno = (n*k - n - k)*r - h con k = 2: ogni occorrenza risparmia 1 riferimento; il nodo costa 2 riferimenti piu' l'intestazione
        double gain = ((double)bc * 2 - bc - 2) * REF_BYTES - NODE_BYTES;
        if (bc < 2 || gain <= 0) break;
        uint32_t a = best >> 32, b = best & 0xffffffff, id = nsym++;
        depth.push_back(std::max(depth[a], depth[b]) + 1);
        r.nodes++;
        for (auto& s : seq) {
            std::vector<uint32_t> o;
            for (size_t i = 0; i < s.size(); i++) {
                if (i + 1 < s.size() && s[i] == a && s[i + 1] == b) { o.push_back(id); i++; }
                else o.push_back(s[i]);
            }
            s.swap(o);
        }
    }
    size_t tot = 0, dsum = 0;
    for (auto& s : seq) { r.refs_after += s.size(); for (uint32_t x : s) { r.max_depth = std::max(r.max_depth, depth[x]); dsum += depth[x]; tot++; } }
    r.refs_after += 2 * r.nodes;
    r.avg_depth = tot ? (double)dsum / tot : 0;
    return r;
}

int main(int argc, char** argv) try {
    if (argc < 2) { fprintf(stderr, "uso: hyperfs-f6 <cartella>\n"); return 2; }
    std::string dir = argv[1];
    std::vector<File> files;
    for (auto& e : fs::recursive_directory_iterator(dir))
        if (e.is_regular_file()) files.push_back({fs::relative(e.path(), dir).string(), {}, {}, {}});
    std::sort(files.begin(), files.end(), [](const File& a, const File& b) { return a.rel < b.rel; });     // ordine d'importazione
    uint64_t logical = 0;
    for (auto& f : files) { f.data = read_whole(dir + "/" + f.rel); f.cat = content_type(f.data); logical += f.data.size(); }
    printf("{\n \"cartella\": \"%s\", \"file\": %zu, \"byte_logici\": %llu,\n", dir.c_str(), files.size(), (unsigned long long)logical);

    // ---------------- B
    Clock cb;
    ChunkStore store;
    std::vector<Recipe> recipes;
    ArchiveStats st;
    std::map<std::string, ArchiveStats> bycat;
    for (auto& f : files) {
        recipes.push_back(store.add(f.data, st));
        ArchiveStats one;                                     // per il dettaglio: stessa dedup ma contabilita' per categoria
        (void)one;
    }
    // dettaglio per categoria: ricalcolo con un archivio a parte che vede i file nello stesso ordine
    {
        ChunkStore s2;
        for (auto& f : files) { ArchiveStats a; s2.add(f.data, a); auto& c = bycat[f.cat]; c.files++; c.logical += a.logical; c.stored += a.stored; c.chunks += a.chunks; c.new_chunks += a.new_chunks; c.dedup_saved += a.dedup_saved; }
    }
    double meta_b = (double)st.chunks * REF_BYTES + (double)st.new_chunks * ENTRY_BYTES;
    double b_payload = (double)st.stored;
    double b_total = b_payload + meta_b;
    printf(" \"B\": {\"payload\": %.0f, \"metadati\": %.0f, \"totale\": %.0f, \"rapporto\": %.4f, \"chunk\": %llu, \"nuovi\": %llu, \"duplicati\": %llu, \"grezzi\": %llu, \"dedup_byte\": %llu,\n",
           b_payload, meta_b, b_total, logical ? b_total / logical : 0, (unsigned long long)st.chunks, (unsigned long long)st.new_chunks,
           (unsigned long long)st.dup_chunks, (unsigned long long)st.raw_chunks, (unsigned long long)st.dedup_saved);
    printf("   \"cpu_s\": %.2f, \"durata_s\": %.2f, \"per_categoria\": {", cb.cpus(), cb.wall());
    bool first = true;
    for (auto& [c, a] : bycat) {
        printf("%s\"%s\": {\"file\": %llu, \"logico\": %llu, \"payload_nuovo\": %llu, \"dedup_byte\": %llu}", first ? "" : ", ", c.c_str(), (unsigned long long)a.files,
               (unsigned long long)a.logical, (unsigned long long)a.stored, (unsigned long long)a.dedup_saved);
        first = false;
    }
    printf("}},\n");

    // ricostruzione integrale (prova di correttezza di B)
    size_t bad = 0;
    for (size_t i = 0; i < files.size(); i++) {
        auto back = store.restore(recipes[i]);
        if (back != files[i].data || blake3(back) != blake3(read_whole(dir + "/" + files[i].rel))) bad++;
    }
    printf(" \"ricostruzione\": {\"file\": %zu, \"diversi\": %zu},\n", files.size(), bad);

    // chunk univoci con la prima occorrenza (per D/E) e sequenze di id (per C)
    std::unordered_map<Hash, uint32_t, HashKey> ids;
    std::vector<UChunk> uniq;
    std::vector<std::vector<uint32_t>> seqs(files.size());
    {
        ZSTD_CCtx* cx = ZSTD_createCCtx();
        for (size_t fi = 0; fi < files.size(); fi++) {
            auto& d = files[fi].data;
            for (auto c : cdc::split(d)) {
                Hash h = blake3(std::span<const uint8_t>(d).subspan(c.off, c.len));
                auto it = ids.find(h);
                if (it == ids.end()) {
                    uint32_t id = (uint32_t)ids.size();
                    ids.emplace(h, id);
                    uniq.push_back({c.off, c.len, fi, id, zlen(d.data() + c.off, c.len, nullptr, cx)});
                    seqs[fi].push_back(id);
                } else seqs[fi].push_back(it->second);
            }
        }
        ZSTD_freeCCtx(cx);
    }

    // ---------------- C
    Clock cc;
    RePair rp = repair(seqs, (uint32_t)uniq.size(), 4);
    double saved_refs = ((double)rp.refs_before - (double)rp.refs_after) * REF_BYTES;
    double c_net = saved_refs - (double)rp.nodes * NODE_BYTES;
    printf(" \"C\": {\"nodi\": %zu, \"riferimenti_prima\": %zu, \"riferimenti_dopo\": %zu, \"metadati_risparmiati\": %.0f, \"costo_nodi\": %.0f, \"netto\": %.0f, \"totale\": %.0f,\n"
           "   \"profondita_max\": %zu, \"profondita_media_per_riferimento\": %.3f, \"cpu_s\": %.2f, \"durata_s\": %.2f},\n",
           rp.nodes, rp.refs_before, rp.refs_after, saved_refs, (double)rp.nodes * NODE_BYTES, c_net, b_total - c_net, rp.max_depth, rp.avg_depth, cc.cpus(), cc.wall());

    // ---------------- D: gruppi semplici per tipo di contenuto
    Clock cd;
    std::map<std::string, int> catid;
    std::vector<int> simple(files.size());
    for (size_t i = 0; i < files.size(); i++) {
        std::string c = files[i].cat;
        if (!catid.count(c)) { int n = (int)catid.size(); catid[c] = n; }
        simple[i] = catid[c];
    }
    int K = std::max<int>(2, (int)catid.size());
    DictResult dsimple = dict_cost(files, uniq, simple, K);
    double d_total = dsimple.payload + dsimple.dicts + meta_b;
    printf(" \"D\": {\"gruppi\": %d, \"dizionari_accettati\": %d, \"payload\": %.0f, \"dizionari\": %.0f, \"metadati\": %.0f, \"totale\": %.0f, \"risparmio_su_B\": %.0f,\n"
           "   \"valutazione_senza\": %.0f, \"valutazione_con\": %.0f, \"cpu_s\": %.2f, \"durata_s\": %.2f},\n",
           K, dsimple.accepted, dsimple.payload, dsimple.dicts, meta_b, d_total, b_total - d_total, dsimple.eval_plain, dsimple.eval_dict, cd.cpus(), cd.wall());

    // ---------------- E: gruppi con Mt-KaHyPar (e col partizionatore interno), stesso K e stesso budget di dizionario
    Clock ce;
    std::vector<std::vector<uint64_t>> sk;
    for (auto& f : files) sk.push_back(sketch(f.data));
    Hypergraph hg = build_hypergraph(sk);
    double t_hg = ce.wall();
    const char* who = "";
    auto pm = partition(hg, K, 0.5, &who);
    double t_part = ce.wall() - t_hg;
    auto pb = partition_builtin(hg, K, 0.5);
    DictResult em = dict_cost(files, uniq, pm, K), eb = dict_cost(files, uniq, pb, K);
    double e_total = em.payload + em.dicts + meta_b, eb_total = eb.payload + eb.dicts + meta_b;
    printf(" \"E\": {\"partizionatore\": \"%s\", \"gruppi\": %d, \"iperarchi\": %zu, \"taglio_ipergrafo\": %llu, \"taglio_semplice\": %llu, \"taglio_interno\": %llu,\n"
           "   \"dizionari_accettati\": %d, \"payload\": %.0f, \"dizionari\": %.0f, \"totale\": %.0f, \"risparmio_su_D\": %.0f, \"risparmio_su_B\": %.0f,\n"
           "   \"interno_totale\": %.0f, \"valutazione_senza\": %.0f, \"valutazione_con\": %.0f, \"tempo_ipergrafo_s\": %.2f, \"tempo_partizione_s\": %.2f, \"cpu_s\": %.2f, \"durata_s\": %.2f},\n",
           who, K, hg.edges.size(), (unsigned long long)cut_cost(hg, pm, K), (unsigned long long)cut_cost(hg, simple, K), (unsigned long long)cut_cost(hg, pb, K),
           em.accepted, em.payload, em.dicts, e_total, d_total - e_total, b_total - e_total, eb_total, em.eval_plain, em.eval_dict, t_hg, t_part, ce.cpus(), ce.wall());
    printf(" \"E_con_C\": {\"totale\": %.0f},\n", e_total - c_net);

    // ---------------- D2/E2: stesso confronto con un raggruppamento semplice diverso (dominio del mittente) e K piu' alto
    {
        std::map<std::string, int> dom;
        std::vector<int> byd(files.size());
        for (size_t i = 0; i < files.size(); i++) {
            std::string h((const char*)files[i].data.data(), std::min<size_t>(files[i].data.size(), 4096)), d = "?";
            auto p = h.find("Return-Path: <");
            if (p != std::string::npos) { auto at = h.find('@', p), e = h.find('>', p); if (at != std::string::npos && e != std::string::npos && at < e) d = h.substr(at + 1, e - at - 1); }
            if (!dom.count(d)) { int n = (int)dom.size(); dom[d] = n; }
            byd[i] = dom[d];
        }
        int K2 = std::max<int>(2, (int)dom.size());
        DictResult d2 = dict_cost(files, uniq, byd, K2);
        const char* who2 = "";
        auto p2 = partition(hg, K2, 0.5, &who2);
        DictResult e2 = dict_cost(files, uniq, p2, K2);
        double d2t = d2.payload + d2.dicts + meta_b, e2t = e2.payload + e2.dicts + meta_b;
        printf(" \"D2_E2\": {\"gruppi\": %d, \"partizionatore\": \"%s\", \"semplice_totale\": %.0f, \"semplice_dizionari\": %d, \"ipergrafo_totale\": %.0f, \"ipergrafo_dizionari\": %d,\n"
               "   \"risparmio_ipergrafo_su_semplice\": %.0f, \"taglio_semplice\": %llu, \"taglio_ipergrafo\": %llu},\n",
               K2, who2, d2t, d2.accepted, e2t, e2.accepted, d2t - e2t, (unsigned long long)cut_cost(hg, byd, K2), (unsigned long long)cut_cost(hg, p2, K2));
    }
    printf(" \"ram_max_mb\": %.0f\n}\n", peak_rss_mb());
    return bad ? 1 : 0;
} catch (const std::exception& e) {
    fprintf(stderr, "hyperfs-f6: %s\n", e.what());
    return 1;
}

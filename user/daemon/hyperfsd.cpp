// hyperfsd - orchestratore di HyperFS (F5). Ogni funzione ha il suo flag; il valore predefinito e' la SIMULAZIONE:
// riporta le decisioni senza applicarle. Con "apply": launch = ridisposizione dei blocchi di un file; archive/restore =
// foglia PACKED (chunk compressi e deduplicati); in entrambi i casi il kernel verifica byte per byte ogni modifica.
#include <unistd.h>
#include <cmath>
#include <csignal>
#include <cstdarg>
#include <chrono>
#include <sys/stat.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>
#include "chunkstore.hpp"
#include "groups.hpp"
#include "compactor.hpp"
#include "relayout.hpp"
#include "seqdedup.hpp"
#include "launch.hpp"
#include "policy.hpp"
#include "throttle.hpp"
#include "dicttrain.hpp"
#include "cluster.hpp"
#include "registry.hpp"
#include "packer.hpp"
#include "mp3groups.hpp"
#include "resources.hpp"
#include "membudget.hpp"
#include "filetable.hpp"

namespace fs = std::filesystem;
using namespace hfs;

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int) { g_stop = 1; }

enum class Mode { Off, Sim, Apply };
static Mode parse_mode(const std::string& s) {
    if (s == "off") return Mode::Off;
    if (s == "sim") return Mode::Sim;
    if (s == "apply") return Mode::Apply;
    throw std::runtime_error("modalita' sconosciuta: " + s + " (off|sim|apply)");
}

struct Config {
    std::string mnt;
    Mode archive = Mode::Sim, restore = Mode::Sim, groups = Mode::Sim, launch = Mode::Sim, compact = Mode::Sim, relayout = Mode::Off;
    Mode dedup = Mode::Sim;                   // dedup dei contenuti incomprimibili (chunk RAW, senza compressione)
    double dedup_min_share = 25.0;            // percentuale minima di byte gia' presenti (o in altri candidati) perche' convenga
    uint64_t dedup_min_bytes = 16384;         // file piu' piccoli non si considerano
    bool scrub = false;                       // verifica periodica dell'integrita' (sola lettura)
    double scrub_hours = 168.0;               // intervallo fra due passate complete
    double scrub_mbps = 20.0;                 // tetto di lettura
    Mode treelayout = Mode::Sim;              // disposizione fisica delle foglie del B-tree (riordino in ordine di chiave)
    double tree_frag = 30.0;                  // % di foglie che spezzano una sequenza contigua oltre la quale si riordina
    unsigned tree_batch = 5000;               // foglie per passo
    Mode seqdedup = Mode::Sim;                // dedup gerarchica: sequenze condivise di riferimenti (metadati)
    uint64_t seq_batch_refs = 0;              // solo per le prove: riferimenti per lotto (0 = dal tetto di memoria)
    uint64_t seq_mem_mb = 256;                // tetto di memoria del planner della dedup gerarchica (a lotti)
    uint64_t seq_min_gain = 256;              // byte netti minimi perche' un nodo si crei
    double relayout_min_jump = 10.0;          // percentuale di salti fisici oltre la quale un gruppo si riordina
    double compact_min_dead = 25.0; unsigned compact_max_seg = 64;   // soglia di spazio morto per segmento, segmenti per periodo
    double period_s = 3600;
    double run_for_s = 0;           // 0 = fino al segnale
    std::string state;
    unsigned min_launches = 3;
    PolicyCfg pol;
    bool verbose = false;
    bool throttle = true;
    double idle_hours = 0;          // > 0: ricava idle_periods dalla durata del periodo
    unsigned max_mem_mb = 512;      // tetto OPERATIVO (non rigido) alla memoria residente del demone (0 = nessuno)
    std::string state_dir;          // dove mettere le fette dello stato quando non sta nel tetto (predefinito /var/tmp)
    std::string max_mem_file;       // se indicato: il tetto in MiB si rilegge da qui a ogni periodo, senza riavviare
    std::string numa = "off";       // off | auto | <nodo>
    bool numa_dicts = false;        // dizionari partizionati per nodo NUMA (con numa_replicas del modulo > 0)
    Mode dict_train = Mode::Sim;    // addestramento automatico dei dizionari (apply: li crea nel volume)
    bool base64 = false;            // archiviazione: i tratti base64 si memorizzano decodificati
    bool hex = false;               // come sopra per i tratti esadecimali (richiede il modulo hyperfs-codec-2)
    Mode mp3 = Mode::Off;          // ricompressione degli MP3 per gruppi di somiglianza (modulo hyperfs-codec-3)
    uint64_t mp3_group_bytes = 2048ull << 20;
    std::string identify;           // cartella dei plugin di formato: con un valore si classifica il contenuto dei file inattivi
    Mode dict_cluster = Mode::Off;  // dizionari da k-means + zstd iterativo (sim: solo confronto nel log; apply: li crea se conviene)
    unsigned dict_partitions = 4, dict_max = 16;
    uint64_t dict_min_bytes = 1 << 20;        // candidati minimi per addestrare
    uint64_t dict_retrain_bytes = 256ull << 20;  // dati archiviati dall'ultimo addestramento prima di ripeterlo
    double dict_min_gain = 3.0;
    uint64_t pack_span = 16u << 20;           // byte per campata di archiviazione (i file piu' grandi si archiviano a pezzi)
};

static std::vector<uint8_t> head_of(const std::string& p) {
    std::vector<uint8_t> h(64);
    std::ifstream f(p, std::ios::binary);
    f.read((char*)h.data(), h.size());
    h.resize((size_t)f.gcount());
    return h;
}

// ------------------------------------------------------------------ analisi di una cartella (simulazione offline)
static int cmd_analyze(const std::string& dir, unsigned ngroups, Throttle* th = nullptr, bool loop = false) {
  do {
    ChunkStore store;
    ArchiveStats st;
    std::map<Kind, std::pair<uint64_t, uint64_t>> by_kind;   // file, byte
    std::vector<std::pair<std::string, Recipe>> recipes;
    std::vector<std::vector<uint8_t>> mails;
    std::vector<std::string> mail_names;
    uint64_t nfiles = 0, nbytes = 0;
    for (auto& e : fs::recursive_directory_iterator(dir)) {
        if (!e.is_regular_file()) continue;
        std::string p = e.path().string();
        if (th) th->checkpoint();
        auto data = read_whole(p);
        Kind k = classify(p, std::span<const uint8_t>(data).first(std::min<size_t>(64, data.size())));
        if (th && (++nfiles % 100) == 0) { printf("PROGRESS files=%llu bytes=%llu t=%llu\n", (unsigned long long)nfiles, (unsigned long long)nbytes, (unsigned long long)Throttle::mono_ns()); fflush(stdout); }
        nbytes += data.size();
        by_kind[k].first++;
        by_kind[k].second += data.size();
        if (k == Kind::Sqlite || k == Kind::Compressed || k == Kind::Hot) continue;      // non si archiviano: database e contenuti incomprimibili
        recipes.push_back({p, store.add(data, st)});
        if (k == Kind::Mail) { mails.push_back(std::move(data)); mail_names.push_back(p); }
    }
    for (auto& [k, v] : by_kind) printf("classe %-7s %6llu file %12llu byte\n", kind_name(k), (unsigned long long)v.first, (unsigned long long)v.second);
    printf("archiviazione (simulata): %llu file, logico %llu, memorizzato %llu (%.1f%%), chunk %llu (nuovi %llu, duplicati %llu, grezzi %llu), dedup %llu byte\n",
           (unsigned long long)st.files, (unsigned long long)st.logical, (unsigned long long)st.stored,
           st.logical ? 100.0 * st.stored / st.logical : 0.0, (unsigned long long)st.chunks, (unsigned long long)st.new_chunks,
           (unsigned long long)st.dup_chunks, (unsigned long long)st.raw_chunks, (unsigned long long)st.dedup_saved);
    // prova di ripristino: ogni file deve tornare identico all'originale
    size_t bad = 0;
    for (auto& [p, r] : recipes) {
        if (th) th->checkpoint();
        try { if (store.restore(r) != read_whole(p)) bad++; } catch (const std::exception& e) { fprintf(stderr, "ripristino di %s: %s\n", p.c_str(), e.what()); bad++; }
    }
    printf("ripristino: %zu file verificati, %zu diversi\n", recipes.size(), bad);
    if (bad) return 1;
    if (mails.size() >= 16 && ngroups >= 1) {
        std::vector<std::vector<uint64_t>> sk;
        for (auto& m : mails) { if (th) th->checkpoint(); sk.push_back(sketch(m)); }
        Hypergraph g = build_hypergraph(sk);
        if (th && th->enabled()) set_partition_threads(1);       // un solo thread, a priorita' minima
        if (th) th->checkpoint();
        const char* who = "";
        auto part = partition(g, (int)ngroups, 0.25, &who);
        auto own = partition_builtin(g, (int)ngroups);
        std::vector<int> rr(mails.size());
        for (size_t i = 0; i < rr.size(); i++) rr[i] = (int)(i % ngroups);        // riferimento: ripartizione a caso
        printf("ipergrafo: %d file, %zu iperarchi; costo di taglio %llu con %s (partizionatore interno: %llu, rotazione: %llu)\n", g.n, g.edges.size(),
               (unsigned long long)cut_cost(g, part, (int)ngroups), who, (unsigned long long)cut_cost(g, own, (int)ngroups), (unsigned long long)cut_cost(g, rr, (int)ngroups));
        for (unsigned gi = 0; gi < ngroups; gi++) {
            std::vector<std::vector<uint8_t>> files;
            for (size_t i = 0; i < mails.size(); i++) if (part[i] == (int)gi) files.push_back(mails[i]);
            auto r = train_and_eval((int)gi, files);
            printf("gruppo %u: %zu file, addestramento %zu / valutazione %zu, dizionario %zu byte: valutazione %llu -> %llu byte (%.1f%%) %s\n",
                   gi, r.files, r.train, r.eval, r.dict_size, (unsigned long long)r.eval_plain, (unsigned long long)r.eval_dict,
                   100.0 * r.gain(), r.accepted ? "ACCETTATO" : "scartato");
            if (th) th->checkpoint();
        }
    }
    printf("PASSATA_FINITA t=%llu\n", (unsigned long long)Throttle::mono_ns()); fflush(stdout);
  } while (loop);
  return 0;
}

// ------------------------------------------------------------------ demone
class Daemon {
public:
    explicit Daemon(Config c) : cfg_(std::move(c)), ctl_(cfg_.mnt), th_(cfg_.mnt, cfg_.throttle) {}

    int run() {
        cfg_.pol.dedup_compressed = cfg_.dedup != Mode::Off;
        if (cfg_.idle_hours > 0)
            cfg_.pol.idle_periods = std::max(1u, (unsigned)std::ceil(cfg_.idle_hours * 3600.0 / std::max(cfg_.period_s, 1e-3)));
        if (cfg_.numa != "off") {
            int node = cfg_.numa == "auto" ? res::numa_node_of(cfg_.mnt) : atoi(cfg_.numa.c_str());
            if (node < 0 && res::numa_node_count() == 1) node = 0;
            std::string d = node >= 0 ? res::numa_bind(node) : "";
            log(d.empty() ? "affinita' NUMA richiesta ma non applicata (nodo sconosciuto)" : "affinita' NUMA: %s", d.c_str());
        }
        log("parametri: inattivita'=%u periodi da %.0f s, memoria demone max=%s, dizionario max=%zu byte, cache kernel=%ld KiB, repliche NUMA=%ld",
            cfg_.pol.idle_periods, cfg_.period_s, cfg_.max_mem_mb ? (std::to_string(cfg_.max_mem_mb) + " MiB").c_str() : "illimitata",
            res::max_dict_bytes(), res::module_param("cache_kb").value_or(-1), res::module_param("numa_replicas").value_or(-1));
        mem_.limit = (uint64_t)cfg_.max_mem_mb << 20;
        th_.on_tick = [this] { tick(); };
        files_.init = [this](uint64_t, Tracked& t) {
            tick();
            struct stat sb;
            if (::lstat(t.path.c_str(), &sb) == 0) { t.st.size = sb.st_size; classify_file(t, sb); }
        };
        files_.drop = [this](Tracked& t) { if (t.has_recipe) { store_.release(t.recipe); t.has_recipe = false; } };
        {
            struct stat a{}, b{};
            std::string base = !cfg_.state_dir.empty() ? cfg_.state_dir : ::stat("/var/tmp", &a) == 0 ? "/var/tmp" : "/tmp";
            // le fette non possono stare sul volume seguito: sarebbero file da seguire
            if (::stat(base.c_str(), &a) || ::stat(cfg_.mnt.c_str(), &b) || a.st_dev == b.st_dev) {
                log("attenzione: %s non utilizzabile per lo stato a fette (assente o sul volume seguito): resta tutto in memoria", base.c_str());
                state_base_.clear();
            } else state_base_ = base;
        }
        files_.configure(table_quota(), state_base_);
        reload_budget();
        load_state();
        scan();
        if (mem_.limit && !mem_.avail()) log("attenzione: il solo stato dei file supera il tetto di %u MiB: le attivita' saranno rinviate", cfg_.max_mem_mb);
        if (cfg_.archive == Mode::Apply || cfg_.restore == Mode::Apply)
            files_.for_each([&](uint64_t ino, Tracked& t) { sync_archived(ino, t); });
        ctl_.telemetry(true);
        since_ = ctl_.info().ev_next;
        following_ = true;
        auto t0 = std::chrono::steady_clock::now(), period_start = t0;
        log("avviato: %llu file noti, archivio=%s ripristino=%s gruppi=%s lancio=%s", (unsigned long long)files_.size(), mname(cfg_.archive), mname(cfg_.restore),
            mname(cfg_.groups), mname(cfg_.launch));
        while (!g_stop) {
            drain();
            apply_uses();
            if (lost_ != dropped_) { log("attenzione: %llu eventi persi", (unsigned long long)(lost_ - dropped_)); dropped_ = lost_; }
            tracer_.expire(last_ns_);
            auto now = std::chrono::steady_clock::now();
            if (cfg_.launch != Mode::Off) maybe_launch(last_ns_);
            if (std::chrono::duration<double>(now - period_start).count() >= cfg_.period_s) { reload_budget(); end_of_period(); period_start = now; }
            if (cfg_.run_for_s > 0 && std::chrono::duration<double>(now - t0).count() >= cfg_.run_for_s) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        tracer_.expire(~0ULL >> 1);
        if (cfg_.launch != Mode::Off) maybe_launch(~0ULL >> 1);
        drain();
        apply_uses();
        following_ = false;
        ctl_.telemetry(false);
        save_state();
        std::string per_phase;
        uint64_t peak = res::peak_rss_bytes();
        for (auto& [n, p] : phase_peak_) { per_phase += " " + n + " " + std::to_string(p >> 20); peak = std::max(peak, p); }
        if (!per_phase.empty()) log("memoria per fase (MiB):%s", per_phase.c_str());
        log("memoria: picco RSS %llu MiB (tetto operativo %s), %llu file noti", (unsigned long long)(peak >> 20),
            cfg_.max_mem_mb ? (std::to_string(cfg_.max_mem_mb) + " MiB").c_str() : "nessuno", (unsigned long long)files_.size());
        if (files_.sharded()) log("stato dei file: %u fette su disco, al massimo %llu voci in memoria", files_.shards(), (unsigned long long)files_.peak_loaded());
        log("terminato");
        return 0;
    }

private:
    Config cfg_;
    Control ctl_;
    std::unique_ptr<DictSet> dicts_;
    std::unique_ptr<fmt::Registry> formats_;
    std::set<uint64_t> identified_;
    fmt::Totals fmt_files_, fmt_parts_;
    uint64_t since_train_ = UINT64_MAX;     // byte archiviati dall'ultimo addestramento (MAX = mai addestrato)
    size_t dicts_sig_ = 0;
    Throttle th_;
    FileTable files_;
    std::string state_base_;
    MemBudget mem_;
    std::set<std::pair<std::string, uint64_t>> deferred_;     // rinvii gia' registrati (attivita', inode)

    // Un rinvio si registra una volta sola, con il motivo e quando si riprende.
    void defer(const char* what, uint64_t ino, const std::string& why, const std::string& path = {}) {
        if (deferred_.size() >= 1000) return;       // anche l'elenco dei rinvii ha un limite
        if (deferred_.emplace(what, ino).second) log("RINVIATO %s%s%s: %s", what, path.empty() ? "" : " di ", path.c_str(), why.c_str());
    }
    std::map<std::string, uint64_t> phase_peak_;     // picco di RSS per attivita'

    // Quota della tabella dei file: un quarto del tetto, ma non cosi' poco da spezzarla in centinaia di fette.
    uint64_t table_quota() const { return state_base_.empty() || !mem_.limit ? 0 : std::max<uint64_t>(mem_.limit / 4, 4u << 20); }

    void reload_budget() {
        if (cfg_.max_mem_file.empty()) return;
        std::ifstream f(cfg_.max_mem_file);
        unsigned v;
        if (f >> v && v != cfg_.max_mem_mb) {
            cfg_.max_mem_mb = v; mem_.limit = (uint64_t)v << 20; log("tetto di memoria ora %u MiB", v);
            files_.configure(table_quota(), state_base_);
        }
    }
    // Esegue un'attivita' misurandone il picco (il contatore VmHWM del kernel si azzera prima, se consentito).
    template <class F> void phase(const char* name, F&& fn) {
        { std::ofstream c("/proc/self/clear_refs"); c << "5"; }
        fn();
        uint64_t& p = phase_peak_[name];
        p = std::max(p, res::peak_rss_bytes());
    }
    ChunkStore store_;
    LaunchTracer tracer_;
    uint64_t dropped_ = 0;
    struct Use { uint32_t hits = 0; bool wrote = false; uint64_t end = 0; };
    std::unordered_map<uint64_t, Use> used_;                 // usi visti e non ancora riportati nella tabella
    uint64_t since_ = 0, lost_ = 0, last_ns_ = 0;
    unsigned ticks_ = 0;
    std::chrono::steady_clock::time_point last_drain_{};
    bool following_ = false;                                 // telemetria attiva
    // dedup degli incomprimibili: impronte dei candidati e chunk gia' nel volume
    struct DD { ChunkDigest d; uint64_t size = 0; int64_t mtime = 0; };
    std::map<uint64_t, DD> dd_;
    std::unordered_set<uint64_t> known_ids_;
    uint64_t known_period_ = ~0ull, period_no_ = 0;
    std::unordered_map<uint64_t, uint32_t> dd_cnt_;   // in quanti candidati compare ogni chunk (ricalcolato quando cambia dd_)
    uint64_t dd_ver_ = 1, dd_cnt_ver_ = 0;
    size_t last_groups_ = 0;
    bool scrubbing_ = false; time_t scrub_last_ = 0; hfs_ioc_scrub scrub_io_{}; uint64_t scrub_errors_ = 0, scrub_blocks_ = 0;
    uint64_t relayout_sig_ = 0, tree_logged_ = 0;
    SeqSchedule seq_sched_;
    std::chrono::steady_clock::time_point last_scan_{};
    std::set<uint64_t> launch_done_;     // programmi gia' trattati con la stessa firma
    std::map<uint64_t, uint64_t> launch_sig_;
    std::map<uint64_t, size_t> launch_applied_at_;   // numero di lanci osservati all'ultima ridisposizione

    static const char* mname(Mode m) { return m == Mode::Off ? "off" : m == Mode::Sim ? "sim" : "apply"; }
    void log(const char* fmt, ...) const __attribute__((format(printf, 2, 3))) {
        va_list a; va_start(a, fmt);
        fputs("hyperfsd: ", stdout); vprintf(fmt, a); fputc('\n', stdout); fflush(stdout);
        va_end(a);
    }

    // Classifica il file dall'intestazione, ma solo se e' cambiato dall'ultima lettura: rileggerli tutti a ogni periodo costa
    // tempo, accessi al disco ed eventi nell'anello. La firma usa la ctime (cambia a ogni scrittura o rinomina e non si puo'
    // riportare indietro) e il percorso (la classe dipende anche dal nome).
    void classify_file(Tracked& t, const struct stat& sb) {
        uint64_t sig = 1469598103934665603ULL;
        for (uint64_t v : {(uint64_t)sb.st_size, (uint64_t)sb.st_mtim.tv_sec, (uint64_t)sb.st_mtim.tv_nsec, (uint64_t)sb.st_ctim.tv_sec,
                           (uint64_t)sb.st_ctim.tv_nsec, (uint64_t)std::hash<std::string>{}(t.path)})
            sig = (sig ^ v) * 1099511628211ULL;
        if (!sig) sig = 1;
        if (sig == t.class_sig) return;
        const auto head = head_of(t.path);
        const Kind nk = classify(t.path, head);
        // un contenuto risultato incomprimibile al campionamento resta tale finche' il file non cambia dimensione
        if (!(t.st.kind == Kind::Compressed && nk == Kind::Other && t.incompressible_size == (uint64_t)sb.st_size)) t.st.kind = nk;
        t.class_sig = head.empty() && sb.st_size ? 0 : sig;       // intestazione non letta: si riprova
    }

    // Scoperta dei file. prune: toglie le voci dei file che non ci sono piu'.
    void scan(bool prune = false) {
        last_scan_ = std::chrono::steady_clock::now();
        std::error_code ec;
        files_.begin_scan();
        for (auto it = fs::recursive_directory_iterator(cfg_.mnt, fs::directory_options::skip_permission_denied, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (ec) { ec.clear(); continue; }
            std::string p = it->path().string();
            if (p.find("/.hyperfs-staging") != std::string::npos) continue;
            struct stat sb;
            if (::lstat(p.c_str(), &sb) || !S_ISREG(sb.st_mode)) continue;
            files_.seen(sb.st_ino, p);
        }
        files_.end_scan(prune);
    }

    // L'anello del kernel ha solo HFS_RING_ENTRIES voci e ci finiscono anche le letture del demone: va svuotato pure durante
    // il lavoro di fine periodo, altrimenti gli eventi delle applicazioni si perdono. drain() non tocca la tabella dei file
    // (si puo' chiamare mentre la si percorre): accumula gli usi, al piu' una voce per file, che apply_uses() applica dopo.
    void drain() {
        uint64_t dropped = lost_;
        for (;;) {
            auto v = ctl_.events(since_, 1024, &dropped);
            for (auto& e : v) {
                last_ns_ = e.ns;
                if (e.pid == (uint32_t)getpid()) continue;      // le letture del demone stesso non sono uso del file
                tracer_.feed(e);
                if (e.type != HFS_EV_OPEN && e.type != HFS_EV_OPEN_EXEC && e.type != HFS_EV_MMAP_EXEC && e.type != HFS_EV_READ && e.type != HFS_EV_WRITE) continue;
                Use& u = used_[e.ino];                          // aprire, leggere, scrivere, eseguire o mappare: tutto e' uso
                u.hits++; u.wrote |= e.type == HFS_EV_WRITE; u.end = std::max<uint64_t>(u.end, e.off + e.len);
            }
            if (v.size() < 1024) break;
        }
        lost_ = dropped;
        ticks_ = 0; last_drain_ = std::chrono::steady_clock::now();
    }

    // Da chiamare fra un file (o un lotto) e il successivo: svuota l'anello ogni 32 chiamate o ogni 10 ms.
    void tick() {
        if (!following_) return;
        if (++ticks_ >= 32 || std::chrono::steady_clock::now() - last_drain_ >= std::chrono::milliseconds(10)) drain();
    }

    void apply_uses() {
        if (used_.empty()) return;
        std::unordered_map<uint64_t, Use> now_used;
        now_used.swap(used_);                                   // scan() qui sotto puo' richiamare drain()
        std::vector<std::pair<uint64_t, Use>> unknown;
        for (auto& [ino, u] : now_used)
            if (!files_.touch(ino, u.wrote, u.end, u.hits)) unknown.emplace_back(ino, u);
        if (unknown.empty() || std::chrono::duration<double>(std::chrono::steady_clock::now() - last_scan_).count() < 1.0) return;     // al piu' una scansione al secondo
        scan();
        for (auto& [ino, u] : unknown) files_.touch(ino, u.wrote, u.end, u.hits);
    }

    // Con archivio reale lo stato vero e' nel kernel: la foglia PACKED. Un'applicazione che scrive un file archiviato lo
    // fa tornare PLAIN da solo (ripristino implicito).
    void sync_archived(uint64_t ino, Tracked& t) {
        try {
            bool packed = ctl_.stats(ino).leaf_type == HFS_LEAF_PACKED;
            if (packed != t.st.archived) {
                if (t.st.archived) log("%s non e' piu' archiviato (ripristinato dal kernel per una scrittura)", t.path.c_str());
                t.st.archived = packed;
                if (!packed) t.st.idle = 0;
            }
        } catch (const std::exception&) {}
    }

    std::unique_ptr<mp3::Groups> mp3_;
    std::vector<std::string> mp3_pending_;
    // Dizionari persistiti nel volume (immutabili): si ricaricano se ne compare uno nuovo o ne sparisce uno.
    const DictSet* dicts() {
        try {
            auto info = ctl_.dict_list();
            std::erase_if(info, [](const hfs_dict_info& d) { return d.zdict_id == HFS_MODEL_MAGIC; });
            size_t sig = info.size();
            for (auto& d : info) sig = sig * 1000003u + d.id * 31u + d.crc;
            if (!dicts_ || sig != dicts_sig_) {
                dicts_ = DictSet::load(ctl_);
                dicts_sig_ = sig;
                log("dizionari del volume: %zu", dicts_->v.size());
            }
        } catch (const std::exception&) { return nullptr; }   // senza CAP_SYS_ADMIN o modulo senza dizionari: si archivia senza
        return dicts_.get();
    }

    // Chunk gia' memorizzati nel volume (si rileggono al massimo una volta per periodo).
    void refresh_known() {
        if (known_period_ == period_no_) return;
        known_ids_.clear();
        uint64_t since = 0;
        do { for (auto& ch : ctl_.chunk_list(since)) known_ids_.insert(ch.id); } while (since);
        known_period_ = period_no_;
    }

    // Dedup di un file incomprimibile: si archivia (chunk RAW) solo se abbastanza dei suoi chunk esistono gia' nel volume
    // o in altri file candidati; altrimenti non c'e' niente da guadagnare e resta com'e'. true = archiviato.
    bool dedup_incompressible(uint64_t ino, Tracked& t, uint64_t span, bool apply) {
        struct stat sb;
        if (::stat(t.path.c_str(), &sb) != 0) return false;
        int64_t mt = (int64_t)sb.st_mtim.tv_sec * 1000000000ll + sb.st_mtim.tv_nsec;
        auto it = dd_.find(ino);
        if (it == dd_.end() || it->second.size != (uint64_t)sb.st_size || it->second.mtime != mt) {
            DD x; x.d = chunk_digest(t.path, span, [&] { th_.checkpoint(); }); x.size = sb.st_size; x.mtime = mt;
            it = dd_.insert_or_assign(ino, std::move(x)).first;
            dd_ver_++;
            // le impronte dei candidati (~64 byte a chunk con i conteggi) stanno entro un ottavo del tetto: oltre si buttano le altre
            if (mem_.limit) {
                uint64_t n = 0; for (auto& [i, y] : dd_) n += y.d.ids.size() + 3;
                for (auto v = dd_.begin(); v != dd_.end() && n * 64 > mem_.limit / 8;)
                    if (v->first == ino) ++v; else { n -= v->second.d.ids.size() + 3; v = dd_.erase(v); defer("confronto fra incomprimibili", 0, "troppe impronte per il tetto: alcune si ricalcolano quando servono"); }
                it = dd_.find(ino);
            }
        }
        refresh_known();
        if (dd_cnt_ver_ != dd_ver_) {
            dd_cnt_.clear();
            for (auto& [i, x] : dd_) {
                std::unordered_set<uint64_t> own;
                for (uint64_t id : x.d.ids) if (own.insert(id).second) dd_cnt_[id]++;
            }
            dd_cnt_ver_ = dd_ver_;
        }
        auto& cnt = dd_cnt_;
        auto& d = it->second.d;
        uint64_t shared = 0, total = 0;
        for (size_t k = 0; k < d.ids.size(); k++) {
            total += d.lens[k];
            if (known_ids_.count(d.ids[k]) || cnt.at(d.ids[k]) >= 2) shared += d.lens[k];
        }
        double pct = total ? 100.0 * shared / total : 0.0;
        if (pct < cfg_.dedup_min_share) {
            if (t.dd_verdict != 1) { t.dd_verdict = 1; log("%s resta com'e': incomprimibile e solo %.0f%% dei chunk esiste altrove (soglia %.0f%%)", t.path.c_str(), pct, cfg_.dedup_min_share); }
            return false;
        }
        if (!apply) {
            if (t.dd_verdict == 2) return false;
            t.dd_verdict = 2;
            log("SIMULA dedup di %s: incomprimibile, %.0f%% dei %llu byte esiste gia' o in altri file: si archivierebbe a chunk RAW", t.path.c_str(), pct, (unsigned long long)total);
            return false;
        }
        auto r = pack_file(ctl_, t.path, ino, nullptr, span, 3, 0.05, [&] { th_.checkpoint(); }, true, cfg_.base64, cfg_.hex);
        for (uint64_t id : d.ids) known_ids_.insert(id);
        dd_.erase(ino); dd_ver_++;
        log("DEDUP %s [incomprimibile]: logico %llu byte, %zu chunk (%u nuovi, %u gia' presenti), %llu byte nuovi memorizzati (chunk RAW)", t.path.c_str(),
            (unsigned long long)r.file_bytes, r.chunks, r.new_chunks, r.dedup_chunks, (unsigned long long)r.stored_bytes);
        return true;
    }

    bool apply_archive(uint64_t ino, Tracked& t) {
        try {
            auto st = ctl_.stats(ino);
            if (st.leaf_type == HFS_LEAF_PACKED) return true;
            if (st.open_count) { log("archiviazione di %s rimandata: aperto", t.path.c_str()); return false; }
            // nessun limite alla dimensione del file: si legge e si archivia una campata alla volta; in memoria c'e' solo quella
            uint64_t fsize = file_size(t.path), span = cfg_.pack_span;
            if (cfg_.max_mem_mb) {                       // tetto di memoria: una campata e il suo piano pesano circa 3 volte la sua dimensione
                uint64_t lim = (uint64_t)cfg_.max_mem_mb << 20, need = 3 * std::min<uint64_t>(std::max<uint64_t>(fsize, 1), span);
                if (res::rss_bytes() + need > lim) {
                    if (3 * (1ull << 20) + res::rss_bytes() > lim) { log("archiviazione di %s rimandata: tetto di memoria (%u MiB)", t.path.c_str(), cfg_.max_mem_mb); return false; }
                    span = std::max<uint64_t>(1u << 20, (lim - res::rss_bytes()) / 3);       // campate piu' piccole pur di restare nel tetto
                }
            }
            if (!fsize) { t.no_pack = true; return false; }
            bool incomp = t.st.kind == Kind::Compressed;
            if (!incomp) {
                auto sample = sample_content(t.path, fsize);
                incomp = !sample.empty() && looks_incompressible(sample);
                if (incomp) { t.st.kind = Kind::Compressed; t.incompressible_size = fsize; }
            }
            if (incomp) {
                if (cfg_.dedup == Mode::Off || fsize < cfg_.dedup_min_bytes) {
                    if (t.dd_verdict != 3) { t.dd_verdict = 3; log("%s resta com'e': contenuto incomprimibile", t.path.c_str()); }
                    return false;
                }
                return dedup_incompressible(ino, t, span, cfg_.dedup == Mode::Apply);
            }
            st = ctl_.stats(ino);
            if (st.open_count) { log("archiviazione di %s rimandata: aperto", t.path.c_str()); return false; }
            // la generazione dell'inode cambia anche per un aggiornamento di atime causato dalla nostra stessa lettura:
            // pack_file la rilegge dopo la prima campata. Se un'applicazione scrive nel frattempo il kernel lo vede (EILSEQ/ESTALE).
            auto r = pack_file(ctl_, t.path, ino, dicts(), span, 3, 0.05, [&] { th_.checkpoint(); }, false, cfg_.base64, cfg_.hex);
            if (since_train_ != UINT64_MAX) since_train_ += r.file_bytes;
            log("ARCHIVIATO %s [%s]: logico %llu byte, %zu chunk (%u nuovi, %u gia' presenti), %llu byte nuovi memorizzati%s", t.path.c_str(),
                kind_name(t.st.kind), (unsigned long long)r.file_bytes, r.chunks, r.new_chunks, r.dedup_chunks,
                (unsigned long long)r.stored_bytes, r.spans > 1 ? (" in " + std::to_string(r.spans) + " campate").c_str() : "");
            return true;
        } catch (const CtlError& e) {
            int c = e.code().value();
            if (c == EINVAL || c == EFBIG) t.no_pack = true;          // inline, vuoto o troppo grande: inutile ritentare
            log("archiviazione di %s non riuscita: %s%s", t.path.c_str(), e.what(), t.no_pack ? " (non si ritenta)" : " (si ritenta)");
        } catch (const std::exception& e) { log("archiviazione di %s non riuscita: %s", t.path.c_str(), e.what()); }
        return false;
    }

    bool apply_restore(uint64_t ino, Tracked& t) {
        try {
            auto st = ctl_.stats(ino);
            if (st.leaf_type != HFS_LEAF_PACKED) return true;
            ctl_.unpack(ino, st.gen);
            log("RIPRISTINATO %s (di nuovo in uso)", t.path.c_str());
            return true;
        } catch (const std::exception& e) { log("ripristino di %s non riuscito: %s (si ritenta)", t.path.c_str(), e.what()); }
        return false;
    }

    // Addestra dizionari per partizione sui file che stanno per essere archiviati (prima che lo siano).
    void maybe_train() {
        if (cfg_.dict_train == Mode::Off) return;
        try {
            size_t have = dicts() ? dicts_->v.size() : 0;
            size_t cap = res::max_dict_bytes(), limit = cfg_.dict_max;
            long ckb = res::module_param("cache_kb").value_or(0);
            if (ckb > 0) limit = std::min<size_t>(limit, std::max<size_t>(1, (size_t)ckb * 1024 / (cap + 32768)));   // tutti i dizionari devono stare nella cache
            if (have >= limit) return;
            if (have && since_train_ < cfg_.dict_retrain_bytes) return;
            std::vector<res::PartItem> items; uint64_t tot = 0;
            const size_t max_items = std::max<uint64_t>(1024, mem_.share(64ull << 20, 1, 4) / 256);     // anche l'elenco dei candidati ha un limite
            files_.for_each([&](uint64_t, Tracked& t) {
                auto& s = t.st;
                bool kind_ok = s.kind == Kind::Mail || s.kind == Kind::Other || s.kind == Kind::Elf;
                // prossimo ad essere archiviato: inattivo da idle_periods-1 periodi (questo e' il periodo che manca)
                tick();
                if (items.size() >= max_items || s.archived || t.no_pack || !kind_ok || s.cooldown > 1 || s.cur_hits || s.size < cfg_.pol.min_size || s.size > (16u << 20)) return;
                if (s.idle + 1 < cfg_.pol.idle_periods) return;
                auto h = head_of(t.path);
                items.push_back({t.path, s.size, res::genre_of(t.path, h.data(), h.size())});
                tot += s.size;
            });
            if (tot < cfg_.dict_min_bytes) return;
            uint64_t cluster_budget = TrainCfg{}.budget;
            if (cfg_.max_mem_mb) cluster_budget = std::min<uint64_t>(cluster_budget, ((uint64_t)cfg_.max_mem_mb << 20) / 4);
            if (cfg_.dict_cluster != Mode::Off && cluster_train(items, cluster_budget, limit - have)) { since_train_ = 0; return; }
            TrainCfg tc; unsigned nn = cfg_.numa_dicts ? (unsigned)res::numa_node_count() : 1;
            tc.partitions = (unsigned)std::min<size_t>(std::max(cfg_.dict_partitions, nn), limit - have); tc.cap = cap; tc.min_gain = cfg_.dict_min_gain;
            if (cfg_.max_mem_mb) tc.budget = std::min<uint64_t>(tc.budget, ((uint64_t)cfg_.max_mem_mb << 20) / 4);
            std::vector<std::string> notes;
            auto got = train_partitions(items, tc, "auto-" + std::to_string((long long)time(nullptr)),
                                        [&](const std::string& p) { return read_whole(p); }, [&] { th_.checkpoint(); }, notes);
            for (auto& n : notes) log("dizionari: %s", n.c_str());
            assign_nodes(got, nn);
            for (auto& d : got) {
                if (cfg_.dict_train == Mode::Apply) {
                    auto r = ctl_.dict_add(d.dict, d.label, d.node);
                    log("ADDESTRATO dizionario %u '%s' (nodo NUMA %d): %zu byte da %zu file, guadagno misurato %.1f%%%s", r.id, d.label.c_str(), d.node, d.dict.size(), d.files, d.gain, r.existed ? " (gia' presente)" : "");
                } else log("SIMULA addestramento '%s': %zu byte da %zu file, guadagno misurato %.1f%%", d.label.c_str(), d.dict.size(), d.files, d.gain);
            }
            since_train_ = 0;
        } catch (const std::exception& e) { log("addestramento dei dizionari non riuscito: %s", e.what()); since_train_ = 0; }
    }

    // Raggruppamento dei chunk (cluster.hpp) sui candidati dell'addestramento, confrontato con le partizioni di oggi sugli
    // stessi chunk di verifica. Con apply crea i dizionari, e dice di si', solo se il risparmio atteso su tutti i candidati
    // supera i byte di dizionario in piu' e se c'e' posto per tutti: altrimenti si addestra come sempre.
    bool cluster_train(std::vector<res::PartItem> items, uint64_t budget, size_t room) {
        std::sort(items.begin(), items.end(), [](auto& a, auto& b) { return a.path < b.path; });
        uint64_t tot = 0;
        for (auto& i : items) tot += i.size;
        size_t stride = tot > budget ? (size_t)(tot / budget) + 1 : 1;
        std::vector<std::vector<uint8_t>> data;
        std::vector<std::string> keys;
        std::vector<uint64_t> sizes;
        auto tick = [&] { th_.checkpoint(); };
        for (size_t k = 0; k < items.size(); k += stride) {
            tick();
            std::vector<uint8_t> c;
            try { c = read_whole(items[k].path); } catch (const std::exception&) { continue; }
            if (c.empty()) continue;
            keys.push_back(items[k].key);
            sizes.push_back(c.size());
            data.push_back(std::move(c));
        }
        std::vector<std::string_view> views;
        for (auto& f : data) views.emplace_back((const char*)f.data(), f.size());
        clu::Corpus co = clu::make_corpus(views, tick);
        if (!clu::enough(co)) { log("raggruppamento: saltato (%zu chunk di addestramento, %zu di verifica: troppo pochi)", co.train.size(), co.test.size()); return false; }
        std::vector<int> one(co.cs.size(), 0);
        auto eval = [&](const clu::Dicts& ds) { tick(); return (unsigned long long)clu::eval_test(co, ds, nullptr, tick); };
        auto train = [&](const std::vector<int>& lab, int groups) { tick(); return clu::train_dicts(co.cs, co.train, lab, groups); };
        const int parts = (int)std::clamp<unsigned>(cfg_.dict_partitions, 1, clu::K);
        auto plain = eval(clu::Dicts{});
        auto single = eval(train(one, 1));
        auto today_ds = train(clu::labels_by_file(co, keys, sizes, parts), parts);
        auto today = eval(today_ds);
        auto km = clu::kmeans(co.cs, co.train);
        auto kmeans = eval(train(km, clu::K));
        auto best = train(clu::refine(co, km, tick), clu::K);
        auto iter = eval(best);
        log("raggruppamento: %zu file, %zu chunk di verifica (%llu byte); compressi: senza dizionario %llu, uno solo %llu, "
            "partizioni di oggi (%d, %zu byte di dizionari) %llu, k-means %llu, k-means + iterativo (%zu byte di dizionari) %llu",
            data.size(), co.test.size(), (unsigned long long)co.test_raw, plain, single, parts, today_ds.bytes, today, kmeans, best.bytes, iter);
        if (cfg_.dict_cluster != Mode::Apply || cfg_.dict_train != Mode::Apply) return false;
        const double saved = ((double)today - (double)iter) / (double)co.test_raw * (double)tot;       // stimato su tutti i candidati
        const double extra = (double)best.bytes - (double)today_ds.bytes;
        if (room < (size_t)clu::K || iter >= plain || saved <= extra) {
            log("raggruppamento non applicato: risparmio atteso %.0f byte, dizionari in piu' %.0f byte, posto per %zu dizionari", saved, extra, room);
            return false;
        }
        const std::string base = "clu-" + std::to_string((long long)time(nullptr));
        unsigned made = 0;
        for (size_t g = 0; g < best.raw.size(); g++) {
            if (best.raw[g].empty()) continue;
            tick();
            auto r = ctl_.dict_add(best.raw[g], base + "-g" + std::to_string(g + 1), -1);
            if (!r.existed) made++;
        }
        log("ADDESTRATI %u dizionari da raggruppamento (risparmio atteso %.0f byte, dizionari in piu' %.0f byte)", made, saved, extra);
        return true;
    }

    // Toglie lo stato dei file cancellati (e aggiorna il percorso di quelli rinominati): altrimenti cresce senza limite.
    // In memoria si rifa' la scansione solo se manca qualcosa; a fette sempre, perche' li' arrivano anche i file nuovi.
    void prune() {
        if (!files_.sharded()) {
            bool gone = false;
            struct stat sb;
            files_.for_each([&](uint64_t ino, Tracked& t) { if (!gone && (::lstat(t.path.c_str(), &sb) || sb.st_ino != ino)) gone = true; });
            if (!gone) return;
        }
        scan(true);
        for (auto it = dd_.begin(); it != dd_.end();) {
            // a fette non si cerca voce per voce: le impronte hanno gia' un limite proprio
            if (!files_.sharded() && !files_.with(it->first, [](Tracked&) {})) { it = dd_.erase(it); ++dd_ver_; }
            else ++it;
        }
    }

    static bool is_mp3_name(const std::string& p) {
        return p.size() > 4 && !strcasecmp(p.c_str() + p.size() - 4, ".mp3");
    }
    void mp3_phase() {
        if (mp3_pending_.empty()) return;
        std::vector<std::string> paths;
        paths.swap(mp3_pending_);
        try {
            if (!mp3_) {
                mp3::Options o;
                o.apply = cfg_.mp3 == Mode::Apply;
                o.group_bytes = cfg_.mp3_group_bytes;
                if (!cfg_.state_dir.empty()) o.state = cfg_.state_dir + "/mp3.tsv";
                mp3_ = std::make_unique<mp3::Groups>(ctl_, o, [this](const std::string& s) { log("%s", s.c_str()); });
            }
            mp3_->add(paths, [&] { th_.checkpoint(); });
        } catch (const std::exception& e) { log("mp3: %s", e.what()); }
    }

    void end_of_period() {
        period_no_++;
        prune();
        phase("addestramento", [&] { maybe_train(); });
        phase("archiviazione", [&] {
        files_.for_each([&](uint64_t ino, Tracked& t) {
            th_.checkpoint();       // cortesia: aspetta se le applicazioni stanno usando il volume
            if (cfg_.archive == Mode::Apply || cfg_.restore == Mode::Apply) sync_archived(ino, t);
            // aggiorna dimensione e classe dai dati reali del file (la classe puo' cambiare dopo la prima scrittura)
            struct stat sb;
            if (::lstat(t.path.c_str(), &sb) == 0 && S_ISREG(sb.st_mode)) {
                t.st.size = sb.st_size;
                if (!t.st.archived && t.st.kind != Kind::Hot) classify_file(t, sb);
            }
            Decision d = end_period(t.st, cfg_.pol);
            // gli MP3 inattivi vanno alla loro via (tutti insieme, dopo il giro); zstd non li ridurrebbe
            if (cfg_.mp3 != Mode::Off && is_mp3_name(t.path) && (d == Decision::Archive || (!t.st.archived && t.st.idle >= cfg_.pol.idle_periods))) {
                if (!t.no_pack) mp3_pending_.push_back(t.path);
                if (d == Decision::Archive) t.st.archived = false;
                return;
            }
            if (d == Decision::Archive) {
                if (cfg_.archive == Mode::Off) { t.st.archived = false; return; }
                if (cfg_.archive == Mode::Apply) {
                    if (t.no_pack || !apply_archive(ino, t)) t.st.archived = false;
                    return;
                }
                try {
                    // l'archivio simulato sta in memoria: il file si legge intero e i contenuti si tengono entro una quota
                    if (t.st.size > mem_.share(UINT64_MAX, 1, 4)) {
                        defer("archiviazione simulata", ino, "non sta in un quarto della memoria libera: riprende con --max-mem piu' alto o in applicazione", t.path);
                        t.st.archived = false; return;
                    }
                    ArchiveStats as;
                    store_.max_payload = store_.payload_bytes() + mem_.share(1ull << 30, 1, 4);
                    t.recipe = store_.add(read_whole(t.path), as);
                    t.has_recipe = t.recipe.complete;
                    if (files_.sharded() && t.has_recipe) {       // a fette le ricette non si possono tenere: niente prova di ripristino
                        store_.release(t.recipe); t.has_recipe = false;
                        defer("duplicati fra file nell'archivio simulato", 0, "stato a fette: si contano solo quelli interni a ogni file");
                    }
                    if (!t.recipe.complete) { store_.release(t.recipe); defer("verifica di ripristino simulata", 0, "contenuti oltre la quota di memoria: per quei file si contano solo i byte"); }
                    log("SIMULA archivia %s [%s]: logico %llu -> nuovo %llu byte (chunk duplicati %llu/%llu)", t.path.c_str(), kind_name(t.st.kind),
                        (unsigned long long)as.logical, (unsigned long long)as.stored, (unsigned long long)as.dup_chunks, (unsigned long long)as.chunks);
                } catch (const std::exception& ex) { log("archiviazione simulata di %s fallita: %s", t.path.c_str(), ex.what()); t.st.archived = false; }
            } else if (d == Decision::Restore) {
                if (cfg_.restore == Mode::Off) return;
                if (cfg_.restore == Mode::Apply) {
                    if (!apply_restore(ino, t)) t.st.archived = true;          // riprova al prossimo periodo
                    return;
                }
                if (t.has_recipe) {
                    try {
                        auto back = store_.restore(t.recipe);
                        bool same = back == read_whole(t.path);
                        log("SIMULA ripristina %s: ricostruiti %zu byte, %s file attuale", t.path.c_str(), back.size(), same ? "identici al" : "DIVERSI dal");
                        store_.release(t.recipe);
                    } catch (const std::exception& ex) { log("ripristino simulato di %s fallito: %s", t.path.c_str(), ex.what()); }
                    t.has_recipe = false;
                } else log("SIMULA ripristina %s", t.path.c_str());
            }
        });
        files_.clear_pending();
        });
        phase("mp3", [&] { mp3_phase(); });
        if (cfg_.groups != Mode::Off) phase("gruppi", [&] { groups_report(); });
        if (cfg_.compact != Mode::Off) phase("compattamento", [&] { maybe_compact(); });
        if (!cfg_.identify.empty()) phase("classificazione", [&] { maybe_identify(); });
        if (cfg_.relayout != Mode::Off) phase("riordino", [&] { maybe_relayout(); });
        if (cfg_.seqdedup != Mode::Off) phase("dedup-gerarchica", [&] { maybe_seqdedup(); });
        if (cfg_.treelayout != Mode::Off) maybe_treelayout();
        if (cfg_.scrub) maybe_scrub();
    }

    // Dedup gerarchica: i riferimenti di primo livello dei file archiviati si raccolgono in sequenze condivise (nodi annidati)
    // dove la stessa successione di chunk ricorre, riusando quelle gia' nel volume. Si lavora a lotti entro --seq-mem-mb. Cambia solo
    // i metadati: i dati non si toccano. Se nessun file e' cambiato dall'ultima passata non si fa nulla.
    // B-tree COW: con il tempo l'ordine delle chiavi non segue piu' quello dei blocchi. Si misura (tutto l'albero, a cache calda)
    // e, sopra soglia e solo su supporto rotante, si riordina a passi limitati. Su SSD il costo di un salto e' trascurabile:
    // si misura e si riferisce soltanto.
    // Scrub: se e' passato l'intervallo si fa una passata a passi, con un tetto di byte per periodo (mbps * periodo) e le
    // pause di cortesia. Gli errori si registrano con il punto preciso; non si ripara (manca una seconda copia).
    void maybe_scrub() {
        try {
            time_t now = time(nullptr);
            if (!scrubbing_) {
                if (scrub_last_ && difftime(now, scrub_last_) < cfg_.scrub_hours * 3600.0) return;
                scrubbing_ = true; scrub_io_ = {}; scrub_errors_ = scrub_blocks_ = 0;
            }
            uint64_t budget = (uint64_t)std::max(16.0, cfg_.scrub_mbps * 1048576.0 * cfg_.period_s / 4096.0);
            uint64_t used = 0;
            while (used < budget) {
                th_.checkpoint();
                scrub_io_.max_blocks = (uint32_t)std::min<uint64_t>(1024, budget - used);
                std::vector<hfs_scrub_err> errs;
                scrub_io_ = ctl_.scrub_step(scrub_io_, errs);
                used += std::max<uint64_t>(1, scrub_io_.blocks); scrub_blocks_ += scrub_io_.blocks; scrub_errors_ += scrub_io_.errors;
                for (auto& e : errs) log("SCRUB ERRORE tipo %u blocco %llu oggetto %llu offset %llu", e.type, (unsigned long long)e.block, (unsigned long long)e.obj, (unsigned long long)e.off);
                if (scrub_io_.done) {
                    log("SCRUB completato: %llu blocchi letti, %llu errori", (unsigned long long)scrub_blocks_, (unsigned long long)scrub_errors_);
                    scrubbing_ = false; scrub_last_ = now; return;
                }
                scrub_io_.from_obj = scrub_io_.next_obj; scrub_io_.from_off = scrub_io_.next_off; scrub_io_.from_type = scrub_io_.next_type;
            }
        } catch (const std::exception& e) { log("scrub non riuscito: %s", e.what()); scrubbing_ = false; scrub_last_ = time(nullptr); }
    }

    void maybe_treelayout() {
        try {
            auto m = ctl_.tree_measure();
            if (m.leaves < 64) return;
            double frag = 100.0 * (double)(m.runs - 1) / (double)m.leaves;
            double avg = (double)m.seek_blocks / (double)(m.leaves - 1);
            if (frag < cfg_.tree_frag) return;
            bool hdd = ctl_.info().media != 2 /* SSD */;
            if (cfg_.treelayout != Mode::Apply || !hdd) {
                if (tree_logged_ != m.runs) { tree_logged_ = m.runs; log("%s B-tree: %llu foglie, %.1f%% frammentate, distanza media %.0f blocchi%s", cfg_.treelayout == Mode::Apply ? "OSSERVA" : "SIMULA", (unsigned long long)m.leaves, frag, avg, hdd ? "" : " (SSD: non si riordina)"); }
                return;
            }
            th_.checkpoint();
            uint64_t moved = ctl_.tree_relayout(cfg_.tree_batch, [&] { th_.checkpoint(); });
            auto a = ctl_.tree_measure();
            log("RIORDINO B-TREE: %llu foglie spostate; frammentazione %.1f%% -> %.1f%%, distanza media %.0f -> %.0f blocchi", (unsigned long long)moved, frag,
                a.leaves ? 100.0 * (double)(a.runs - 1) / (double)a.leaves : 0.0, avg, a.leaves > 1 ? (double)a.seek_blocks / (double)(a.leaves - 1) : 0.0);
        } catch (const std::exception& e) { log("riordino del B-tree non riuscito: %s", e.what()); }
    }

    void maybe_seqdedup() {
        try {
            std::vector<uint64_t> inos;
            uint64_t sig = 1469598103934665603ULL;
            files_.for_each([&](uint64_t ino, Tracked& t) {
                if (!t.st.archived) return;
                th_.checkpoint();
                // somma di impronte: non dipende dall'ordine di visita, che a fette e tabella cambia
                uint64_t h = (1469598103934665603ULL ^ ino) * 1099511628211ULL; h = (h ^ ctl_.stats(ino).gen) * 1099511628211ULL;
                sig += h;
                inos.push_back(ino);
            });
            const uint64_t budget = mem_.share(cfg_.seq_mem_mb << 20, 3, 4);
            if (inos.size() < 1 || !seq_sched_.due(sig, period_no_, budget)) return;
            SeqRunOpts so; so.plan.min_gain = cfg_.seq_min_gain; so.mem_bytes = budget;
            if (!cfg_.seq_batch_refs && so.mem_bytes < 1000 * so.bytes_per_ref) {
                seq_sched_.incomplete(sig, period_no_, budget, "memoria insufficiente per un lotto");
                log("dedup gerarchica rinviata: %s; si riprova fra %llu periodi o se la memoria disponibile cresce", seq_sched_.why.c_str(), (unsigned long long)seq_sched_.wait);
                return;
            } so.batch_refs = cfg_.seq_batch_refs; so.apply = cfg_.seqdedup == Mode::Apply;
            so.pause = [&] { th_.checkpoint(); };
            so.log = [&](const std::string& m) { log("dedup gerarchica: %s", m.c_str()); };
            auto R = seq_run(ctl_, inos, so);
            seq_sched_.finished(sig, period_no_, budget, R);        // SEQ_APPLY non cambia la generazione dei file
            if (seq_sched_.wait) log("dedup gerarchica incompleta: %s; si riprova fra %llu periodi o se la memoria disponibile cresce", seq_sched_.why.c_str(), (unsigned long long)seq_sched_.wait);
            for (auto& [ino, why] : R.reasons) defer("dedup gerarchica", ino, why, files_.path_of(ino));
            if (R.windowed_files) log("dedup gerarchica: %llu file oltre il tetto lavorati a finestre (%llu finestre)", (unsigned long long)R.windowed_files, (unsigned long long)R.windows);
            if (!R.planned_ops && !R.skipped_big) { log("dedup gerarchica: nessuna successione ripetuta che convenga (%zu file, %llu riferimenti, %llu sequenze note)", inos.size(), (unsigned long long)R.refs_before, (unsigned long long)R.known); return; }
            if (!so.apply)
                log("SIMULA dedup gerarchica: %zu file, riferimenti %llu -> %llu, %llu lotti (al massimo %llu riferimenti per lotto), %llu operazioni di cui %llu su sequenze esistenti (profondita' massima %u), metadati risparmiati ~%lld byte%s",
                    inos.size(), (unsigned long long)R.refs_before, (unsigned long long)R.refs_after, (unsigned long long)R.batches, (unsigned long long)R.peak_batch_refs,
                    (unsigned long long)R.ops, (unsigned long long)R.reused_ops, R.deepest, (long long)R.net,
                    R.partial ? " (PARZIALE: lo stato simulato supera il tetto di memoria)" : "");
            else
                log("DEDUP GERARCHICA: %llu file in %llu lotti e %llu passate (al massimo %llu riferimenti per lotto): %llu operazioni (%llu su sequenze esistenti), %llu nodi creati, riferimenti %llu -> %llu, ~%lld byte; file saltati %llu, file troppo grandi per il tetto %llu, operazioni pianificate %llu%s%s",
                    (unsigned long long)R.files, (unsigned long long)R.batches, (unsigned long long)R.passes, (unsigned long long)R.peak_batch_refs, (unsigned long long)R.ops,
                    (unsigned long long)R.reused_ops, (unsigned long long)R.created, (unsigned long long)R.refs_before, (unsigned long long)R.refs_after, (long long)R.net,
                    (unsigned long long)R.failed_files, (unsigned long long)R.skipped_big, (unsigned long long)R.planned_ops, R.last_error.empty() ? "" : ": ", R.last_error.c_str());
        } catch (const std::exception& e) { log("dedup gerarchica non riuscita: %s", e.what()); }
    }

    // Riordino fisico: i file archiviati che si leggono insieme (gruppo dell'ipergrafo per la posta, altrimenti la cartella)
    // vengono messi uno dopo l'altro sul disco, in ordine di percorso. Si rifa solo quando cambia l'insieme dei file archiviati.
    void maybe_relayout() {
        try {
            uint64_t sig = 0;
            size_t archived = 0;
            files_.for_each([&](uint64_t ino, Tracked& t) {
                if (!t.st.archived) return;
                ++archived;
                sig += (1469598103934665603ULL ^ ino) * 1099511628211ULL;
            });
            if (!archived || sig == relayout_sig_) return;
            RelayoutOpts o; o.min_jump_pct = cfg_.relayout_min_jump; o.dry = cfg_.relayout == Mode::Sim;
            o.pause = [&] { th_.checkpoint(); };
            RelayoutResult r;
            std::unordered_set<uint64_t> placed; o.placed = &placed;
            struct Item { std::string path; uint64_t ino, size; bool operator<(const Item& x) const { return path < x.path; } };
            std::map<std::string, std::vector<Item>> groups;
            uint64_t held = 0;
            const uint64_t max_held = std::max<uint64_t>(1u << 20, mem_.share(256ull << 20, 1, 4));
            auto flush = [&] {
                for (auto& [key, v] : groups) {
                    std::sort(v.begin(), v.end());
                    // un gruppo grande si riordina a finestre: ogni chunk (~8 KiB di file) costa ~128 byte di memoria
                    uint64_t window = std::max<uint64_t>(1024, mem_.share(512ull << 20, 1, 2) / 128), est = 0;
                    std::vector<uint64_t> part;
                    for (auto& x : v) {
                        part.push_back(x.ino); est += x.size / 8192 + 1;
                        if (est >= window) { relayout_group(ctl_, part, o, r); part.clear(); est = 0; }
                    }
                    if (!part.empty()) relayout_group(ctl_, part, o, r);
                }
                groups.clear(); held = 0;
            };
            files_.for_each([&](uint64_t ino, Tracked& t) {
                if (!t.st.archived) return;
                std::string key = t.mail_group >= 0 ? "gruppo " + std::to_string(t.mail_group) : t.path.substr(0, t.path.rfind('/'));
                held += t.path.size() + 128;
                groups[key].push_back({t.path, ino, t.st.size});
                if (held >= max_held) flush();          // troppi file per il tetto: si riordina cio' che si e' raccolto
            });
            flush();
            relayout_sig_ = sig;
            if (o.dry) log("SIMULA riordino fisico: %zu gruppi, %zu file, %zu chunk, salti fra chunk consecutivi %llu (%.1f%%)", r.groups, r.files, r.chunks,
                           (unsigned long long)r.jumps_before, r.chunks ? 100.0 * r.jumps_before / r.chunks : 0.0);
            else log("RIORDINATO: %zu gruppi su %zu (%zu file, %zu chunk): salti %llu -> %llu, spostati %llu chunk (%llu byte), saltati %llu", r.relaid, r.groups, r.files, r.chunks,
                     (unsigned long long)r.jumps_before, (unsigned long long)r.jumps_after, (unsigned long long)r.moved, (unsigned long long)r.bytes, (unsigned long long)r.skipped);
        } catch (const std::exception& e) { log("riordino fisico non riuscito: %s", e.what()); }
    }

    // Compattamento dei segmenti PACKED: a fine periodo, un po' alla volta e con la stessa cortesia delle altre operazioni.
    // Classifica, a fette e solo tra i file inattivi, il contenuto non ancora visto: tipo dall'intestazione e tipi dei
    // tratti codificati al suo interno. Per ora si registra soltanto: nessun file cambia.
    void maybe_identify() {
        if (!formats_) {
            formats_ = std::make_unique<fmt::Registry>();
            for (auto& n : formats_->load(cfg_.identify)) log("%s", n.c_str());
        }
        std::vector<std::pair<uint64_t, std::string>> todo;
        files_.for_each([&](uint64_t ino, Tracked& t) {
            if (todo.size() < 4096 && t.st.idle >= 1 && !t.st.cur_hits && t.st.size && t.st.size <= (16u << 20) && !identified_.count(ino)) todo.emplace_back(ino, t.path);
        });
        uint64_t done = 0, bytes = 0;
        for (auto& [ino, path] : todo) {
            th_.checkpoint();
            if (bytes >= (256u << 20)) break;                      // tetto per periodo
            try {
                auto c = read_whole(path);
                formats_->classify(c.data(), c.size(), fmt_files_, fmt_parts_);
                bytes += c.size(), done++;
            } catch (const std::exception&) {}
            identified_.insert(ino);
        }
        if (!done) return;
        auto line = [](const fmt::Totals& t) {
            std::string s;
            for (auto& [k, v] : t) s += " " + k + "=" + std::to_string(v.files) + "/" + std::to_string(v.bytes);
            return s;
        };
        log("classificazione (file/byte):%s; tratti interni:%s", line(fmt_files_).c_str(), line(fmt_parts_).c_str());
    }

    void maybe_compact() {
        try {
            CompactOpts o; o.min_dead = cfg_.compact_min_dead; o.max_seg = cfg_.compact_max_seg; o.dry = cfg_.compact == Mode::Sim;
            o.pause = [&] { th_.checkpoint(); };
            auto r = compact(ctl_, o);
            if (!r.candidates) return;
            if (o.dry) log("SIMULA compattamento: %zu segmenti con >= %.0f%% di spazio morto su %zu (morto totale %.1f%%)", r.candidates, o.min_dead, r.segments, r.dead_pct());
            else log("COMPATTATO: %llu chunk (%llu byte) spostati, blocchi usati %llu -> %llu, saltati %llu", (unsigned long long)r.moved, (unsigned long long)r.bytes,
                     (unsigned long long)r.used_before, (unsigned long long)r.used_after, (unsigned long long)r.skipped);
        } catch (const std::exception& e) { log("compattamento non riuscito: %s", e.what()); }
    }

    void groups_report() {
        size_t total = 0;
        files_.for_each([&](uint64_t, Tracked& t) { if (t.st.kind == Kind::Mail && t.st.archived) ++total; });
        if (total < 16 || total == last_groups_) return;      // niente da rifare se non e' cambiato l'insieme
        // i messaggi si leggono uno alla volta; in memoria restano solo gli sketch (~4 KiB a messaggio con l'ipergrafo): se non ci stanno, campione
        size_t max_mails = mem_.share(1ull << 30, 1, 2) / 4096;
        if (max_mails < 16) { defer("gruppi", 0, "memoria insufficiente: riprende con --max-mem piu' alto"); return; }
        last_groups_ = total;
        const size_t step = (total + max_mails - 1) / max_mails;
        std::vector<uint64_t> mail_inos;
        std::vector<std::string> mail_paths;
        size_t n = 0;
        files_.for_each([&](uint64_t ino, Tracked& t) {
            if (t.st.kind == Kind::Mail && t.st.archived && n++ % step == 0) { mail_inos.push_back(ino); mail_paths.push_back(t.path); }
        });
        if (step > 1) log("gruppi: campione di %zu messaggi su %zu (tetto di memoria)", mail_inos.size(), total);
        std::vector<std::vector<uint64_t>> sk;
        std::vector<uint64_t> read_inos;
        std::vector<std::string> read_paths;
        for (size_t i = 0; i < mail_inos.size(); i++) {
            th_.checkpoint();
            try { sk.push_back(sketch(read_whole(mail_paths[i]))); read_inos.push_back(mail_inos[i]); read_paths.push_back(mail_paths[i]); } catch (const std::exception&) {}
        }
        mail_inos.swap(read_inos); mail_paths.swap(read_paths);
        if (mail_inos.size() < 16) return;
        auto g = build_hypergraph(sk);
        if (th_.enabled()) set_partition_threads(1);
        th_.checkpoint();
        int parts = std::max<int>(2, (int)(mail_inos.size() / 64));
        const char* who = "";
        auto part = partition(g, parts, 0.25, &who);
        log("gruppi: partizionatore %s, %zu file in %d gruppi", who, mail_inos.size(), parts);
        {
            std::unordered_map<uint64_t, int> group_of;
            for (size_t i = 0; i < mail_inos.size(); i++) group_of[mail_inos[i]] = part[i];
            files_.for_each([&](uint64_t ino, Tracked& t) { auto it = group_of.find(ino); t.mail_group = it == group_of.end() ? -1 : it->second; });
        }
        relayout_sig_ = 0;                                   // i gruppi sono cambiati: il riordino va rivalutato
        for (int gi = 0; gi < parts; gi++) {
            std::vector<std::vector<uint8_t>> grp;
            uint64_t used = 0, quota = mem_.share(32ull << 20, 1, 4);       // campione del gruppo per addestramento e verifica
            for (size_t i = 0; i < mail_inos.size() && used < quota; i++)
                if (part[i] == gi) try { tick(); grp.push_back(read_whole(mail_paths[i])); used += grp.back().size(); } catch (const std::exception&) {}
            if (grp.empty()) continue;
            auto r = train_and_eval(gi, grp);
            log("SIMULA dizionario gruppo %d: %zu file, guadagno sul campione di valutazione %.1f%% -> %s", gi, r.files, 100 * r.gain(), r.accepted ? "accettato" : "scartato");
        }
    }

    void maybe_launch(uint64_t now_ns) {
        for (uint64_t exe : tracer_.executables()) {
            if (tracer_.launches(exe) < cfg_.min_launches) continue;
            auto plan = tracer_.plan(exe);
            uint64_t sig = tracer_.launches(exe);
            for (auto& [ino, order] : plan) for (uint64_t p : order) sig = sig * 1099511628211ULL + p + ino;
            if (launch_sig_[exe] == sig) continue;
            // isteresi: dopo una ridisposizione si ripianifica solo quando i lanci osservati sono raddoppiati
            if (cfg_.launch == Mode::Apply && launch_applied_at_.count(exe) && tracer_.launches(exe) < 2 * launch_applied_at_[exe]) continue;
            auto exe_path = files_.path_of(exe);
            if (exe_path.empty()) exe_path = "?";
            size_t total = 0;
            for (auto& [ino, o] : plan) total += o.size();
            log("lancio di %s: %zu lanci osservati, piano di %zu pagine in %zu file", exe_path.c_str(), tracer_.launches(exe), total, plan.size());
            bool all_done = true;
            for (auto& [ino, order] : plan) {
                if (order.size() < 2) continue;
                std::string path = files_.path_of(ino);
                if (path.empty() && std::chrono::duration<double>(std::chrono::steady_clock::now() - last_scan_).count() >= 1.0) { scan(); path = files_.path_of(ino); }
                if (path.empty()) continue;
                if (cfg_.launch == Mode::Sim) { log("SIMULA ridisponi %s secondo la traccia (%zu pagine)", path.c_str(), order.size()); continue; }
                {   // un file con un ordine di lancio ottimizzato non si archivia piu': la compressione ne perderebbe la disposizione fisica
                    files_.with(ino, [&](Tracked& t) { if (t.st.kind != Kind::Hot) { t.st.kind = Kind::Hot; log("%s usato per i lanci: non si archivia piu'", path.c_str()); } });
                }
                if (layout_matches(path, order)) { log("%s e' gia' nell'ordine di lancio", path.c_str()); continue; }
                if (ctl_.stats(ino).open_count) { all_done = false; continue; }          // in uso: riprova piu' tardi
                if (cfg_.launch == Mode::Apply && ctl_.stats(ino).leaf_type == HFS_LEAF_PACKED) {
                    // un programma lanciato spesso e' per definizione in uso: lo si riporta PLAIN (poi si ridispone)
                    try {
                        ctl_.unpack(ino, ctl_.stats(ino).gen);
                        log("RIPRISTINATO %s (programma lanciato spesso: serve l'ordine di lancio)", path.c_str());
                        files_.with(ino, [&](Tracked& t) { t.st.archived = false; t.st.cooldown = cfg_.pol.cooldown_factor * cfg_.pol.idle_periods; t.st.idle = 0; });
                    } catch (const std::exception& e) { log("ripristino di %s non riuscito: %s", path.c_str(), e.what()); all_done = false; continue; }
                }
                auto r = apply_layout(ctl_, cfg_.mnt, path, ino, order);
                if (r.applied) {
                    log("RIDISPOSTO %s: %zu pagine in ordine di lancio (contenuto verificato dal kernel)", path.c_str(), order.size());
                    if (layout_matches(path, order)) log("ordine fisico verificato (FIBMAP) per %s", path.c_str());
                    else { log("ATTENZIONE: ordine fisico NON rispettato per %s", path.c_str()); all_done = false; }
                }
                else {
                    // il file puo' essere rilanciato fra il controllo qui sopra e lo scambio: il kernel rifiuta, si riprova al prossimo periodo
                    log(r.deferred ? "ridisposizione di %s rinviata, file in uso o cambiato (%s)" : "ridisposizione di %s non riuscita: %s", path.c_str(), r.why.c_str());
                    all_done = false;
                }
            }
            if (all_done) { launch_sig_[exe] = sig; launch_applied_at_[exe] = tracer_.launches(exe); }
        }
        (void)now_ns;
    }

    void load_state() {
        if (cfg_.state.empty()) return;
        std::ifstream f(cfg_.state);
        std::string line;
        while (std::getline(f, line)) {
            std::istringstream is(line);
            uint64_t ino; int kind, arch; uint32_t idle, cool; uint64_t size; std::string path;
            if (!(is >> ino >> kind >> arch >> idle >> cool >> size) || !std::getline(is >> std::ws, path)) continue;
            Tracked t; t.path = path; t.st.kind = (Kind)kind; t.st.idle = idle; t.st.cooldown = cool; t.st.size = size;
            t.st.archived = false;                 // lo stato simulato non sopravvive: l'archivio e' in memoria
            files_.put(ino, std::move(t));
        }
    }
    void save_state() {
        if (cfg_.state.empty()) return;
        std::ofstream f(cfg_.state, std::ios::trunc);
        files_.for_each([&](uint64_t ino, Tracked& t) {
            f << ino << ' ' << (int)t.st.kind << ' ' << t.st.archived << ' ' << t.st.idle << ' ' << t.st.cooldown << ' ' << t.st.size << ' ' << t.path << '\n';
        });
    }
};

static int usage() {
    fprintf(stderr,
        "uso: hyperfsd analyze <cartella> [gruppi] [--throttle <cartella-di-prova>] [--loop]   simulazione offline (nessuna modifica)\n"
        "     hyperfsd run <punto-di-montaggio> [opzioni]\n"
        "  --archive|--restore|--groups|--launch off|sim|apply   (predefinito: sim; archive/restore=apply usano la foglia PACKED)\n"
        "  --dedup off|sim|apply  --dedup-min-share PERCENTO  --dedup-min-kb KB   (dedup dei contenuti incomprimibili: chunk RAW, solo se convengono)\n"
        "  --scrub on|off  --scrub-hours H  --scrub-mbps MB/s   (verifica periodica dal disco, sola lettura; predefinito off)\n"
        "  --treelayout off|sim|apply  --tree-frag PCT  --tree-batch N   (riordino fisico delle foglie del B-tree, solo HDD; predefinito sim)\n"
        "  --seqdedup off|sim|apply  --seq-min-gain BYTE  --seq-mem-mb MB   (dedup gerarchica: sequenze condivise di riferimenti fra i file archiviati; predefinito sim)\n"
        "  --relayout off|sim|apply  --relayout-min-jump PERCENTO   (riordino fisico: i file letti insieme uno dopo l'altro sul disco; predefinito off)\n"
        "  --compact off|sim|apply  --compact-min-dead PERCENTO  --compact-max-seg N   (compattamento dei segmenti PACKED)\n"
        "  --period SEC  --run-for SEC  --state FILE  --min-launches N\n"
        "  --hot-restores N (ripristini dopo i quali il file e' attivo, 2)\n"
        "  --idle-hours H (inattivita' in ore; sostituisce --idle-periods)  --max-mem MiB (tetto operativo, 512; 0 = nessuno)  --max-mem-file FILE (MiB riletti a ogni periodo)  --state-dir DIR (fette dello stato se non sta nel tetto, /var/tmp)  --numa off|auto|NODO  --numa-dicts on|off\n"
        "  --mp3 off|sim|apply  --mp3-group-mb MB (ricompressione degli MP3 per somiglianza dell'audio)\n"
        "  --dict-train off|sim|apply  --dict-cluster off|sim|apply  --identify CARTELLA-PLUGIN  --base64 on|off  --hex on|off  --dict-partitions N  --dict-max N  --dict-min-kb KB  --dict-retrain-mb MB  --dict-min-gain %%\n"
        "  --pack-span-mb MB (campata di archiviazione, predefinito 16; i file grandi si archiviano a pezzi, senza limite di dimensione)\n"
        "  --idle-periods N  --restore-hits N  --window N  --min-size B  --throttle on|off (predefinito on)  -v\n");
    return 2;
}

int main(int argc, char** argv) try {
    std::vector<std::string> a(argv + 1, argv + argc);
    if (a.size() >= 2 && a[0] == "analyze") {
        unsigned k = 4; bool thr = false, loop = false; std::string probe = a[1];
        for (size_t i = 2; i < a.size(); i++) {
            if (a[i] == "--throttle" && i + 1 < a.size()) { thr = true; probe = a[++i]; }
            else if (a[i] == "--loop") loop = true;
            else k = (unsigned)atoi(a[i].c_str());
        }
        Throttle th(probe, thr);
        return cmd_analyze(a[1], k, thr ? &th : nullptr, loop);
    }
    if (a.size() < 2 || a[0] != "run") return usage();
    Config c;
    c.mnt = a[1];
    for (size_t i = 2; i < a.size(); i++) {
        auto need = [&]() -> std::string { if (i + 1 >= a.size()) throw std::runtime_error("manca il valore di " + a[i]); return a[++i]; };
        const std::string& o = a[i];
        if (o == "--archive") c.archive = parse_mode(need());
        else if (o == "--restore") c.restore = parse_mode(need());
        else if (o == "--groups") c.groups = parse_mode(need());
        else if (o == "--launch") c.launch = parse_mode(need());
        else if (o == "--dedup") c.dedup = parse_mode(need());
        else if (o == "--dedup-min-share") c.dedup_min_share = atof(need().c_str());
        else if (o == "--dedup-min-kb") c.dedup_min_bytes = strtoull(need().c_str(), nullptr, 0) << 10;
        else if (o == "--scrub") c.scrub = need() == "on";
        else if (o == "--scrub-hours") c.scrub_hours = atof(need().c_str());
        else if (o == "--scrub-mbps") c.scrub_mbps = atof(need().c_str());
        else if (o == "--treelayout") c.treelayout = parse_mode(need());
        else if (o == "--tree-frag") c.tree_frag = atof(need().c_str());
        else if (o == "--tree-batch") c.tree_batch = (unsigned)std::max(1, atoi(need().c_str()));
        else if (o == "--seqdedup") c.seqdedup = parse_mode(need());
        else if (o == "--seq-batch-refs") c.seq_batch_refs = strtoull(need().c_str(), nullptr, 0);
        else if (o == "--seq-mem-mb") c.seq_mem_mb = strtoull(need().c_str(), nullptr, 0);
        else if (o == "--seq-min-gain") c.seq_min_gain = strtoull(need().c_str(), nullptr, 0);
        else if (o == "--relayout") c.relayout = parse_mode(need());
        else if (o == "--relayout-min-jump") c.relayout_min_jump = atof(need().c_str());
        else if (o == "--compact") c.compact = parse_mode(need());
        else if (o == "--compact-min-dead") c.compact_min_dead = atof(need().c_str());
        else if (o == "--compact-max-seg") c.compact_max_seg = (unsigned)atoi(need().c_str());
        else if (o == "--period") c.period_s = atof(need().c_str());
        else if (o == "--run-for") c.run_for_s = atof(need().c_str());
        else if (o == "--state") c.state = need();
        else if (o == "--hot-restores") c.pol.hot_restores = (unsigned)atoi(need().c_str());
        else if (o == "--min-launches") c.min_launches = (unsigned)atoi(need().c_str());
        else if (o == "--idle-periods") c.pol.idle_periods = (unsigned)atoi(need().c_str());
        else if (o == "--restore-hits") c.pol.restore_hits = (unsigned)atoi(need().c_str());
        else if (o == "--window") c.pol.window = (unsigned)atoi(need().c_str());
        else if (o == "--min-size") c.pol.min_size = strtoull(need().c_str(), nullptr, 0);
        else if (o == "--dict-train") c.dict_train = parse_mode(need());
        else if (o == "--dict-cluster") c.dict_cluster = parse_mode(need());
        else if (o == "--identify") c.identify = need();
        else if (o == "--mp3") c.mp3 = parse_mode(need());
        else if (o == "--mp3-group-mb") c.mp3_group_bytes = std::max(1ull, strtoull(need().c_str(), nullptr, 0)) << 20;
        else if (o == "--base64") c.base64 = std::string(need()) == "on";
            else if (o == "--hex") c.hex = std::string(need()) == "on";
        else if (o == "--dict-partitions") c.dict_partitions = (unsigned)std::max(1, atoi(need().c_str()));
        else if (o == "--dict-max") c.dict_max = (unsigned)atoi(need().c_str());
        else if (o == "--dict-min-kb") c.dict_min_bytes = strtoull(need().c_str(), nullptr, 0) << 10;
        else if (o == "--dict-retrain-mb") c.dict_retrain_bytes = strtoull(need().c_str(), nullptr, 0) << 20;
        else if (o == "--dict-min-gain") c.dict_min_gain = atof(need().c_str());
        else if (o == "--pack-span-mb") c.pack_span = strtoull(need().c_str(), nullptr, 0) << 20;
        else if (o == "--idle-hours") c.idle_hours = atof(need().c_str());
        else if (o == "--max-mem") c.max_mem_mb = (unsigned)atoi(need().c_str());
        else if (o == "--max-mem-file") c.max_mem_file = need();
        else if (o == "--state-dir") c.state_dir = need();
        else if (o == "--numa") c.numa = need();
        else if (o == "--numa-dicts") c.numa_dicts = need() == "on";
        else if (o == "--throttle") { std::string v = need(); if (v != "on" && v != "off") throw std::runtime_error("--throttle on|off"); c.throttle = v == "on"; }
        else if (o == "-v") c.verbose = true;
        else return usage();
    }
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    return Daemon(c).run();
} catch (const std::exception& e) {
    fprintf(stderr, "hyperfsd: %s\n", e.what());
    return 1;
}

// R-F32a: telemetria di accesso, costo storico a decadimento e decisione PLAIN/PACKED per inode.
// Solo logica: nessun accesso al disco e nessuna lettura dell'orologio (il tempo e' sempre un parametro), cosi' si prova
// con tempo simulato. Il demone la usa in simulazione ("ombra"): registra la decisione e la motivazione, non converte.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace hfs {
namespace cls {

constexpr double kHour = 3600.0, kDay = 86400.0;

// ---------------------------------------------------------------- componente a decadimento
// P_nuova = P_precedente * 2^(-tempo_trascorso / emivita) + costo_evento; si aggiorna solo quando serve.
// Salti dell'orologio: all'indietro il tempo trascorso e' 0, in avanti e' limitato a max_dt.
struct Decay {
    double v = 0;
    int64_t t = 0;                      // istante dell'ultimo aggiornamento (secondi); 0 = mai
    double half = kHour;                // emivita (secondi)
    static constexpr double max_dt = 400 * kDay;

    double at(int64_t now) const {
        if (!t) return v;
        double dt = std::clamp<double>(double(now - t), 0.0, max_dt);
        return v * std::exp2(-dt / half);
    }
    void add(int64_t now, double cost) {
        v = at(now) + cost;
        if (now > t || !t) t = now;
    }
    // Frequenza media (eventi, o unita' di costo, per ora) di un flusso regolare che porterebbe a regime a questo valore.
    double rate_per_hour(int64_t now) const { return at(now) * std::log(2.0) / (half / kHour); }
};

// ---------------------------------------------------------------- telemetria
enum class Op : uint8_t { Read, Write, Append, Overwrite, Fsync, Mmap, Count };
// Chi ha generato l'accesso: solo Demand e' il comportamento dell'applicazione; gli altri non contano come uso.
enum class Origin : uint8_t { Demand, Readahead, Backup, Scrub, Daemon, Count };

struct OpStat { uint64_t ops = 0, bytes = 0; };

// Istogramma delle distanze fra l'offset e la fine della precedente operazione dello stesso flusso e tipo:
// classe 0 = sequenziale (distanza 0), classe k >= 1 = distanza da 2^(k+10) a 2^(k+11)-1 byte (1 .. 2 KiB e oltre, log2).
constexpr int kDistClasses = 32;
struct DistHist {
    std::array<uint64_t, kDistClasses> n{};
    uint64_t total = 0;
    void add(uint64_t dist) {
        int k = 0;
        if (dist) { k = 1; for (uint64_t d = dist >> 10; d && k < kDistClasses - 1; d >>= 1) k++; }
        n[k]++; total++;
    }
    double seq_share() const { return total ? double(n[0]) / double(total) : 0; }
    // quota di salti lontani (>= 1 MiB)
    double far_share() const { uint64_t f = 0; for (int k = 11; k < kDistClasses; k++) f += n[k]; return total ? double(f) / double(total) : 0; }
};

// Telemetria di un inode. Il kernel o il demone alimentano record() con un identificativo di flusso (thread o
// descrittore): due scansioni lineari intercalate restano sequenziali. Limiti dichiarati: un mmap con pagina gia'
// residente non produce nessun evento osservabile; la lettura anticipata e' registrata a parte e non e' una lettura casuale.
struct Telemetry {
    std::array<std::array<OpStat, size_t(Origin::Count)>, size_t(Op::Count)> st{};
    uint64_t cache_miss = 0, decomp_ops = 0, decomp_bytes = 0, decomp_useful = 0, conversions = 0;
    std::array<DistHist, 2> hist{};     // 0 = letture, 1 = scritture (write/append/overwrite)
    struct Stream { uint32_t id; bool rd; uint64_t end; };
    std::vector<Stream> streams;        // al massimo kMaxStreams; il meno recente esce per primo
    static constexpr size_t kMaxStreams = 8;

    void record(Op op, Origin o, uint32_t stream, uint64_t off, uint64_t len) {
        auto& s = st[size_t(op)][size_t(o)];
        s.ops++; s.bytes += len;
        if (o != Origin::Demand || op == Op::Fsync || op == Op::Mmap) return;     // la forma dell'accesso e' solo della domanda
        bool rd = op == Op::Read;
        for (size_t i = 0; i < streams.size(); i++) {
            if (streams[i].id == stream && streams[i].rd == rd) {
                uint64_t e = streams[i].end;
                hist[rd ? 0 : 1].add(off > e ? off - e : e - off);
                streams.erase(streams.begin() + long(i));
                streams.push_back({stream, rd, off + len});
                return;
            }
        }
        if (streams.size() >= kMaxStreams) streams.erase(streams.begin());
        streams.push_back({stream, rd, off + len});   // il primo accesso di un flusso non ha un precedente: non entra nell'istogramma
    }
    uint64_t demand_ops(Op op) const { return st[size_t(op)][size_t(Origin::Demand)].ops; }
    // Quota dei byte decompressi che l'applicazione non ha usato.
    double amplification() const { return decomp_bytes ? double(decomp_bytes - std::min(decomp_useful, decomp_bytes)) / double(decomp_bytes) : 0; }
};

// Segnali della tabella di R-F32a e azione candidata (per ora solo registrata: le regioni arrivano con R-F32).
enum class Signal : uint8_t { None, RandomWriteFsync, RandomReadCached, RandomReadAmplified, SeqAppend, SeqReads, Dormant };
inline const char* signal_name(Signal g) {
    switch (g) {
    case Signal::RandomWriteFsync: return "scritture casuali con fsync: PLAIN per la zona";
    case Signal::RandomReadCached: return "letture casuali dalla cache: conservare PACKED";
    case Signal::RandomReadAmplified: return "letture casuali con amplificazione: frame piu' piccolo o ripristino della regione";
    case Signal::SeqAppend: return "append sequenziale: coda PLAIN, prefisso candidato PACKED";
    case Signal::SeqReads: return "letture lineari: provare L8 prima del ripristino";
    case Signal::Dormant: return "inattivo: rivalutare";
    default: return "-";
    }
}

inline Signal read_signal(const Telemetry& t, uint32_t min_ops = 32) {
    const DistHist &r = t.hist[0], &w = t.hist[1];
    if (w.total >= min_ops && t.demand_ops(Op::Fsync) >= min_ops / 4 && w.far_share() > 0.5) return Signal::RandomWriteFsync;
    if (w.total >= min_ops && t.demand_ops(Op::Append) * 2 > w.total && w.seq_share() > 0.8) return Signal::SeqAppend;
    if (r.total >= min_ops && r.seq_share() > 0.8) return Signal::SeqReads;
    if (r.total >= min_ops && r.far_share() > 0.5) return t.amplification() > 0.5 ? Signal::RandomReadAmplified : Signal::RandomReadCached;
    return Signal::None;
}

// ---------------------------------------------------------------- configurazione e stato
enum class Type : uint8_t { Plain, Database, VmImage, Mail, Executable, Incompressible };

struct Cfg {
    // emivite delle tre componenti
    double half_fast = 15 * 60, half_slow = 24 * kHour, half_init = 7 * kDay;
    // costi in millisecondi equivalenti: valori di partenza da calibrare con la misura (non sono risultati)
    double gib_hour_value = 2000.0;     // valore di un GiB liberato per un'ora (da calibrare)
    double io_ms_per_mib = 12.0;        // attesa per leggere un MiB fisico (HDD)
    double cpu_decode_ms_per_mib = 20.0;// CPU per decomprimere un MiB logico (misura R-F31: 5 s per 256 MiB)
    double conv_ms_per_mib = 70.0;      // costo di una conversione (CPU + scrittura), per MiB logico (misura R-F31: 24 s CPU per 394 MB)
    double restore_ms_per_mib = 70.0;   // costo del ripristino, per MiB logico
    double p99_limit_ms = 800.0;        // vincolo separato: un ripristino piu' lungo non si rischia se la probabilita' e' alta
    double p99_risk_cap = 0.10;
    double horizon_h = 168.0;           // orizzonte H
    double enter_margin = 30.0;         // si converte se V > enter_margin
    double leave_below = -30.0;         // si torna PLAIN se V < leave_below; in mezzo si conserva lo stato
    double ratio = 0.45;                // rapporto di compressione atteso (memorizzato/originale)
    double event_cost = 1.0;            // peso di una finestra con scritture nella componente rapida
    double prior_db = 40.0, prior_vm = 25.0;   // costo iniziale per tipo (una volta per identita' dell'inode)
    double premature_mult = 1.0;        // penalita' di una conversione annullata presto, in frazioni di (conversione + ripristino) del file
    double premature_window_h = 24.0;   // ripristino entro questa finestra dall'archiviazione = prematuro
    std::vector<double> backoff_h = {1, 4, 16, 64, 24 * 30};   // attesa dopo conversioni annullate; l'ultima e' il massimo
    double stable_factor = 2.0;         // periodo stabile = stable_factor * attesa corrente: poi l'attesa scende di un gradino
    double window_s = 60.0;             // gli eventi frequenti si aggregano per finestra
    double vm_inactive_days = 45.0;     // immagini VM inattive: finestra prima di valutarle (30-60 giorni, configurabile)
    double db_inactive_days = 14.0;
    double min_idle_h = 6.0;            // nessun tipo si archivia subito dopo l'ultimo accesso (in ambito client: ore, non secondi)
    uint64_t min_size = 1024;
};

enum class Act : uint8_t { None, Archive, Restore };
enum class Why : uint8_t { None, Excluded, Open, Uncertain, TooSmall, Waiting, Inactive, Value, BelowLeave, Hysteresis, P99, ActiveWrites };

inline const char* why_name(Why w) {
    switch (w) {
    case Why::Excluded: return "escluso"; case Why::Open: return "aperto in scrittura"; case Why::Uncertain: return "stato incerto";
    case Why::TooSmall: return "troppo piccolo"; case Why::Waiting: return "attesa dopo annullamento"; case Why::Inactive: return "finestra di inattivita'";
    case Why::Value: return "valore sopra l'ingresso"; case Why::BelowLeave: return "valore sotto la soglia di ritorno"; case Why::Hysteresis: return "fascia intermedia";
    case Why::P99: return "vincolo P99"; case Why::ActiveWrites: return "scritture in corso"; default: return "-";
    }
}

// V = valore_spazio + risparmio_letture - costo_conversione - p * costo_ripristino - penalita'
inline double value(double saved, double conv, double p_mod, double restore, double penalty) { return saved - conv - p_mod * restore - penalty; }

struct Decision {
    Act act = Act::None;
    Why why = Why::None;
    double V = 0, p_mod = 0, cost_conv = 0, cost_restore = 0, saved_ms = 0;
};

// Una decisione presa, per il confronto fra previsto e consuntivo.
struct Logged { int64_t t; uint64_t ino; Act act; Why why; double V, p_mod, predicted; double actual = NAN; };

struct Inode {
    uint64_t ino = 0, gen = 0;          // identita' stabile: un inode riusato ha una generazione diversa
    Type type = Type::Plain;
    uint64_t size = 0;
    bool archived = false;
    bool excluded = false;              // esclusione esplicita dell'amministratore
    int open_write = -1;                // -1 = non osservabile, 0 = nessun descrittore/mapping scrivibile, >0 = si
    int64_t last_access = 0, last_write = 0, archived_at = 0, last_cancel = 0, wait_until = 0;
    bool init_done = false;             // costo iniziale gia' assegnato (una volta per identita')
    uint32_t backoff_idx = 0;
    Decay fast, slow, init, reads;      // reads: byte letti dalla domanda
    int64_t win_start = 0; uint32_t win_writes = 0;
    Telemetry tel;
    std::vector<uint32_t> cancel_regions;   // regioni distinte con conversioni annullate (R-F32: oggi si passa -1)
};

// ---------------------------------------------------------------- classificatore
class Classifier {
public:
    Cfg cfg;
    std::vector<Logged> log;

    // Identita' dell'inode: se la generazione cambia lo stato ricomincia (inode riusato); altrimenti non si ricarica nulla.
    void identify(Inode& s, uint64_t ino, uint64_t gen, Type type, uint64_t size, int64_t now) const {
        if (s.init_done && s.ino == ino && s.gen == gen) { s.size = size; s.type = type; return; }
        s = Inode{};
        s.ino = ino; s.gen = gen; s.type = type; s.size = size;
        init_halves(s);
        double prior = type == Type::Database ? cfg.prior_db : type == Type::VmImage ? cfg.prior_vm : 0.0;
        if (prior > 0) s.init.add(now, prior);
        s.last_access = s.last_write = now;
        s.init_done = true;
    }

    // Una scrittura. Gli eventi dentro la stessa finestra si aggregano; una con fsync pesa doppio.
    void on_write(Inode& s, int64_t now, bool fsync = false) const {
        s.last_write = s.last_access = now;
        if (now - s.win_start >= int64_t(cfg.window_s)) { flush(s, now); s.win_start = now; }
        s.win_writes += fsync ? 2 : 1;
    }
    void on_read(Inode& s, int64_t now, uint64_t bytes) const {
        s.last_access = now;
        s.reads.add(now, double(bytes));
    }

    // Annulla una conversione: ripristino dopo l'archiviazione. `region` = regione toccata, -1 = non nota.
    void on_cancel(Inode& s, int64_t now, int region = -1) const {
        bool premature = s.archived_at && double(now - s.archived_at) < cfg.premature_window_h * kHour;
        s.archived = false;
        s.last_cancel = now;
        if (!premature) return;
        double w = 1.0;
        if (region >= 0) {              // un fallimento locale pesa soprattutto sulla regione; sull'inode solo se e' distribuito
            if (std::find(s.cancel_regions.begin(), s.cancel_regions.end(), uint32_t(region)) == s.cancel_regions.end()) s.cancel_regions.push_back(uint32_t(region));
            w = s.cancel_regions.size() >= 3 ? 1.0 : 0.25;
        }
        s.slow.add(now, cfg.premature_mult * w * (double(s.size) / (1024.0 * 1024.0)) * (cfg.conv_ms_per_mib + cfg.restore_ms_per_mib));
        if (w >= 1.0) {
            // backoff_idx = conversioni annullate di seguito (0 = nessuna); l'attesa e' il gradino corrispondente della scala
            if (s.backoff_idx < cfg.backoff_h.size()) s.backoff_idx++;
            s.wait_until = now + int64_t(cfg.backoff_h[s.backoff_idx - 1] * kHour);
        }
    }

    Decision evaluate(Inode& s, int64_t now) {
        flush(s, now);                    // le scritture della finestra aperta contano gia' nella valutazione
        step_down_backoff(s, now);
        Decision d;
        const double mib = double(s.size) / (1024.0 * 1024.0), gib = mib / 1024.0, hrs = cfg.horizon_h;
        double rate = s.fast.rate_per_hour(now) + s.init.rate_per_hour(now);      // modifiche attese per ora
        d.p_mod = 1.0 - std::exp(-rate * hrs);                                    // Poisson: almeno una modifica
        double rd_mib = s.reads.rate_per_hour(now) * hrs / (1024.0 * 1024.0);     // MiB letti attesi nell'orizzonte
        d.saved_ms = gib * (1.0 - cfg.ratio) * hrs * cfg.gib_hour_value + rd_mib * (1.0 - cfg.ratio) * cfg.io_ms_per_mib - rd_mib * cfg.cpu_decode_ms_per_mib;
        d.cost_conv = mib * cfg.conv_ms_per_mib;
        d.cost_restore = mib * cfg.restore_ms_per_mib;
        if (s.type == Type::Incompressible) d.saved_ms = 0;                       // lo decide la dedup, non questo modello
        d.V = value(d.saved_ms, d.cost_conv, d.p_mod, d.cost_restore, s.slow.at(now));

        if (s.archived) {
            if (s.open_write > 0 || (s.fast.at(now) >= 2.0 && now - s.last_write < int64_t(kHour))) { d.act = Act::Restore; d.why = Why::ActiveWrites; }
            else if (d.V < cfg.leave_below) { d.act = Act::Restore; d.why = Why::BelowLeave; }
            else d.why = Why::Hysteresis;
            if (d.act == Act::Restore) log.push_back({now, s.ino, d.act, d.why, d.V, d.p_mod, d.cost_restore});
            return d;
        }
        if (s.excluded) { d.why = Why::Excluded; return d; }
        if (s.size < cfg.min_size) { d.why = Why::TooSmall; return d; }
        if (s.open_write > 0) { d.why = Why::Open; return d; }
        if ((s.type == Type::Database || s.type == Type::VmImage) && s.open_write < 0) { d.why = Why::Uncertain; return d; }
        if (now < s.wait_until) { d.why = Why::Waiting; return d; }
        double idle_days = double(now - std::max(s.last_access, s.last_write)) / kDay;
        double need = std::max(cfg.min_idle_h / 24.0, s.type == Type::VmImage ? cfg.vm_inactive_days : s.type == Type::Database ? cfg.db_inactive_days : 0.0);
        if (idle_days < need) { d.why = Why::Inactive; return d; }
        if (d.cost_restore > cfg.p99_limit_ms && d.p_mod > cfg.p99_risk_cap) { d.why = Why::P99; return d; }
        if (d.V > cfg.enter_margin) {
            d.act = Act::Archive; d.why = Why::Value;
            log.push_back({now, s.ino, d.act, d.why, d.V, d.p_mod, d.cost_conv});
            s.archived = true; s.archived_at = now;
        } else d.why = d.V < cfg.leave_below ? Why::BelowLeave : Why::Hysteresis;
        return d;
    }

    // Consuntivo dell'ultima decisione aperta di un inode: costo realmente sostenuto, in ms equivalenti.
    void settle(uint64_t ino, double actual) {
        for (auto it = log.rbegin(); it != log.rend(); ++it)
            if (it->ino == ino && std::isnan(it->actual)) { it->actual = actual; return; }
    }

    // Stato persistente: una riga per inode; il decadimento riprende dal tempo dell'ultimo aggiornamento.
    static std::string save(const Inode& s) {
        char b[640];
        std::snprintf(b, sizeof b, "%llu %llu %d %llu %d %lld %lld %lld %lld %lld %u %d %.9g %lld %.9g %lld %.9g %lld %.9g %lld",
                      (unsigned long long)s.ino, (unsigned long long)s.gen, int(s.type), (unsigned long long)s.size, s.archived ? 1 : 0,
                      (long long)s.last_access, (long long)s.last_write, (long long)s.archived_at, (long long)s.last_cancel, (long long)s.wait_until,
                      s.backoff_idx, s.init_done ? 1 : 0, s.fast.v, (long long)s.fast.t, s.slow.v, (long long)s.slow.t, s.init.v, (long long)s.init.t,
                      s.reads.v, (long long)s.reads.t);
        return b;
    }
    bool load(Inode& s, const std::string& line) const {
        unsigned long long ino, gen, size; int type, arch, init; long long la, lw, aa, lc, wu, ft, st, it, rt; unsigned bi; double fv, sv, iv, rv;
        if (std::sscanf(line.c_str(), "%llu %llu %d %llu %d %lld %lld %lld %lld %lld %u %d %lf %lld %lf %lld %lf %lld %lf %lld", &ino, &gen, &type, &size, &arch,
                        &la, &lw, &aa, &lc, &wu, &bi, &init, &fv, &ft, &sv, &st, &iv, &it, &rv, &rt) != 20) return false;
        s = Inode{};
        s.ino = ino; s.gen = gen; s.type = Type(type); s.size = size; s.archived = arch != 0; s.last_access = la; s.last_write = lw;
        s.archived_at = aa; s.last_cancel = lc; s.wait_until = wu; s.backoff_idx = bi; s.init_done = init != 0;
        init_halves(s);
        s.fast.v = fv; s.fast.t = ft; s.slow.v = sv; s.slow.t = st; s.init.v = iv; s.init.t = it; s.reads.v = rv; s.reads.t = rt;
        return true;
    }

private:
    void init_halves(Inode& s) const { s.fast.half = cfg.half_fast; s.slow.half = cfg.half_slow; s.init.half = cfg.half_init; s.reads.half = cfg.half_slow; }
    void flush(Inode& s, int64_t now) const {
        if (s.win_writes) s.fast.add(now, cfg.event_cost * std::min<double>(s.win_writes, 10.0));   // una finestra pesa al massimo 10 eventi
        s.win_writes = 0;
    }
    // Un gradino in meno solo con una prova: la conversione e' sopravvissuta oltre la finestra di prematurita' senza essere annullata.
    void step_down_backoff(Inode& s, int64_t now) const {
        if (!s.backoff_idx || !s.archived) return;
        double held = double(now - std::max(s.archived_at, s.last_cancel));
        if (held >= std::max(cfg.stable_factor * cfg.backoff_h[s.backoff_idx - 1], cfg.premature_window_h) * kHour) {
            s.backoff_idx--; s.last_cancel = now; s.cancel_regions.clear();
        }
    }
};

} // namespace cls
} // namespace hfs

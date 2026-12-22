// R-F32a: prove a tempo simulato del classificatore (user/daemon/classifier.hpp). Nessun disco, nessun orologio.
#include "../../user/daemon/classifier.hpp"
#include <cstdio>
#include <cstdlib>
using namespace hfs::cls;

static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FALLITO %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static const uint64_t MiB = 1024 * 1024;
static const int64_t H = 3600, D = 86400;

static void apply(Classifier& c, Inode& s, const Decision& d, int64_t now) {
    if (d.act == Act::Restore) c.on_cancel(s, now);
}

// Esempio del documento: 150 - 40 - p*200 - 20 con p = 0,8 e 0,1.
static void test_formula() {
    CHECK(std::fabs(value(150, 40, 0.8, 200, 20) - (-70)) < 1e-9);
    CHECK(std::fabs(value(150, 40, 0.1, 200, 20) - 70) < 1e-9);
    Decay d; d.half = 3600; d.add(1000, 8);
    CHECK(std::fabs(d.at(1000 + 3600) - 4) < 1e-9);                 // dopo un'emivita dimezza
    CHECK(std::fabs(d.at(500) - 8) < 1e-9);                         // orologio all'indietro: nessun decadimento ne' crescita
    CHECK(d.at(1000 + 10000 * D) < 1e-100);                         // salto in avanti limitato ma finito
}

// File comune inattivo: si archivia; un file con scritture frequenti no.
static void test_plain_basic() {
    Classifier c; Inode a, b;
    int64_t t = 1000 * D;
    c.identify(a, 1, 1, Type::Plain, 100 * MiB, t);
    c.identify(b, 2, 1, Type::Plain, 100 * MiB, t);
    int arch_a = 0, arch_b = 0;
    for (int i = 0; i < 24 * 6; i++, t += 600) {                    // un giorno a passi di 10 minuti
        c.on_write(b, t, true);
        if (c.evaluate(a, t).act == Act::Archive) arch_a++;
        if (c.evaluate(b, t).act == Act::Archive) arch_b++;
    }
    CHECK(arch_a == 1);
    CHECK(arch_b == 0);
}

// Database attivo: aperto in scrittura, fsync continui: mai archiviato. Chiuso per 90 giorni: archiviato dopo la finestra.
static void test_database() {
    Classifier c; Inode a, b;
    int64_t t = 1000 * D, t0 = t;
    c.identify(a, 1, 1, Type::Database, 500 * MiB, t);
    c.identify(b, 2, 1, Type::Database, 500 * MiB, t);
    a.open_write = 1; b.open_write = 0;
    int64_t when = 0; int arch_a = 0;
    for (int i = 0; i < 90 * 24; i++, t += H) {
        c.on_write(a, t, true);
        if (c.evaluate(a, t).act == Act::Archive) arch_a++;
        if (!when && c.evaluate(b, t).act == Act::Archive) when = t;
    }
    CHECK(arch_a == 0);
    CHECK(when != 0);
    CHECK(when - t0 >= int64_t(c.cfg.db_inactive_days * D));       // non prima della finestra di inattivita'
    CHECK(when - t0 < 70 * D);                      // il costo iniziale del tipo (7 giorni di emivita) deve prima decadere
    // stato non osservabile: incerto, nessuna azione
    Inode u; c.identify(u, 3, 1, Type::Database, 500 * MiB, t); u.open_write = -1;
    CHECK(c.evaluate(u, t + 90 * D).why == Why::Uncertain);
}

// VM: aperta ma inattiva (mapping scrivibile) resta PLAIN; spenta si archivia dopo la finestra di 45 giorni; una
// riaccensione la riporta PLAIN e la nuova archiviazione aspetta; riaccensioni giornaliere non oscillano.
static void test_vm() {
    Classifier c; Inode open_idle, off, once, daily;
    int64_t t = 2000 * D, t0 = t;
    c.identify(open_idle, 1, 1, Type::VmImage, 8192 * MiB, t); open_idle.open_write = 1;
    c.identify(off, 2, 1, Type::VmImage, 8192 * MiB, t); off.open_write = 0;
    c.identify(once, 3, 1, Type::VmImage, 8192 * MiB, t); once.open_write = 0;
    c.identify(daily, 4, 1, Type::VmImage, 8192 * MiB, t); daily.open_write = 0;
    int conv_daily = 0, restores_once = 0, arch_once = 0, arch_open = 0;
    int64_t first_off = 0;
    for (int day = 0; day < 200; day++, t += D) {
        // riaccensione singola al giorno 70: scrive per un'ora
        if (day == 70) { once.open_write = 1; for (int m = 0; m < 60; m++) c.on_write(once, t + m * 60, m % 10 == 0); }
        if (day == 71) once.open_write = 0;
        // riaccensione giornaliera dal giorno 60 in poi: un'ora di scritture ogni giorno
        if (day >= 60) { daily.open_write = 1; for (int m = 0; m < 60; m++) c.on_write(daily, t + m * 60, m % 10 == 0); }
        for (int step = 0; step < 4; step++) {
            int64_t now = t + step * 6 * H;
            if (day >= 60 && step == 1) daily.open_write = 0;
            if (c.evaluate(open_idle, now).act == Act::Archive) arch_open++;
            auto d1 = c.evaluate(off, now); if (d1.act == Act::Archive && !first_off) first_off = now;
            auto d2 = c.evaluate(once, now); if (d2.act == Act::Archive) arch_once++; if (d2.act == Act::Restore) { restores_once++; apply(c, once, d2, now); }
            auto d3 = c.evaluate(daily, now); if (d3.act == Act::Archive) conv_daily++; if (d3.act == Act::Restore) apply(c, daily, d3, now);
        }
    }
    CHECK(arch_open == 0);
    CHECK(first_off - t0 >= int64_t(45 * D));
    CHECK(first_off - t0 < 70 * D);
    CHECK(arch_once == 2);                         // archiviata (~giorno 45), riaccesa al 70, archiviata di nuovo dopo un'altra finestra
    CHECK(restores_once == 1);
    CHECK(conv_daily <= 1);                        // mai archiviata dopo il giorno 60: scritture quotidiane
    // dopo il ripristino della riaccensione singola la nuova archiviazione non e' immediata: attesa >= 1 ora e finestra di inattivita'
    CHECK(once.archived_at - t0 >= (70 + 45) * D);   // la nuova archiviazione aspetta una finestra intera dalla riaccensione
}

// Nessuna oscillazione: carico alternato (3 giorni attivo, 3 inattivo) su un file normale: le conversioni crescono poco
// e l'attesa sale lungo la scala.
static void test_oscillation() {
    Classifier c; Inode s;
    int64_t t = 3000 * D;
    c.identify(s, 1, 1, Type::Plain, 200 * MiB, t);
    int arch = 0, rest = 0;
    for (int h = 0; h < 24 * 60; h++, t += H) {
        bool active = (h / 72) % 2 == 0;
        if (active) for (int m = 0; m < 10; m++) c.on_write(s, t + m * 120, true);
        auto d = c.evaluate(s, t);
        if (d.act == Act::Archive) arch++;
        if (d.act == Act::Restore) { rest++; apply(c, s, d, t); }
    }
    CHECK(arch <= 12);                              // 60 giorni, 10 fasi di 3 giorni: al piu' una conversione per fase inattiva
    CHECK(arch - rest <= 1);
    // ciclo corto (8 ore attivo, 8 inattivo): ogni archiviazione e' annullata presto, l'attesa cresce e le conversioni si fermano
    Inode f; c.identify(f, 2, 1, Type::Plain, 200 * MiB, t);
    int arch2 = 0;
    for (int h = 0; h < 24 * 60; h++, t += H) {
        if ((h / 8) % 2 == 0) for (int m = 0; m < 10; m++) c.on_write(f, t + m * 120, true);
        auto d = c.evaluate(f, t);
        if (d.act == Act::Archive) arch2++;
        if (d.act == Act::Restore) apply(c, f, d, t);
    }
    CHECK(arch2 <= 8);                              // 60 giorni, 90 fasi: senza attesa sarebbero decine
    CHECK(f.backoff_idx >= 1);                      // le conversioni annullate presto allungano l'attesa
}

// Due lettori sequenziali intercalati: per flusso restano sequenziali; con un solo flusso sembrerebbero casuali.
static void test_streams() {
    Telemetry multi, single;
    uint64_t a = 0, b = 500 * MiB;
    for (int i = 0; i < 200; i++) {
        multi.record(Op::Read, Origin::Demand, 1, a, 65536); a += 65536;
        multi.record(Op::Read, Origin::Demand, 2, b, 65536); b += 65536;
    }
    a = 0; b = 500 * MiB;
    for (int i = 0; i < 200; i++) {
        single.record(Op::Read, Origin::Demand, 1, a, 65536); a += 65536;
        single.record(Op::Read, Origin::Demand, 1, b, 65536); b += 65536;
    }
    CHECK(multi.hist[0].seq_share() > 0.95);
    CHECK(single.hist[0].far_share() > 0.95);
    CHECK(read_signal(multi) == Signal::SeqReads);
    CHECK(read_signal(single) == Signal::RandomReadCached);
    // la lettura anticipata non entra nell'istogramma
    Telemetry ra;
    for (int i = 0; i < 100; i++) ra.record(Op::Read, Origin::Readahead, 1, uint64_t(i) * 7919 * 4096, 4096);
    CHECK(ra.hist[0].total == 0 && ra.st[size_t(Op::Read)][size_t(Origin::Readahead)].ops == 100);
}

// Scritture concentrate sull'1% del file con fsync: segnale di scrittura casuale; append sequenziale: coda PLAIN.
static void test_write_patterns() {
    Telemetry w, ap;
    uint64_t span = 100 * MiB, x = 12345;
    for (int i = 0; i < 400; i++) {
        x = x * 6364136223846793005ull + 1442695040888963407ull;
        w.record(Op::Overwrite, Origin::Demand, 1, (x >> 20) % span & ~4095ull, 4096);
        if (i % 4 == 0) w.record(Op::Fsync, Origin::Demand, 1, 0, 0);
    }
    CHECK(read_signal(w) == Signal::RandomWriteFsync);
    uint64_t off = 0;
    for (int i = 0; i < 200; i++) { ap.record(Op::Append, Origin::Demand, 1, off, 8192); off += 8192; }
    CHECK(read_signal(ap) == Signal::SeqAppend);
    Telemetry amp; amp.decomp_bytes = 1000; amp.decomp_useful = 100;
    uint64_t y = 7;
    for (int i = 0; i < 100; i++) { y = y * 6364136223846793005ull + 1; amp.record(Op::Read, Origin::Demand, 1, (y >> 24) % (4096 * MiB) & ~4095ull, 4096); }
    CHECK(read_signal(amp) == Signal::RandomReadAmplified);
}

// Decadimento dopo il riavvio: salvare, ricaricare e valutare dopo molto tempo da' lo stesso risultato; il costo iniziale
// non si ricarica; un inode riusato (altra generazione) riparte.
static void test_restart() {
    Classifier c; Inode s, r;
    int64_t t = 4000 * D;
    c.identify(s, 7, 1, Type::Database, 300 * MiB, t);
    s.open_write = 0;
    for (int i = 0; i < 30; i++) c.on_write(s, t + i * 120, true);
    c.evaluate(s, t + 4000);
    std::string line = Classifier::save(s);
    CHECK(c.load(r, line));
    r.open_write = 0;
    double init_before = r.init.v;
    c.identify(r, 7, 1, Type::Database, 300 * MiB, t + 10 * D);       // stessa identita': nessun nuovo costo iniziale
    CHECK(std::fabs(r.init.v - init_before) < 1e-12);
    Decision d1 = c.evaluate(s, t + 20 * D), d2 = c.evaluate(r, t + 20 * D);
    CHECK(std::fabs(d1.p_mod - d2.p_mod) < 1e-9);
    CHECK(std::fabs(d1.V - d2.V) < 1e-6);
    CHECK(d1.act == d2.act);
    c.identify(r, 7, 2, Type::Plain, 1 * MiB, t + 30 * D);            // inode riusato
    CHECK(r.init.v == 0 && r.gen == 2 && r.backoff_idx == 0);
    // la frequenza decade con il tempo: dopo 30 giorni il rischio e' molto minore
    CHECK(d1.p_mod < c.evaluate(s, t + 4000).p_mod);
    CHECK(c.evaluate(s, t + 200 * D).p_mod < 0.2);
}

// Esclusioni, file troppo piccoli, vincolo P99.
static void test_exclusions() {
    Classifier c; Inode a, b, big;
    int64_t t = 5000 * D;
    c.identify(a, 1, 1, Type::Plain, 100 * MiB, t); a.excluded = true;
    c.identify(b, 2, 1, Type::Plain, 512, t);
    for (int d = 0; d < 400; d++) {
        CHECK(c.evaluate(a, t + d * D).act == Act::None);
        CHECK(c.evaluate(b, t + d * D).act == Act::None);
    }
    CHECK(c.evaluate(a, t + 400 * D).why == Why::Excluded);
    // file enorme con rischio non trascurabile: il ripristino supererebbe il P99
    c.identify(big, 3, 1, Type::Database, 40960 * MiB, t); big.open_write = 0;
    Decision d = c.evaluate(big, t + 15 * D);                         // chiuso da 15 giorni ma con il costo iniziale del tipo ancora alto
    CHECK(d.act == Act::None && d.why == Why::P99);
}

// Backoff: scala 1, 4, 16, 64 ore e tetto a 30 giorni; scende dopo un periodo stabile.
static void test_backoff() {
    Classifier c; Inode s;
    int64_t t = 6000 * D;
    c.identify(s, 1, 1, Type::Plain, 100 * MiB, t);
    double waits[8]; int n = 0;
    for (int k = 0; k < 7; k++) {
        t = (k ? s.wait_until : t) + 10 * D;                         // l'attesa e' scaduta e la penalita' (emivita 24 h) e' decaduta
        Decision d = c.evaluate(s, t);
        CHECK(d.act == Act::Archive);
        t += 2 * H;                                                  // ripristino prematuro (< 24 h)
        c.on_cancel(s, t);
        waits[n++] = double(s.wait_until - t) / H;
    }
    CHECK(std::fabs(waits[0] - 1) < 0.01 && std::fabs(waits[1] - 4) < 0.01 && std::fabs(waits[2] - 16) < 0.01 && std::fabs(waits[3] - 64) < 0.01);
    CHECK(std::fabs(waits[4] - 720) < 0.01 && std::fabs(waits[6] - 720) < 0.01);   // tetto 30 giorni
    uint32_t top = s.backoff_idx;
    t += 4 * 720 * H;
    CHECK(c.evaluate(s, t).act == Act::Archive);                     // l'attesa e' scaduta
    c.evaluate(s, t + 61 * D);                                      // la conversione e' sopravvissuta oltre la finestra
    CHECK(s.backoff_idx < top);
}

// Un fallimento locale pesa sulla regione, uno distribuito sull'inode.
static void test_regions() {
    Classifier c; Inode s;
    int64_t t = 7000 * D;
    c.identify(s, 1, 1, Type::Plain, 100 * MiB, t);
    for (int i = 0; i < 2; i++) { c.evaluate(s, t); t += H; c.on_cancel(s, t, 5); }       // sempre la stessa regione
    CHECK(s.backoff_idx == 0);
    double pen_local = s.slow.at(t);
    for (uint32_t r = 6; r < 9; r++) { s.archived = true; s.archived_at = t - H; c.on_cancel(s, t, int(r)); }
    CHECK(s.backoff_idx >= 1);                                       // diffuso: l'attesa dell'inode cresce
    CHECK(s.slow.at(t) > pen_local);
}

int main() {
    test_formula(); test_plain_basic(); test_database(); test_vm(); test_oscillation(); test_streams();
    test_write_patterns(); test_restart(); test_exclusions(); test_backoff(); test_regions();
    std::printf(fails ? "CLASSIFIER_FALLITO %d\n" : "CLASSIFIER_OK\n", fails);
    return fails != 0;
}

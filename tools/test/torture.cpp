// Carico di stress deterministico con modello esterno (R-F31). Ogni operazione aggiorna un modello in memoria con cio'
// che le chiamate di sistema hanno DAVVERO accettato; il file system deve restare uguale al modello. A ogni fine epoca
// si fa syncfs: da li' in poi quello stato e' garantito durevole. Il protocollo stampato permette all'host di ricostruire
// cosa deve esserci dopo un crash in qualunque punto:
//   E k                inizia l'epoca k
//   T nome             il file e' toccato nell'epoca in corso (stampato PRIMA di modificarlo)
//   F nome dim crc adl stato di un file al punto durevole che segue
//   M k                punto durevole k (con --mark anche nel log delle scritture)
//   S snap k / U snap k   snapshot creato dopo il punto k / eliminato nell'epoca dopo il punto k
// uso: hfs-torture <mnt> --seed N --epochs N|--seconds N --fill PCT [--ops N] [--mark] [--quiet] [--check-only <file-stato>]
#include <dirent.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

static std::string g_mnt, g_ctl = "/hyperfs-ctl";
static std::mt19937_64 g_rng;
static bool g_quiet = false;
static uint64_t g_nospace = 0, g_ops = 0, g_sigbus = 0;

[[noreturn]] static void fail(const char* fmt, ...) {
    va_list a; va_start(a, fmt); printf("FALLITO: "); vprintf(fmt, a); putchar('\n'); va_end(a); fflush(stdout); exit(1);
}
static uint64_t rnd(uint64_t n) { return g_rng() % n; }
static std::string full(const std::string& n) { return g_mnt + "/" + n; }
static bool nospace(int e) { return e == ENOSPC || e == EDQUOT; }

static uint32_t crc32_of(const std::string& s) {
    static uint32_t t[256];
    if (!t[1]) for (uint32_t i = 0; i < 256; i++) { uint32_t c = i; for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1; t[i] = c; }
    uint32_t c = ~0u;
    for (unsigned char b : s) c = t[(c ^ b) & 255] ^ (c >> 8);
    return ~c;
}
static uint32_t adler_of(const std::string& s) {
    uint32_t a = 1, b = 0;
    for (unsigned char x : s) { a = (a + x) % 65521; b = (b + a) % 65521; }
    return b << 16 | a;
}

struct Sig { uint64_t size; uint32_t crc, adl; };
static Sig sig_of(const std::string& s) { return {s.size(), crc32_of(s), adler_of(s)}; }

static std::map<std::string, std::string> g_model;          // nome -> contenuto atteso
static std::set<std::string> g_touched;
static std::map<std::string, std::map<std::string, Sig>> g_snaps;

// ultime operazioni su ogni file, stampate solo se qualcosa non torna
static std::map<std::string, std::vector<std::string>> g_hist;
static uint64_t g_epoch = 0;
static void note(const std::string& n, const char* fmt, ...) {
    char b[200]; va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
    auto& h = g_hist[n];
    h.push_back("epoca " + std::to_string(g_epoch) + " op " + std::to_string(g_ops) + ": " + b);
    if (h.size() > 25) h.erase(h.begin());
}
static void history(const std::string& n, const std::string& got) {
    const std::string& m = g_model[n];
    size_t a = 0; while (a < std::min(got.size(), m.size()) && got[a] == m[a]) a++;
    size_t diff = 0; for (size_t i = a; i < std::min(got.size(), m.size()); i++) diff += got[i] != m[i];
    printf("STORIA %s: primo byte diverso %zu, byte diversi %zu\n", n.c_str(), a, diff);
    for (auto& l : g_hist[n]) printf("STORIA   %s\n", l.c_str());
}

static void touch(const std::string& n) { if (g_touched.insert(n).second && !g_quiet) printf("T %s\n", n.c_str()); }

// dati: meta' comprimibili (testo ripetuto con poche varianti, per la dedup), meta' casuali
static std::string data(size_t len) {
    std::string d(len, 0);
    if (rnd(2)) {
        std::mt19937_64 g(rnd(8));              // poche famiglie: blocchi identici fra file
        static const char* w[] = {"From: utente", "Subject: prova", "messaggio ", "allegato base64 ", "riga di registro ", "\n"};
        size_t i = 0;
        while (i < len) { const char* s = w[g() % 6]; while (*s && i < len) d[i++] = *s++; if (g() % 7 == 0 && i < len) d[i++] = char('0' + g() % 10); }
    } else for (size_t i = 0; i < len; i += 8) { uint64_t v = g_rng(); memcpy(&d[i], &v, std::min<size_t>(8, len - i)); }
    return d;
}
static size_t rand_len() { return rnd(10) == 0 ? 64 * 1024 + rnd(1024 * 1024) : rnd(2) ? rnd(3000) : rnd(96 * 1024); }

// Un'operazione che fallisce non deve cambiare nulla: si controlla subito, con il nome dell'operazione.
static void unchanged(const std::string& n, const char* what, int err) {
    const auto it = g_model.find(n);
    struct stat sb;
    const bool there = !lstat(full(n).c_str(), &sb);
    if (there != (it != g_model.end())) fail("%s fallita (%s) ma %s %s", what, strerror(err), n.c_str(), there ? "esiste" : "non esiste piu'");
    if (!there) return;
    int fd = open(full(n).c_str(), O_RDONLY);
    if (fd < 0) fail("open %s: %s", n.c_str(), strerror(errno));
    std::string s; char b[65536]; ssize_t r;
    while ((r = read(fd, b, sizeof b)) > 0) s.append(b, (size_t)r);
    close(fd);
    if (r < 0 || s != it->second) { history(n, s); fail("%s fallita (%s) ma ha cambiato %s: %zu byte, attesi %zu", what, strerror(err), n.c_str(), s.size(), it->second.size()); }
}

// scrive e riporta nel modello esattamente i byte accettati
static void write_at(const std::string& n, int fd, size_t off, const std::string& d) {
    size_t done = 0;
    int err = 0;
    while (done < d.size()) {
        ssize_t w = pwrite(fd, d.data() + done, d.size() - done, (off_t)(off + done));
        if (w < 0) { err = errno; if (nospace(errno)) { g_nospace++; break; } fail("pwrite %s: %s", n.c_str(), strerror(errno)); }
        if (!w) break;
        done += (size_t)w;
    }
    note(n, "write off=%zu chiesti=%zu accettati=%zu errno=%d", off, d.size(), done, err);
    if (!done) { if (err) unchanged(n, "scrittura", err); return; }
    std::string& m = g_model[n];
    if (m.size() < off + done) m.resize(off + done, 0);
    memcpy(&m[off], d.data(), done);
    if (err) unchanged(n, "scrittura parziale", err);
}

static std::string rand_name() { return "d" + std::to_string(rnd(3)) + "/f" + std::to_string(rnd(30)); }
static std::string existing() {
    if (g_model.empty()) return "";
    auto it = g_model.begin(); std::advance(it, rnd(g_model.size())); return it->first;
}

static int run_ctl(const std::vector<std::string>& args) {
    pid_t p = fork();
    if (p == 0) {
        std::vector<char*> v{(char*)g_ctl.c_str(), (char*)g_mnt.c_str()};
        for (auto& a : args) v.push_back((char*)a.c_str());
        v.push_back(nullptr);
        int n = open("/dev/null", O_WRONLY); dup2(n, 1); dup2(n, 2);
        execv(v[0], v.data()); _exit(127);
    }
    int st = 0; waitpid(p, &st, 0);
    if (!WIFEXITED(st)) fail("hyperfs-ctl %s terminato da un segnale", args[0].c_str());
    if (WEXITSTATUS(st) == 127) fail("hyperfs-ctl non eseguibile");
    return WEXITSTATUS(st);
}

static sigjmp_buf g_bus;
static void on_bus(int) { siglongjmp(g_bus, 1); }

static void mmap_write(const std::string& n) {
    std::string& m = g_model[n];
    if (m.empty()) return;
    int fd = open(full(n).c_str(), O_RDWR);
    if (fd < 0) fail("open %s: %s", n.c_str(), strerror(errno));
    void* p = mmap(nullptr, m.size(), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) fail("mmap %s: %s", n.c_str(), strerror(errno));
    for (int k = 0; k < 3; k++) {
        const size_t off = rnd(m.size()), len = std::min<size_t>(1 + rnd(9000), m.size() - off);
        const std::string d = data(len);
        // una pagina alla volta: SIGBUS (volume pieno) deve lasciare la pagina com'era
        for (size_t o = off; o < off + len;) {
            const size_t l = std::min<size_t>(4096 - o % 4096, off + len - o);
            if (sigsetjmp(g_bus, 1) == 0) { memcpy((char*)p + o, d.data() + (o - off), l); memcpy(&m[o], d.data() + (o - off), l); }
            else g_sigbus++;
            o += l;
        }
    }
    if (msync(p, m.size(), MS_SYNC)) fail("msync %s: %s (dati accettati e non salvati)", n.c_str(), strerror(errno));
    munmap(p, m.size()); close(fd);
}

static void one_op() {
    g_ops++;
    const unsigned op = (unsigned)rnd(100);
    std::string n = op < 25 ? rand_name() : existing();
    if (n.empty()) return;
    if (op < 25 || op >= 95) {                       // crea o riscrive per intero
        if (op >= 95) n = rand_name();
        touch(n);
        int fd = open(full(n).c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) { if (nospace(errno)) { g_nospace++; unchanged(n, "open(O_CREAT|O_TRUNC)", errno); return; } fail("creazione di %s: %s", n.c_str(), strerror(errno)); }
        if (rnd(8) == 0) { if (fchown(fd, 4242, 4242) && !nospace(errno)) fail("chown: %s", strerror(errno)); }
        g_model[n].clear();
        note(n, "creato/troncato");
        write_at(n, fd, 0, data(rand_len()));
        if (close(fd)) fail("close %s: %s", n.c_str(), strerror(errno));
    } else if (op < 45) {                            // append o scrittura in un punto a caso
        touch(n);
        int fd = open(full(n).c_str(), O_WRONLY);
        if (fd < 0) fail("open %s: %s", n.c_str(), strerror(errno));
        const size_t size = g_model[n].size();
        write_at(n, fd, op < 33 ? size : rnd(size + 5000), data(1 + rnd(20000)));
        if (rnd(3) == 0 && (note(n, "fsync"), fsync(fd))) fail("fsync %s: %s", n.c_str(), strerror(errno));
        close(fd);
    } else if (op < 52) {
        touch(n);
        const size_t size = rnd(g_model[n].size() + 20000);
        if (truncate(full(n).c_str(), (off_t)size)) { if (nospace(errno)) { g_nospace++; unchanged(n, "truncate", errno); return; } fail("truncate %s: %s", n.c_str(), strerror(errno)); }
        g_model[n].resize(size, 0);
        note(n, "truncate %zu", size);
    } else if (op < 62) {
        touch(n);
        if (unlink(full(n).c_str())) {      // con uno snapshot anche cancellare consuma blocchi: a volume pieno puo' non starci
            if (nospace(errno) && !g_snaps.empty()) { g_nospace++; unchanged(n, "unlink", errno); return; }
            fail("unlink %s: %s (senza snapshot cancellare deve sempre riuscire)", n.c_str(), strerror(errno));
        }
        g_model.erase(n);
    } else if (op < 67) {
        const std::string to = rand_name();
        if (to == n) return;
        touch(n); touch(to);
        if (rename(full(n).c_str(), full(to).c_str())) { if (nospace(errno)) { g_nospace++; const int e = errno; unchanged(n, "rename", e); unchanged(to, "rename", e); return; } fail("rename %s -> %s: %s", n.c_str(), to.c_str(), strerror(errno)); }
        g_model[to] = g_model[n]; g_model.erase(n);
        g_hist[to] = g_hist[n]; note(to, "rinominato da %s", n.c_str());
    } else if (op < 75) {
        touch(n); const uint64_t b0 = g_sigbus; mmap_write(n); note(n, "mmap, sigbus %llu", (unsigned long long)(g_sigbus - b0));
    } else if (op < 85) { int r = run_ctl({"pack", full(n)}); note(n, "pack rc=%d", r); if (r) unchanged(n, "pack", 0); }        // cambiano solo la rappresentazione: il contenuto non si tocca
    else if (op < 89) { int r = run_ctl({"unpack", full(n)}); note(n, "unpack rc=%d", r); if (r) unchanged(n, "unpack", 0); }
    else if (op < 91) run_ctl({"compact", "--min-dead", "10"});
    else if (op < 93) { int fd = open(full(n).c_str(), O_RDONLY); if (fd >= 0) { if (fsync(fd)) fail("fsync %s: %s", n.c_str(), strerror(errno)); close(fd); } }
    else {                                            // rilettura immediata
        int fd = open(full(n).c_str(), O_RDONLY);
        if (fd < 0) fail("open %s: %s", n.c_str(), strerror(errno));
        const std::string& m = g_model[n];
        std::string b(m.size() + 1, 0); size_t done = 0; ssize_t r;
        while (done < b.size() && (r = read(fd, &b[done], b.size() - done)) > 0) done += (size_t)r;
        close(fd);
        if (done != m.size() || memcmp(b.data(), m.data(), done)) fail("%s diverso dal modello (letti %zu, attesi %zu)", n.c_str(), done, m.size());
    }
}

static unsigned used_pct() {
    struct statvfs v;
    if (statvfs(g_mnt.c_str(), &v)) fail("statvfs");
    return v.f_blocks ? (unsigned)(100 - v.f_bavail * 100 / v.f_blocks) : 0;
}

// porta l'occupazione al livello voluto con file di riempimento (anch'essi nel modello)
static void fill(unsigned target) {
    for (unsigned i = 0; i < 4000 && used_pct() < target; i++) {
        const std::string n = "fill/x" + std::to_string(i);
        if (g_model.count(n)) continue;
        struct statvfs v; statvfs(g_mnt.c_str(), &v);
        const uint64_t want = target >= 100 ? 1u << 20 : (uint64_t)v.f_bsize * v.f_blocks / 100 * (target - used_pct());
        touch(n);
        int fd = open(full(n).c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) { if (nospace(errno)) { g_nospace++; return; } fail("riempimento: %s", strerror(errno)); }
        g_model[n].clear();
        const uint64_t before = g_nospace;
        std::string d(std::min<uint64_t>(std::max<uint64_t>(want, 4096), 1u << 20), 0);
        for (size_t k = 0; k < d.size(); k += 8) { uint64_t x = g_rng(); memcpy(&d[k], &x, std::min<size_t>(8, d.size() - k)); }
        write_at(n, fd, 0, d);
        close(fd);
        if (g_nospace != before) return;
    }
}

static void walk(const std::string& rel, std::set<std::string>& out) {
    DIR* d = opendir(full(rel).c_str());
    if (!d) fail("opendir %s: %s", rel.c_str(), strerror(errno));
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == ".." || n == "lost+found" || n == ".hyperfs-staging") continue;
        const std::string r = rel.empty() ? n : rel + "/" + n;
        struct stat sb;
        if (lstat(full(r).c_str(), &sb)) continue;
        if (S_ISDIR(sb.st_mode)) walk(r, out); else out.insert(r);
    }
    closedir(d);
}
static std::string slurp(const std::string& p) {
    int fd = open(p.c_str(), O_RDONLY);
    if (fd < 0) fail("lettura di %s: %s", p.c_str(), strerror(errno));
    std::string s; char b[65536]; ssize_t r;
    while ((r = read(fd, b, sizeof b)) > 0) s.append(b, (size_t)r);
    if (r < 0) fail("lettura di %s: %s", p.c_str(), strerror(errno));
    close(fd);
    return s;
}
static void verify_live(bool cold) {
    if (cold) { sync(); int f = open("/proc/sys/vm/drop_caches", O_WRONLY); if (f >= 0) { if (write(f, "3", 1) != 1) {} close(f); } }
    std::set<std::string> have; walk("", have);
    for (auto& n : have) if (!g_model.count(n)) fail("file inatteso: %s", n.c_str());
    for (auto& [n, m] : g_model) {
        if (!have.count(n)) fail("file mancante: %s", n.c_str());
        const std::string s = slurp(full(n));
        if (s != m) history(n, s);
        if (s != m) fail("%s diverso dal modello (%zu byte, attesi %zu)", n.c_str(), s.size(), m.size());
    }
}

static void save_state(const std::string& file) {
    FILE* f = fopen(file.c_str(), "w");
    if (!f) fail("stato: %s", file.c_str());
    for (auto& [n, m] : g_model) { Sig s = sig_of(m); fprintf(f, "F - %s %llu %u %u\n", n.c_str(), (unsigned long long)s.size, s.crc, s.adl); }
    for (auto& [sn, files] : g_snaps) for (auto& [n, s] : files) fprintf(f, "F %s %s %llu %u %u\n", sn.c_str(), n.c_str(), (unsigned long long)s.size, s.crc, s.adl);
    fclose(f);
}
// confronta un albero montato (il volume o uno snapshot) con lo stato salvato
static int check_only(const std::string& file, const std::string& which) {
    FILE* f = fopen(file.c_str(), "r");
    if (!f) fail("stato: %s", file.c_str());
    char sn[64], n[256]; unsigned long long size; unsigned crc, adl;
    std::map<std::string, Sig> want;
    std::set<std::string> skip;                 // righe "X": file toccati dopo il punto durevole, qualunque stato va bene
    while (fscanf(f, "F %63s %255s %llu %u %u\n", sn, n, &size, &crc, &adl) == 5) { if (which == sn) want[n] = {size, crc, adl}; else if (std::string(sn) == "X") skip.insert(n); }
    fclose(f);
    std::set<std::string> have; walk("", have);
    for (auto& h : have) if (!want.count(h) && !skip.count(h)) fail("vista %s: file inatteso %s", which.c_str(), h.c_str());
    for (auto& [name, s] : want) {
        if (!have.count(name)) fail("vista %s: manca %s", which.c_str(), name.c_str());
        const Sig got = sig_of(slurp(full(name)));
        if (got.size != s.size || got.crc != s.crc || got.adl != s.adl) fail("vista %s: %s diverso", which.c_str(), name.c_str());
    }
    printf("VERIFICATO vista %s: %zu file\n", which.c_str(), want.size());
    return 0;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    if (argc < 2) return 2;
    g_mnt = argv[1];
    uint64_t seed = 1, epochs = 20, seconds = 0, ops = 60; unsigned target = 0; bool mark = false;
    std::string state, check, view = "-", hook;
    uint64_t every = 0, cycles = 0;
    for (int i = 2; i < argc; i++) {
        const std::string o = argv[i];
        auto next = [&] { if (++i >= argc) fail("manca il valore di %s", o.c_str()); return std::string(argv[i]); };
        if (o == "--seed") seed = strtoull(next().c_str(), nullptr, 0);
        else if (o == "--epochs") epochs = strtoull(next().c_str(), nullptr, 0);
        else if (o == "--seconds") seconds = strtoull(next().c_str(), nullptr, 0);
        else if (o == "--ops") ops = strtoull(next().c_str(), nullptr, 0);
        else if (o == "--fill") target = (unsigned)strtoul(next().c_str(), nullptr, 0);
        else if (o == "--mark") mark = true;
        else if (o == "--quiet") g_quiet = true;
        else if (o == "--state") state = next();
        else if (o == "--check") check = next();
        else if (o == "--view") view = next();
        else if (o == "--ctl") g_ctl = next();
        else if (o == "--every") every = strtoull(next().c_str(), nullptr, 0);
        else if (o == "--hook") hook = next();           // eseguito ogni --every epoche: smonta, fsck, rimonta (--state va indicato)
        else fail("opzione sconosciuta %s", o.c_str());
    }
    if (!check.empty()) return check_only(check, view);
    signal(SIGBUS, on_bus);
    g_rng.seed(seed * 1000003);
    for (const char* d : {"d0", "d1", "d2", "fill"}) if (mkdir(full(d).c_str(), 0755) && errno != EEXIST) fail("mkdir %s: %s", d, strerror(errno));
    run_ctl({"quota-set", "user", "4242", "0", "2M", "0", "200"});       // gli esiti EDQUOT sono legittimi e contati
    printf("TORTURE seed=%llu epoche=%llu secondi=%llu riempimento=%u%% operazioni=%llu\n", (unsigned long long)seed, (unsigned long long)epochs,
           (unsigned long long)seconds, target, (unsigned long long)ops);
    int mfd = open(g_mnt.c_str(), O_RDONLY | O_DIRECTORY);
    const time_t t0 = time(nullptr);
    uint64_t k = 0;
    for (;; k++) {
        if (seconds ? (uint64_t)(time(nullptr) - t0) >= seconds : k >= epochs) break;
        g_touched.clear();
        if (!g_quiet) printf("E %llu\n", (unsigned long long)k);
        g_epoch = k;
        if (target && k % 4 == 0) fill(target);
        // snapshot eliminati dentro l'epoca (dopo il punto durevole precedente)
        if (k && k % 9 == 5 && !g_snaps.empty()) {
            const std::string sn = g_snaps.begin()->first;
            if (!g_quiet) printf("U %s %llu\n", sn.c_str(), (unsigned long long)(k - 1));
            if (run_ctl({"snap-delete", sn})) fail("eliminazione dello snapshot %s", sn.c_str());
            g_snaps.erase(sn);
        }
        for (uint64_t i = 0; i < ops; i++) one_op();
        if (syncfs(mfd)) fail("syncfs: %s (dati accettati e non salvati)", strerror(errno));
        if (!g_quiet) {
            for (auto& [n, m] : g_model) { Sig s = sig_of(m); printf("F %s %llu %u %u\n", n.c_str(), (unsigned long long)s.size, s.crc, s.adl); }
            fflush(stdout);
        }
        if (mark && system(("dmsetup message lw 0 mark m" + std::to_string(k)).c_str())) fail("marcatore");
        printf("M %llu\n", (unsigned long long)k);
        if (k % 7 == 2 && g_snaps.size() < 2) {
            const std::string sn = "s" + std::to_string(k);
            if (run_ctl({"snap-create", sn}) == 0) {
                auto& s = g_snaps[sn];
                for (auto& [n, m] : g_model) s[n] = sig_of(m);
                if (!g_quiet) printf("S %s %llu\n", sn.c_str(), (unsigned long long)k);
            }
        }
        if (k % (seconds ? 25 : 5) == 4) verify_live(true);
        if (every && !hook.empty() && k % every == every - 1) {
            save_state(state);
            std::vector<std::string> names;
            for (auto& [sn, s] : g_snaps) names.push_back(sn);
            std::string cmd = hook;
            for (auto& sn : names) cmd += " " + sn;
            close(mfd);
            if (system(cmd.c_str())) fail("il ciclo di smontaggio e fsck e' fallito");
            mfd = open(g_mnt.c_str(), O_RDONLY | O_DIRECTORY);
            verify_live(false);
            printf("CICLO %llu: smontaggio, fsck, rimontaggio e %zu snapshot verificati (epoca %llu)\n", (unsigned long long)++cycles, names.size(), (unsigned long long)k);
        }
        if (g_quiet && k % 25 == 0)
            printf("AVANZAMENTO epoca=%llu secondi=%ld file=%zu usato=%u%% operazioni=%llu senza_spazio=%llu sigbus=%llu\n", (unsigned long long)k,
                   (long)(time(nullptr) - t0), g_model.size(), used_pct(), (unsigned long long)g_ops, (unsigned long long)g_nospace, (unsigned long long)g_sigbus);
    }
    verify_live(true);
    if (!state.empty()) save_state(state);
    for (auto& [sn, s] : g_snaps) printf("SNAPVIVO %s %zu\n", sn.c_str(), s.size());
    printf("TORTURE_OK epoche=%llu operazioni=%llu senza_spazio=%llu sigbus=%llu file=%zu usato=%u%%\n", (unsigned long long)k, (unsigned long long)g_ops,
           (unsigned long long)g_nospace, (unsigned long long)g_sigbus, g_model.size(), used_pct());
    return 0;
}

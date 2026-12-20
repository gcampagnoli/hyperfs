// Client C++23 minimo per l'interfaccia ioctl di HyperFS (F4). Uso:
//   hyperfs-ctltest <mnt> phase1 <stato>   telemetria, contatori, scambi, errori
//   hyperfs-ctltest <mnt> phase2 <stato>   dopo il rimontaggio: i contatori sono persistiti
//   hyperfs-ctltest <fine> --noop          (usato come programma da eseguire)
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <random>
#include <string>
#include "hyperfs_ctl.hpp"
#include "hyperfs_format.h"

using namespace hfs;
static int failures = 0;
#define CHECK(c, ...) do { if (!(c)) { ++failures; fprintf(stderr, "FALLITO riga %d: %s -- ", __LINE__, #c); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static std::string M;
static std::string P(const char* n) { return M + "/" + n; }

static std::string pattern(size_t n, unsigned seed) {
    std::mt19937 g(seed); std::string s(n, 0);
    for (auto& c : s) c = char(g());
    return s;
}
static void put(const std::string& path, const std::string& d, size_t chunk = 0, bool sync_each = false) {
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) throw CtlError(errno, "creat " + path);
    for (size_t o = 0; o < d.size();) {
        size_t n = chunk ? std::min(chunk, d.size() - o) : d.size() - o;
        if (::pwrite(fd, d.data() + o, n, o) != (ssize_t)n) throw CtlError(errno, "write");
        o += n;
        if (sync_each) ::fsync(fd);
    }
    ::fsync(fd);
    ::close(fd);
}
static std::string get(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) throw CtlError(errno, "open " + path);
    struct stat st; ::fstat(fd, &st);
    std::string s(st.st_size, 0);
    for (size_t o = 0; o < s.size();) { ssize_t r = ::pread(fd, s.data() + o, s.size() - o, o); if (r <= 0) throw CtlError(errno, "read"); o += r; }
    ::close(fd);
    return s;
}
static std::vector<unsigned> blockmap(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY);
    struct stat st; ::fstat(fd, &st);
    std::vector<unsigned> v;
    for (off_t b = 0; b * 4096 < st.st_size; b++) { unsigned x = (unsigned)b; if (::ioctl(fd, FIBMAP, &x) < 0) x = ~0u; v.push_back(x); }
    ::close(fd);
    return v;
}
static int swap_err(Control& c, const std::string& a, const std::string& b, int64_t gen = -1) {
    try {
        uint64_t ia = Control::ino_of(a);
        c.swap_leaf(ia, gen < 0 ? c.stats(ia).gen : (uint64_t)gen, Control::ino_of(b));
        return 0;
    } catch (const CtlError& e) { return e.code().value(); }
}
static std::string comm() { std::ifstream f("/proc/self/comm"); std::string s; std::getline(f, s); return s; }

static std::vector<hfs_event> drain(Control& c, uint64_t& since) {
    std::vector<hfs_event> all;
    for (;;) { auto v = c.events(since, 1024); all.insert(all.end(), v.begin(), v.end()); if (v.size() < 1024) break; }
    return all;
}
static const hfs_event* find(const std::vector<hfs_event>& v, uint64_t ino, unsigned type, size_t from = 0) {
    for (size_t i = from; i < v.size(); i++) if (v[i].ino == ino && v[i].type == type) return &v[i];
    return nullptr;
}

static void phase1(const std::string& state) {
    Control c(M);
    auto i0 = c.info();
    CHECK(i0.total_blocks > 0 && i0.free_blocks > 0 && i0.free_blocks <= i0.total_blocks, "info incoerente");
    CHECK(i0.block_size == 4096 && !i0.telemetry, "stato iniziale");

    // ---- telemetria
    c.telemetry(true);
    CHECK(c.info().telemetry == 1, "telemetria non attiva");
    uint64_t since = c.info().ev_next;
    std::string A = pattern(20000, 1);
    put(P("a"), A);
    uint64_t ia = Control::ino_of(P("a"));
    { int fd = ::open(P("a").c_str(), O_RDONLY); char buf[5000]; if (::pread(fd, buf, 5000, 100) < 0 || ::pread(fd, buf, 3000, 9000) < 0) throw CtlError(errno, "pread"); ::close(fd); }
    auto ev = drain(c, since);
    auto ch = Control::comm_hash(comm());
    const hfs_event* w = find(ev, ia, HFS_EV_WRITE);
    CHECK(w && w->off == 0 && w->len == 20000, "evento WRITE");
    CHECK(w && w->pid == (uint32_t)getpid() && w->comm_hash == ch, "pid/comm nell'evento WRITE");
    const hfs_event* o1 = find(ev, ia, HFS_EV_OPEN);
    CHECK(o1 && w && o1->seq < w->seq, "OPEN prima di WRITE");
    const hfs_event* r1 = find(ev, ia, HFS_EV_READ);
    CHECK(r1 && r1->off == 100 && r1->len == 5000, "evento READ 1");
    const hfs_event* r2 = r1 ? find(ev, ia, HFS_EV_READ, (r1 - ev.data()) + 1) : nullptr;
    CHECK(r2 && r2->off == 9000 && r2->len == 3000, "evento READ 2");
    CHECK(find(ev, ia, HFS_EV_CLOSE), "evento CLOSE");
    for (size_t i = 1; i < ev.size(); i++) CHECK(ev[i].seq == ev[i - 1].seq + 1 && ev[i].ns >= ev[i - 1].ns, "sequenza/tempo");

    // lettura dal disco: svuota la cache, poi leggi
    c.drop_cached(ia);
    since = c.info().ev_next;
    (void)get(P("a"));
    ev = drain(c, since);
    size_t ra = 0; for (auto& e : ev) if (e.ino == ia && e.type == HFS_EV_READAHEAD) { ra++; CHECK(e.len == 4096 && e.off % 4096 == 0, "READAHEAD allineato"); }
    CHECK(ra == 5, "READAHEAD: %zu pagine invece di 5", ra);

    // esecuzione: copia questo programma su HyperFS ed eseguilo; mmap eseguibile
    { std::string self = get("/proc/self/exe"); put(P("prog"), self); ::chmod(P("prog").c_str(), 0755); }
    uint64_t ip = Control::ino_of(P("prog"));
    since = c.info().ev_next;
    pid_t pid = fork();
    if (pid == 0) { execl(P("prog").c_str(), "prog", "x", "--noop", (char*)nullptr); _exit(99); }
    int st = 0; waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "esecuzione da HyperFS fallita (%d)", st);
    ev = drain(c, since);
    CHECK(find(ev, ip, HFS_EV_OPEN_EXEC), "evento OPEN_EXEC");
    CHECK(find(ev, ip, HFS_EV_READAHEAD) || find(ev, ip, HFS_EV_MMAP_EXEC), "il kernel ha mappato/letto il programma");
    { int fd = ::open(P("a").c_str(), O_RDONLY); since = c.info().ev_next;
      void* m = ::mmap(nullptr, 8192, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0); CHECK(m != MAP_FAILED, "mmap");
      ev = drain(c, since); const hfs_event* e = find(ev, ia, HFS_EV_MMAP_EXEC); CHECK(e && e->len == 8192, "evento MMAP_EXEC");
      ::munmap(m, 8192); ::close(fd); }
    CHECK(c.stats(ip).execs >= 1, "contatore esecuzioni");

    // anello: troppi eventi -> voci perse, ma la sequenza letta resta contigua
    since = 0;
    for (int i = 0; i < 2500; i++) { int fd = ::open(P("a").c_str(), O_RDONLY); char b; if (::pread(fd, &b, 1, i % 100) < 0) throw CtlError(errno, "pr"); ::close(fd); }
    uint64_t dropped = 0;
    auto v = c.events(since, 1024, &dropped);
    CHECK(dropped > 0 && !v.empty() && v.front().seq == c.info().ev_next - 4096, "perdita dichiarata: dropped=%llu primo=%llu", (unsigned long long)dropped, v.empty() ? 0ULL : (unsigned long long)v.front().seq);
    for (size_t i = 1; i < v.size(); i++) CHECK(v[i].seq == v[i - 1].seq + 1, "contiguita'");
    c.telemetry(false);
    uint64_t n0 = c.info().ev_next; (void)get(P("a")); CHECK(c.info().ev_next == n0, "telemetria spenta ma emette");

    // ---- contatori e classe
    c.set_class(ia, 7);
    auto s = c.stats(ia);
    CHECK(s.bytes_written == 20000 && s.writes == 1, "contatori scrittura: %llu/%llu", (unsigned long long)s.bytes_written, (unsigned long long)s.writes);
    CHECK(s.reads >= 3 && s.bytes_read >= 8000 + 20000, "contatori lettura");
    CHECK(s.opens >= 2504 && s.class_id == 7 && s.open_count == 0 && s.disk_reads >= 5, "aperture/classe/disco");
    CHECK(s.size == 20000 && s.last_access_ns > 0 && s.last_write_ns > 0, "tempi/size");
    int rc = -1; try { c.stats(999999); } catch (const CtlError& e) { rc = e.code().value(); }
    CHECK(rc == ENOENT, "stats di inode inesistente: %d", rc);

    // ---- scambio: file frammentato <-> copia contigua
    std::string D = pattern(300000, 2);
    put(P("t"), D, 7000, true);			// molte estensioni piccole
    put(P("s"), D);				// una disposizione diversa
    auto mt = blockmap(P("t")), ms = blockmap(P("s"));
    CHECK(mt != ms && mt.size() == ms.size() && std::find(mt.begin(), mt.end(), ~0u) == mt.end(), "layout di partenza");
    CHECK(swap_err(c, P("t"), P("s")) == 0, "scambio fallito");
    CHECK(blockmap(P("t")) == ms && blockmap(P("s")) == mt, "i blocchi non sono stati scambiati");
    CHECK(get(P("t")) == D && get(P("s")) == D, "contenuto dopo lo scambio");
    c.drop_cached(Control::ino_of(P("t"))); c.drop_cached(Control::ino_of(P("s")));
    CHECK(get(P("t")) == D && get(P("s")) == D, "contenuto a freddo dopo lo scambio");
    // file ancora scrivibile dopo lo scambio
    { int fd = ::open(P("t").c_str(), O_RDWR); if (::pwrite(fd, "ZZZZ", 4, 5000) < 0) throw CtlError(errno, "pw"); ::fsync(fd); ::close(fd);
      std::string E = D; E.replace(5000, 4, "ZZZZ"); CHECK(get(P("t")) == E, "scrittura dopo lo scambio"); }

    // ---- errori
    std::string D2 = pattern(100000, 3), D3 = D2; D3[77777] ^= 1;
    put(P("e1"), D2); put(P("e2"), D3); put(P("e3"), D2 + "x"); put(P("e4"), D2);
    CHECK(swap_err(c, P("e1"), P("e2")) == EILSEQ, "contenuto diverso: %d", swap_err(c, P("e1"), P("e2")));
    CHECK(swap_err(c, P("e1"), P("e3")) == EINVAL, "dimensione diversa");
    CHECK(swap_err(c, P("e1"), P("e1")) == EINVAL, "stesso file");
    CHECK(swap_err(c, P("e1"), P("e4"), (int64_t)c.stats(Control::ino_of(P("e1"))).gen + 1000) == ESTALE, "generazione");
    { int fd = ::open(P("e1").c_str(), O_RDONLY);
      CHECK(swap_err(c, P("e1"), P("e4")) == EBUSY, "target aperto");
      ::close(fd); fd = ::open(P("e4").c_str(), O_RDONLY);
      CHECK(swap_err(c, P("e1"), P("e4")) == EBUSY, "staging aperto");
      ::close(fd); }
    CHECK(swap_err(c, P("e1"), P("e4")) == 0, "scambio dopo la chiusura");
    { mkdir(P("dir").c_str(), 0755); CHECK(swap_err(c, P("e1"), P("dir")) == EINVAL, "directory"); }
    { rc = 0; try { c.swap_leaf(Control::ino_of(P("e1")), 0, 999999); } catch (const CtlError& e) { rc = e.code().value(); } CHECK(rc == ENOENT, "staging inesistente"); }
    CHECK(get(P("e1")) == D2 && get(P("e2")) == D3 && get(P("e4")) == D2, "i file respinti sono intatti");
    // senza privilegi: INFO e STATS si', il resto no
    { pid_t p2 = fork();
      if (p2 == 0) { if (setuid(65534) != 0) _exit(90);
          try { Control cc(M); cc.info(); cc.stats(1); } catch (...) { _exit(91); }
          try { Control cc(M); cc.set_class(ia, 1); _exit(92); } catch (const CtlError& e) { if (e.code().value() != EPERM) _exit(93); }
          try { Control cc(M); cc.telemetry(true); _exit(94); } catch (const CtlError& e) { if (e.code().value() != EPERM) _exit(95); }
          _exit(0); }
      waitpid(p2, &st, 0); CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "utente non privilegiato: codice %d", WEXITSTATUS(st)); }

    // ---- inline e file con buchi
    // i1, i2 (identici, 500 byte) e q (100 byte) sono creati OFFLINE da hyperfs-import: il kernel crea INLINE solo i symlink
    std::string I1 = get(P("i1")), I2 = get(P("i2"));
    CHECK(I1.size() == 500 && I1 == I2, "i1/i2 attesi identici");
    CHECK(c.stats(Control::ino_of(P("i1"))).leaf_type == HFS_LEAF_INLINE, "i1 inline");
    CHECK(swap_err(c, P("i1"), P("i2")) == 0 && get(P("i1")) == I1 && get(P("i2")) == I2, "scambio inline");
    std::string Z(40000, 0); Z.replace(20000, 100, pattern(100, 5));
    { int fd = ::open(P("h").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644); if (::ftruncate(fd, 40000) < 0 || ::pwrite(fd, Z.data() + 20000, 100, 20000) < 0) throw CtlError(errno, "h"); ::fsync(fd); ::close(fd); }
    put(P("hz"), Z);
    auto mh = blockmap(P("h")), mz = blockmap(P("hz"));
    CHECK(mh[0] == 0 && mz[0] != 0, "h ha un buco");
    CHECK(swap_err(c, P("h"), P("hz")) == 0 && get(P("h")) == Z && get(P("hz")) == Z, "scambio buco/zeri");
    CHECK(blockmap(P("h"))[0] != 0 && blockmap(P("hz"))[0] == 0, "buco passato all'altro file");
    // promozione
    std::string Q = get(P("q")); CHECK(Q.size() == 100, "q");
    CHECK(c.stats(Control::ino_of(P("q"))).leaf_type == HFS_LEAF_INLINE, "q inline");
    CHECK(c.promote(Control::ino_of(P("q"))) == HFS_LEAF_PLAIN && get(P("q")) == Q, "promozione");
    c.drop_cached(Control::ino_of(P("q"))); CHECK(get(P("q")) == Q, "promozione a freddo");
    CHECK(c.promote(Control::ino_of(P("q"))) == HFS_LEAF_PLAIN, "promozione ripetuta");
    // spazio: lo scambio non cambia i blocchi usati
    ::sync();
    auto s1 = c.stats(ia);
    int vfd = ::open(M.c_str(), O_RDONLY); ::syncfs(vfd); ::close(vfd);
    std::ofstream(state) << ia << ' ' << s1.opens << ' ' << s1.reads << ' ' << s1.writes << ' ' << s1.bytes_read << ' ' << s1.bytes_written << ' ' << s1.class_id << '\n';
}

static void phase2(const std::string& state) {
    Control c(M);
    uint64_t ino, opens, reads, writes, br, bw; uint32_t cls;
    std::ifstream(state) >> ino >> opens >> reads >> writes >> br >> bw >> cls;
    CHECK(Control::ino_of(P("a")) == ino, "inode diverso");
    auto s = c.stats(ino);
    CHECK(s.opens == opens && s.reads == reads && s.writes == writes && s.bytes_read == br && s.bytes_written == bw && s.class_id == cls,
          "contatori non persistiti: opens %llu/%llu reads %llu/%llu bw %llu/%llu classe %u/%u", (unsigned long long)s.opens, (unsigned long long)opens,
          (unsigned long long)s.reads, (unsigned long long)reads, (unsigned long long)s.bytes_written, (unsigned long long)bw, s.class_id, cls);
    CHECK(s.last_write_ns > 0 && s.last_access_ns >= s.last_write_ns, "tempi persistiti");
    CHECK(c.info().ev_next == 0 && !c.info().telemetry, "anello azzerato dopo il rimontaggio");
    std::string D = pattern(300000, 2);
    std::string t = get(P("t")); CHECK(t.size() == D.size() && t.compare(0, 5000, D, 0, 5000) == 0 && t.compare(5004, 294996, D, 5004, 294996) == 0 && t.substr(5000, 4) == "ZZZZ", "t dopo rimontaggio");
    CHECK(get(P("s")) == D, "s dopo rimontaggio");
}

int main(int argc, char** argv) try {
    if (argc >= 3 && std::string(argv[2]) == "--noop") return 0;
    if (argc >= 5 && std::string(argv[2]) == "--touch") {
        // simula l'avvio di un'applicazione: legge 150 pagine di un file in un ordine fisso ma non sequenziale
        int fd = ::open(argv[3], O_RDONLY);
        if (fd < 0) return 3;
        struct stat st; ::fstat(fd, &st);
        std::vector<uint64_t> pages(st.st_size / 4096);
        for (size_t i = 0; i < pages.size(); i++) pages[i] = i;
        std::mt19937 g(atoi(argv[4]));
        std::shuffle(pages.begin(), pages.end(), g);
        pages.resize(std::min<size_t>(150, pages.size()));
        char b;
        for (uint64_t p : pages) if (::pread(fd, &b, 1, p * 4096) < 0) return 4;
        return 0;
    }
    if (argc < 4) { fprintf(stderr, "uso: hyperfs-ctltest <mnt> phase1|phase2 <stato>\n"); return 2; }
    M = argv[1];
    std::string ph = argv[2];
    if (ph == "phase1") phase1(argv[3]); else if (ph == "phase2") phase2(argv[3]); else return 2;
    if (failures) { fprintf(stderr, "%d controlli falliti\n", failures); return 1; }
    printf("CTL_OK %s\n", ph.c_str());
    return 0;
} catch (const std::exception& e) {
    fprintf(stderr, "FALLITO: eccezione: %s\n", e.what());
    return 1;
}

// Prove di unita' dei componenti dell'orchestratore (nessun volume HyperFS necessario).
#include <cstdio>
#include <string>
#include <algorithm>
#include <cstring>
#include <random>
#include <set>
#include <chrono>
#include <sys/resource.h>
#include <fstream>
#include <unistd.h>
#include "chunkstore.hpp"
#include "groups.hpp"
#include "launch.hpp"
#include "policy.hpp"
#include "resources.hpp"
#include "dicttrain.hpp"
#include "cluster.hpp"
#include "registry.hpp"
#include "mp3.hpp"
#include "seqdedup.hpp"
#include "filetable.hpp"

using namespace hfs;
static int failures = 0;
#define CHECK(c, ...) do { if (!(c)) { ++failures; fprintf(stderr, "FALLITO riga %d: %s -- ", __LINE__, #c); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static std::vector<uint8_t> rnd(size_t n, unsigned seed) {
    std::mt19937_64 g(seed); std::vector<uint8_t> v(n);
    for (auto& b : v) b = (uint8_t)g();
    return v;
}
static std::vector<uint8_t> text(size_t n, unsigned seed) {
    static const char* w[] = {"the ", "quick ", "brown ", "fox ", "jumps ", "over ", "lazy ", "dog ", "mail ", "server ", "from ", "to ", "subject "};
    std::mt19937 g(seed); std::vector<uint8_t> v;
    while (v.size() < n) { const char* s = w[g() % 13]; v.insert(v.end(), s, s + strlen(s)); }
    v.resize(n);
    return v;
}

static void test_cdc() {
    auto d = rnd(2 << 20, 1);
    auto ch = cdc::split(d);
    size_t sum = 0;
    for (size_t i = 0; i < ch.size(); i++) {
        CHECK(ch[i].len <= 65536, "chunk > max");
        if (i + 1 < ch.size()) CHECK(ch[i].len >= 1024, "chunk < min (%zu)", ch[i].len);
        CHECK(ch[i].off == sum, "contiguita'");
        sum += ch[i].len;
    }
    CHECK(sum == d.size(), "copertura");
    double avg = (double)d.size() / ch.size();
    CHECK(avg > 5000 && avg < 14000, "dimensione media %.0f fuori da [5000,14000]", avg);
    CHECK(cdc::split(d).size() == ch.size(), "determinismo");
    // resistenza allo scorrimento: 100 byte inseriti all'inizio cambiano solo i primi chunk
    std::vector<uint8_t> d2 = rnd(100, 2);
    d2.insert(d2.end(), d.begin(), d.end());
    std::set<Hash> a, same;
    for (auto c : ch) a.insert(blake3(std::span<const uint8_t>(d).subspan(c.off, c.len)));
    size_t shared = 0, tot = 0;
    for (auto c : cdc::split(d2)) { tot++; if (a.count(blake3(std::span<const uint8_t>(d2).subspan(c.off, c.len)))) shared++; }
    CHECK(shared * 100 >= tot * 95, "solo %zu/%zu chunk condivisi dopo un inserimento", shared, tot);
    std::vector<uint8_t> z(200000, 0);
    for (auto c : cdc::split(z)) CHECK(c.len == 65536 || c.off + c.len == z.size(), "zeri: chunk %zu", c.len);
    CHECK(cdc::split({}).empty(), "vuoto");
}

static void test_store() {
    ChunkStore s;
    ArchiveStats st;
    auto t1 = text(300000, 3), r1 = rnd(200000, 4);
    auto a = s.add(t1, st);
    CHECK(st.stored < st.logical / 3, "il testo deve comprimersi: %llu/%llu", (unsigned long long)st.stored, (unsigned long long)st.logical);
    ArchiveStats st2;
    auto b = s.add(r1, st2);
    CHECK(st2.raw_chunks == st2.new_chunks && st2.stored == r1.size(), "dati casuali: grezzi (%llu/%llu, stored %llu)", (unsigned long long)st2.raw_chunks, (unsigned long long)st2.new_chunks, (unsigned long long)st2.stored);
    ArchiveStats st3;
    auto c = s.add(t1, st3);
    CHECK(st3.new_chunks == 0 && st3.stored == 0 && st3.dup_chunks == st3.chunks, "secondo inserimento tutto duplicato");
    CHECK(s.restore(a) == t1 && s.restore(b) == r1 && s.restore(c) == t1, "ripristino byte per byte");
    s.release(a);
    CHECK(s.restore(c) == t1, "i chunk condivisi restano finche' c'e' un riferimento");
    s.release(c);
    bool thrown = false;
    try { s.restore(a); } catch (const std::exception&) { thrown = true; }
    CHECK(thrown, "ripristino di una ricetta liberata deve fallire");
    ArchiveStats st4; auto e = s.add({}, st4);
    CHECK(s.restore(e).empty(), "file vuoto");
    auto tiny = text(100, 5); auto f = s.add(tiny, st4);
    CHECK(s.restore(f) == tiny, "file piccolissimo");
}

static void test_policy() {
    std::vector<uint8_t> sq = {'S','Q','L','i','t','e',' ','f','o','r','m','a','t',' ','3',0};
    CHECK(classify("/m/x.db", sq) == Kind::Sqlite, "sqlite");
    CHECK(classify("/m/x.db-wal", {}) == Kind::Sqlite, "wal");
    std::vector<uint8_t> elf = {0x7f, 'E', 'L', 'F', 2};
    CHECK(classify("/usr/bin/x", elf) == Kind::Elf, "elf");
    std::vector<uint8_t> ml = {'R','e','t','u','r','n','-','P','a','t','h',':'};
    CHECK(classify("/home/u/Maildir/cur/123", ml) == Kind::Mail, "mail");
    CHECK(classify("/home/u/notes/123", ml) == Kind::Other, "stesse intestazioni fuori da una Maildir: altro");
    CHECK(classify("/x", {}) == Kind::Other, "vuoto");

    PolicyCfg c; c.idle_periods = 5; c.restore_hits = 3; c.window = 6; c.min_size = 100;
    FileState s; s.kind = Kind::Mail; s.size = 1000;
    int archived_at = -1;
    for (int p = 1; p <= 10; p++) if (end_period(s, c) == Decision::Archive) { archived_at = p; break; }
    CHECK(archived_at == 5, "archivia dopo esattamente 5 periodi inattivi (era %d)", archived_at);
    // isteresi: un accesso isolato non ripristina
    s.cur_hits = 1; CHECK(end_period(s, c) == Decision::None && s.archived, "un solo accesso non basta");
    s.cur_hits = 1; CHECK(end_period(s, c) == Decision::None && s.archived, "due accessi non bastano");
    s.cur_hits = 1; CHECK(end_period(s, c) == Decision::Restore && !s.archived, "tre accessi nella finestra ripristinano");
    // tregua: dopo il ripristino niente archiviazione per 2*5 periodi
    int again = -1;
    for (int p = 1; p <= 30; p++) if (end_period(s, c) == Decision::Archive) { again = p; break; }
    CHECK(again == 10, "tregua di 10 periodi (era %d)", again);
    // una scrittura ripristina subito
    FileState w; w.kind = Kind::Other; w.size = 1000; w.archived = true; w.cur_wrote = true;
    CHECK(end_period(w, c) == Decision::Restore, "scrittura su file archiviato");
    // mai archiviati
    FileState db; db.kind = Kind::Sqlite; db.size = 1 << 20;
    FileState jpg; jpg.kind = Kind::Compressed; jpg.size = 1 << 20;
    FileState hot; hot.kind = Kind::Hot; hot.size = 1 << 20;
    FileState small; small.kind = Kind::Mail; small.size = 50;
    for (int p = 0; p < 50; p++) CHECK(end_period(db, c) == Decision::None && end_period(jpg, c) == Decision::None && end_period(hot, c) == Decision::None && end_period(small, c) == Decision::None, "mai archiviare db/compressi/attivi/piccoli");
    // gli eseguibili si archiviano come gli altri file
    FileState bin; bin.kind = Kind::Elf; bin.size = 1 << 20;
    bool bin_arch = false;
    for (int p = 0; p < 20; p++) if (end_period(bin, c) == Decision::Archive) bin_arch = true;
    CHECK(bin_arch, "un eseguibile inattivo si archivia");
    // un file ripristinato due volte diventa 'attivo' e non si archivia piu'
    PolicyCfg hc = c; hc.hot_restores = 2;
    FileState fl; fl.kind = Kind::Other; fl.size = 5000; fl.archived = true;
    fl.cur_wrote = true; CHECK(end_period(fl, hc) == Decision::Restore && fl.kind == Kind::Other, "primo ripristino");
    fl.archived = true; fl.cur_wrote = true; CHECK(end_period(fl, hc) == Decision::Restore && fl.kind == Kind::Hot, "secondo ripristino: attivo");
    for (int p = 0; p < 50; p++) CHECK(end_period(fl, hc) == Decision::None, "un file attivo non si archivia");
    // classificazione: database per estensione, formati compressi
    { std::vector<uint8_t> jp = {0xff, 0xd8, 0xff, 0xe0, 0, 0x10}, zp = {'P', 'K', 3, 4}, mp = {0, 0, 0, 0x18, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm'}, tx = {'h', 'e', 'l', 'l', 'o'};
      CHECK(classify("/a/foto.jpg", jp) == Kind::Compressed && classify("/a/x.zip", zp) == Kind::Compressed && classify("/a/v.mp4", mp) == Kind::Compressed, "formati compressi");
      CHECK(classify("/var/lib/x/data.ldb", tx) == Kind::Sqlite && classify("/a/b.txt", tx) == Kind::Other, "database per estensione"); }
    // un file usato regolarmente non si archivia mai
    FileState act; act.kind = Kind::Mail; act.size = 1000;
    for (int p = 0; p < 100; p++) { if (p % 4 == 0) act.cur_hits = 1; CHECK(end_period(act, c) == Decision::None, "file attivo"); }
}

// Testo con vocabolario ampio (parole casuali, quindi sequenze di 8 byte quasi tutte diverse fra un messaggio e l'altro).
static std::vector<uint8_t> prose(size_t n, unsigned seed) {
    std::mt19937 g(seed); std::vector<uint8_t> v;
    while (v.size() < n) { int l = 3 + g() % 7; for (int i = 0; i < l; i++) v.push_back('a' + g() % 26); v.push_back(' '); }
    v.resize(n);
    return v;
}

static std::vector<uint8_t> mail(int family, unsigned seed) {
    static const char* hdr[3] = {
        "Return-Path: <news@alpha.example>\nReceived: from mx1.alpha.example (mx1.alpha.example [192.0.2.10]) by mail.local with ESMTPS id %u;\nList-Id: <alpha-announce.alpha.example>\nX-Mailer: AlphaMailer 3.1\nMIME-Version: 1.0\nContent-Type: text/plain; charset=utf-8\nSubject: Alpha weekly digest number %u\n\n",
        "Return-Path: <billing@beta.example>\nReceived: from smtp.beta.example (smtp.beta.example [198.51.100.7]) by mail.local with ESMTP id %u;\nX-Beta-Invoice: yes\nMIME-Version: 1.0\nContent-Type: text/html; charset=utf-8\nSubject: Beta invoice reminder %u\n\n",
        "Return-Path: <ci@gamma.example>\nReceived: from build.gamma.example (build.gamma.example [203.0.113.5]) by mail.local with ESMTP id %u;\nX-CI-Status: failed\nMIME-Version: 1.0\nContent-Type: text/plain; charset=us-ascii\nSubject: Gamma build %u status report\n\n"};
    char h[800];
    snprintf(h, sizeof h, hdr[family], seed, seed);
    std::vector<uint8_t> v(h, h + strlen(h));
    auto body = prose(300 + seed % 500, seed * 7 + family);
    v.insert(v.end(), body.begin(), body.end());
    return v;
}

static void test_groups() {
    std::vector<std::vector<uint8_t>> mails;
    std::vector<int> fam;
    for (unsigned i = 0; i < 90; i++) { int f = (i * 7) % 3; mails.push_back(mail(f, i + 1)); fam.push_back(f); }
    std::vector<std::vector<uint64_t>> sk;
    for (auto& m : mails) sk.push_back(sketch(m));
    auto g = build_hypergraph(sk);
    CHECK(g.n == 90 && !g.edges.empty(), "ipergrafo");
    const char* who = "";
    auto part = partition(g, 3, 0.25, &who);
    auto own = partition_builtin(g, 3);
    printf("partizionatore usato: %s; costo di taglio %llu (interno %llu)\n", who, (unsigned long long)cut_cost(g, part, 3), (unsigned long long)cut_cost(g, own, 3));
#ifdef HFS_HAVE_MTKAHYPAR
    CHECK(std::string(who) == "Mt-KaHyPar", "doveva usare Mt-KaHyPar, ha usato %s", who);
    CHECK(cut_cost(g, part, 3) <= cut_cost(g, own, 3), "Mt-KaHyPar non peggiore del partizionatore interno");
    auto again = partition(g, 3);
    CHECK(again == part, "Mt-KaHyPar deterministico (preset DETERMINISTIC, seme fisso)");
#endif
    std::vector<int> rr(90);
    for (int i = 0; i < 90; i++) rr[i] = (i / 30) % 3;      // blocchi non correlati con la famiglia (che segue i % 3)
    uint64_t good = cut_cost(g, part, 3), base = cut_cost(g, rr, 3);
    CHECK(good < base, "il taglio deve migliorare: %llu vs %llu", (unsigned long long)good, (unsigned long long)base);
    size_t cnt[3] = {0, 0, 0};
    for (int p : part) cnt[p]++;
    for (int p = 0; p < 3; p++) CHECK(cnt[p] <= 38 && cnt[p] > 0, "equilibrio: gruppo %d ha %zu", p, cnt[p]);
    // purezza: ogni gruppo dominato da una famiglia
    size_t pure = 0;
    for (int p = 0; p < 3; p++) { size_t c[3] = {0, 0, 0}; for (int i = 0; i < 90; i++) if (part[i] == p) c[fam[i]]++; pure += std::max(c[0], std::max(c[1], c[2])); }
    CHECK(pure >= 72, "purezza dei gruppi %zu/90", pure);
    // dizionario: guadagno sul campione di VALUTAZIONE, separato da quello di addestramento
    std::vector<std::vector<uint8_t>> grp;
    for (int i = 0; i < 90; i++) if (part[i] == part[0]) grp.push_back(mails[i]);
    auto r = train_and_eval(0, grp);
    CHECK(r.train + r.eval == r.files && r.train >= 8, "campioni %zu+%zu", r.train, r.eval);
    CHECK(r.accepted && r.gain() > 0.10, "il dizionario deve aiutare su posta simile: guadagno %.1f%%", 100 * r.gain());
    // dati casuali: nessun guadagno => scartato
    std::vector<std::vector<uint8_t>> noise;
    for (unsigned i = 0; i < 40; i++) noise.push_back(rnd(800, 100 + i));
    auto rn = train_and_eval(1, noise);
    CHECK(!rn.accepted, "dizionario accettato su dati casuali (guadagno %.1f%%)", 100 * rn.gain());
    auto few = train_and_eval(2, std::vector<std::vector<uint8_t>>(mails.begin(), mails.begin() + 5));
    CHECK(!few.accepted && few.dict_size == 0, "pochi campioni: nessun dizionario");
}

static hfs_event ev(uint16_t type, uint64_t ns, uint64_t ino, uint32_t pid, uint64_t page = 0) {
    hfs_event e{}; e.type = type; e.ns = ns; e.ino = ino; e.pid = pid; e.off = page * 4096; e.len = 4096; return e;
}
static void test_launch() {
    LaunchTracer t;
    t.window_ns = 1'000'000'000ULL;
    // quattro lanci del programma 10; il file 20 viene letto grossomodo nello stesso ordine; la pagina 99 compare una volta sola
    std::vector<std::vector<uint64_t>> runs = {{5, 1, 9, 2, 7}, {5, 1, 2, 9, 7}, {5, 1, 9, 2, 7, 99}, {5, 9, 1, 2, 7}};
    uint64_t now = 1000;
    for (size_t i = 0; i < runs.size(); i++) {
        uint32_t pid = 100 + i;
        t.feed(ev(HFS_EV_OPEN_EXEC, now, 10, pid));
        for (uint64_t p : runs[i]) t.feed(ev(HFS_EV_READAHEAD, ++now, 20, pid, p));
        t.feed(ev(HFS_EV_READAHEAD, ++now, 30, pid, 3));           // un'altra libreria
        t.feed(ev(HFS_EV_READAHEAD, ++now, 20, pid + 1000, 42));   // altro processo: ignorato
        now += 2'000'000'000ULL;
        t.expire(now);
    }
    CHECK(t.launches(10) == 4, "lanci %zu", t.launches(10));
    auto plan = t.plan(10);
    CHECK(plan.size() == 2, "file nel piano %zu", plan.size());
    auto& o = plan[20];
    CHECK(!o.empty() && o.front() == 5 && o.back() == 7, "ordine mediano: inizia con 5 e finisce con 7");
    CHECK(std::find(o.begin(), o.end(), 99) == o.end() && std::find(o.begin(), o.end(), 42) == o.end(), "pagine viste una volta e di altri processi escluse");
    CHECK(std::set<uint64_t>(o.begin(), o.end()) == std::set<uint64_t>({1, 2, 5, 7, 9}), "insieme di pagine");
    // letture oltre la finestra non contano
    t.feed(ev(HFS_EV_OPEN_EXEC, now, 11, 500));
    t.feed(ev(HFS_EV_READAHEAD, now + 5'000'000'000ULL, 20, 500, 8));
    t.expire(now + 10'000'000'000ULL);
    CHECK(t.launches(11) == 0, "sessione senza letture valide non conta");
}

static void test_partition() {
    std::vector<res::PartItem> it;
    for (int i = 0; i < 6; i++) it.push_back({"a" + std::to_string(i) + ".eml", 100, "eml"});
    for (int i = 0; i < 3; i++) it.push_back({"b" + std::to_string(i) + ".html", 50, "html"});
    it.push_back({"c", 10, "elf"});
    auto count = [&](const std::vector<std::vector<size_t>>& g) { size_t n = 0; for (auto& x : g) n += x.size(); return n; };
    for (unsigned n : {1u, 2u, 3u, 5u, 20u}) {
        auto g = res::partition(it, n);
        CHECK(count(g) == it.size(), "partition");                         // nessun file perso o duplicato
        std::set<size_t> seen; for (auto& x : g) for (auto i : x) seen.insert(i);
        CHECK(seen.size() == it.size(), "partition");
        CHECK(g.size() <= std::max<size_t>(n, 1) || n == 1, "partition");
        CHECK(g.size() <= n, "partition");
    }
    CHECK(res::partition(it, 3).size() == 3, "partition");                 // tre generi -> tre gruppi
    CHECK(res::partition(it, 5).size() == 5, "partition");                 // gruppi piu' grandi si dividono
    CHECK(res::genre_of("/x/y/Posta.EML", nullptr, 0) == "eml", "partition");
    const uint8_t elf[4] = {0x7f, 'E', 'L', 'F'};
    CHECK(res::genre_of("/usr/bin/prog", elf, 4) == "elf", "partition");
}

static void test_train() {
    std::mt19937_64 rng(7);
    std::map<std::string, std::vector<uint8_t>> files;
    std::vector<res::PartItem> items;
    const char* genre[] = {"eml", "html", "log"};
    for (int g = 0; g < 3; g++) {
        std::vector<std::string> lex;                                   // vocabolario proprio del genere
        for (int w = 0; w < 400; w++) { std::string x; for (int k = 0; k < 6 + (int)(rng() % 6); k++) x += (char)('a' + rng() % 26); lex.push_back(x); }
        for (int f = 0; f < 40; f++) {
            std::string c;
            while (c.size() < 12000) c += lex[rng() % lex.size()] + (rng() % 9 ? " " : "\n");
            std::string name = std::string("/m/") + genre[g] + "/f" + std::to_string(f) + "." + genre[g];
            files[name] = std::vector<uint8_t>(c.begin(), c.end());
            items.push_back({name, c.size(), genre[g]});
        }
    }
    TrainCfg tc; tc.partitions = 3; tc.cap = 8192; tc.min_part_bytes = 1000;
    std::vector<std::string> notes; int ticks = 0;
    auto got = train_partitions(items, tc, "t", [&](const std::string& p) { return files.at(p); }, [&] { ticks++; }, notes);
    CHECK(got.size() == 3, "tre generi, tre dizionari (trovati %zu)", got.size());
    for (auto& d : got) { CHECK(d.dict.size() <= 8192 && d.dict.size() > 16, "dimensione %zu", d.dict.size()); CHECK(d.gain >= 3.0, "guadagno %.1f", d.gain); }
    CHECK(ticks > 0, "cortesia");
    // contenuti casuali senza struttura comune: nessun dizionario utile
    std::map<std::string, std::vector<uint8_t>> rnd; std::vector<res::PartItem> ri;
    for (int f = 0; f < 30; f++) { std::vector<uint8_t> v(20000); for (auto& b : v) b = (uint8_t)rng(); rnd["/r/" + std::to_string(f)] = v; ri.push_back({"/r/" + std::to_string(f), v.size(), "-"}); }
    notes.clear();
    auto none = train_partitions(ri, tc, "r", [&](const std::string& p) { return rnd.at(p); }, [] {}, notes);
    CHECK(none.empty(), "dati casuali: nessun dizionario (trovati %zu)", none.size());
    // troppo pochi file
    std::vector<res::PartItem> few(items.begin(), items.begin() + 3);
    notes.clear();
    CHECK(train_partitions(few, tc, "f", [&](const std::string& p) { return files.at(p); }, [] {}, notes).empty(), "pochi file");
    CHECK(!notes.empty(), "motivo registrato");
}

// Dedup gerarchica: il piano deve riprodurre le liste originali (appiattendo i nodi) e rispettare i limiti del formato.
static hfs_ref_info mkref(uint64_t id, uint32_t len = 4096) { hfs_ref_info r{}; r.id = id; r.len = len; r.kind = HFS_REF_CHUNK; return r; }
static void check_plan(const std::vector<std::vector<hfs_ref_info>>& files, const SeqPlan& P, const char* what) {
    // 1. rigioca le operazioni come il kernel: vettori di simboli, ogni operazione sostituisce [start, start+count)
    std::vector<std::vector<uint32_t>> v(files.size());
    std::map<std::pair<uint8_t, uint64_t>, uint32_t> idx;
    for (uint32_t i = 0; i < P.syms.size(); i++) if (P.syms[i].node < 0) idx[{P.syms[i].kind, P.syms[i].id}] = i;
    for (size_t f = 0; f < files.size(); f++) for (auto& r : files[f]) v[f].push_back(idx.at({(uint8_t)r.kind, r.id}));
    std::vector<uint32_t> nodesym(P.nodes.size());
    for (uint32_t i = 0; i < P.syms.size(); i++) if (P.syms[i].node >= 0) nodesym[P.syms[i].node] = i;
    std::map<uint64_t, uint32_t> exist_node;                      // sequenze gia' nel volume sostituite dal piano
    for (uint32_t n = 0; n < P.nodes.size(); n++) if (P.nodes[n].existing) { exist_node[P.nodes[n].existing] = n; nodesym[n] = idx.at({HFS_REF_SEQ, P.nodes[n].existing}); }
    for (auto& op : P.ops) {
        auto& L = v[op.file];
        CHECK(op.count >= 2 && op.start + op.count <= L.size(), "%s: operazione fuori dai limiti", what);
        if (op.count < 2 || op.start + op.count > L.size()) return;
        CHECK(std::vector<uint32_t>(L.begin() + op.start, L.begin() + op.start + op.count) == P.nodes[op.node].kids, "%s: la corsa non e' quella del nodo", what);
        L.erase(L.begin() + op.start + 1, L.begin() + op.start + op.count);
        L[op.start] = nodesym[op.node];
    }
    CHECK(v == P.final_lists, "%s: le liste finali non coincidono con il rigioco", what);
    // 2. appiattisce e confronta con l'originale
    std::function<void(uint32_t, std::vector<uint64_t>&)> flat = [&](uint32_t s, std::vector<uint64_t>& out) {
        if (P.syms[s].node < 0) {
            if (P.syms[s].kind == HFS_REF_CHUNK) { out.push_back(P.syms[s].id); return; }
            auto e = exist_node.find(P.syms[s].id);
            if (e == exist_node.end()) { out.push_back(~P.syms[s].id); return; }       // sequenza opaca
            for (auto k : P.nodes[e->second].kids) flat(k, out);
            return;
        }
        for (auto k : P.nodes[P.syms[s].node].kids) flat(k, out);
    };
    for (size_t f = 0; f < files.size(); f++) {
        std::vector<uint64_t> got, want;
        for (auto s : v[f]) flat(s, got);
        for (auto& r : files[f]) flat(idx.at({(uint8_t)r.kind, r.id}), want);
        CHECK(got == want, "%s: file %zu appiattito diverso dall'originale", what, f);
    }
    for (auto& n : P.nodes) {
        CHECK(n.kids.size() >= 2 && n.kids.size() <= HFS_SEQ_MAX_REFS, "%s: figli %zu", what, n.kids.size());
        if (n.existing) continue;
        CHECK(n.depth >= 1 && n.depth <= HFS_SEQ_MAX_DEPTH, "%s: profondita' %u", what, n.depth);
        uint64_t l = 0; unsigned d = 0;
        for (auto k : n.kids) { l += P.syms[k].len; d = std::max<unsigned>(d, P.syms[k].depth); }
        CHECK(l == n.len && d + 1 == n.depth, "%s: lunghezza o profondita' del nodo incoerenti", what);
    }
}

static void test_seqdedup() {
    // tre copie di 300 chunk, un file che ne riusa una parte, uno diverso
    std::vector<std::vector<hfs_ref_info>> files(5);
    for (int c = 0; c < 3; c++) for (uint64_t i = 1; i <= 300; i++) files[c].push_back(mkref(i));
    for (uint64_t i = 50; i < 200; i++) files[3].push_back(mkref(i));
    for (uint64_t i = 1000; i < 1100; i++) files[3].push_back(mkref(i));
    for (uint64_t i = 5000; i < 5100; i++) files[4].push_back(mkref(i));
    auto P = seq_plan(files);
    check_plan(files, P, "copie");
    CHECK(!P.nodes.empty() && P.net() > 0, "attesi nodi con guadagno (nodi %zu, netto %lld)", P.nodes.size(), (long long)P.net());
    CHECK(P.refs_after < P.refs_before / 2, "i riferimenti devono almeno dimezzarsi (%llu -> %llu)", (unsigned long long)P.refs_before, (unsigned long long)P.refs_after);
    bool deep = false; for (auto& n : P.nodes) if (n.depth >= 2) deep = true;
    CHECK(deep, "con 3 copie da 300 chunk deve nascere un secondo livello");
    CHECK(P.final_lists[0] == P.final_lists[1] && P.final_lists[1] == P.final_lists[2], "le tre copie devono avere la stessa lista finale");
    CHECK(P.final_lists[0].size() <= 2, "una copia di 300 chunk deve ridursi a pochissimi riferimenti (%zu)", P.final_lists[0].size());
    // niente da fare: tutti diversi
    std::vector<std::vector<hfs_ref_info>> uniq(4);
    uint64_t n = 1; for (auto& f : uniq) for (int i = 0; i < 200; i++) f.push_back(mkref(n++));
    auto Q = seq_plan(uniq);
    CHECK(Q.nodes.empty() && Q.ops.empty(), "chunk tutti diversi: nessun nodo");
    // sequenza esistente come simbolo opaco + un file che la ripete nel mezzo
    std::vector<std::vector<hfs_ref_info>> mix(3);
    for (int c = 0; c < 3; c++) {
        for (uint64_t i = 0; i < 40; i++) mix[c].push_back(mkref(9000 + c * 100 + i));
        hfs_ref_info s{}; s.id = 77; s.len = 400000; s.kind = HFS_REF_SEQ; s.depth = 2; mix[c].push_back(s);
        for (uint64_t i = 1; i <= 60; i++) mix[c].push_back(mkref(i));
    }
    auto M = seq_plan(mix);
    check_plan(mix, M, "misto");
    CHECK(M.nodes.size() >= 1, "il blocco comune [seq 77, 60 chunk] va fattorizzato");
    // riuso di sequenze esistenti: S1 = chunk 1..60 (id 11), S2 = chunk 61..120 (id 12), T = [S1, S2] (id 13, profondita' 2)
    {
        std::vector<SeqKnown> kn(3);
        kn[0].id = 11; kn[0].len = 60 * 4096; kn[0].depth = 1; for (uint64_t i = 1; i <= 60; i++) kn[0].kids.push_back(mkref(i));
        kn[1].id = 12; kn[1].len = 60 * 4096; kn[1].depth = 1; for (uint64_t i = 61; i <= 120; i++) kn[1].kids.push_back(mkref(i));
        auto sref = [](uint64_t id, uint8_t d) { hfs_ref_info r{}; r.id = id; r.len = 60 * 4096; r.kind = HFS_REF_SEQ; r.depth = d; return r; };
        kn[2].id = 13; kn[2].len = 120 * 4096; kn[2].depth = 2; kn[2].kids = {sref(11, 1), sref(12, 1)}; kn[2].kids[1].id = 12;
        std::vector<std::vector<hfs_ref_info>> fl(4);
        fl[0] = {sref(13, 2)};                                                  // il file che ha gia' T
        for (uint64_t i = 1; i <= 120; i++) fl[1].push_back(mkref(i));          // copia grezza di tutto: deve diventare T (via S1, S2)
        for (uint64_t i = 1; i <= 60; i++) fl[2].push_back(mkref(i));           // solo S1, con code diverse
        for (uint64_t i = 900; i < 910; i++) fl[2].push_back(mkref(i));
        for (uint64_t i = 3000; i < 3050; i++) fl[3].push_back(mkref(i));      // senza relazione
        // un file con S1 (i primi 60 chunk) non e' T: prima 40 chunk diversi
        auto Pk = seq_plan(fl, SeqOpts{}, kn);
        check_plan(fl, Pk, "riuso");
        CHECK(Pk.final_lists[1].size() == 1, "la copia grezza di 120 chunk deve ridursi a un riferimento (%zu)", Pk.final_lists[1].size());
        CHECK(Pk.final_lists[1] == Pk.final_lists[0], "e coincidere con la lista del file che ha gia' T");
        CHECK(Pk.final_lists[2].size() == 11, "S1 + 10 chunk (%zu)", Pk.final_lists[2].size());
        CHECK(Pk.final_lists[3].size() == 50, "file estraneo intatto");
        unsigned created = 0; for (auto& n : Pk.nodes) if (!n.existing) created++;
        CHECK(created == 0 && Pk.reused_nodes == 3, "nessun nodo nuovo, tre sequenze esistenti riusate (nuovi %u, riusati %llu)", created, (unsigned long long)Pk.reused_nodes);
        // sotto la soglia di figli: nessun riuso
        SeqOpts hi; hi.min_reuse_kids = 100;
        auto Ph = seq_plan(fl, hi, kn);
        CHECK(Ph.reused_nodes == 0, "con soglia 100 niente riuso");
    }
    // profondita' massima: copie molto lunghe (3000 chunk) -> 89*89 > 3000 ma i nodi restano entro 4 livelli
    std::vector<std::vector<hfs_ref_info>> big(4);
    for (auto& f : big) for (uint64_t i = 1; i <= 24000; i++) f.push_back(mkref(i, 4096));
    auto B = seq_plan(big);
    check_plan(big, B, "grandi");
    CHECK(B.final_lists[0].size() <= 40, "una copia da 24000 chunk deve ridursi a pochi riferimenti (%zu)", B.final_lists[0].size());
    CHECK(B.final_lists[0] == B.final_lists[3], "copie uguali, liste uguali");
}

// Scala del planner: molti file con lunghe successioni comuni (copie, versioni): tempo e memoria per riferimento.
static void test_seqdedup_scale() {
    std::mt19937_64 g(5);
    std::vector<std::vector<hfs_ref_info>> files(60);
    std::vector<std::vector<uint64_t>> bases(6);
    uint64_t next = 1;
    for (auto& b : bases) for (int i = 0; i < 8000; i++) b.push_back(next++);
    size_t total = 0;
    for (size_t f = 0; f < files.size(); f++) {
        auto& b = bases[f % bases.size()];
        for (int i = 0; i < 8000; i++) {
            if (g() % 100 < 3) files[f].push_back(mkref(next++));       // 3% di chunk propri
            files[f].push_back(mkref(b[i]));
        }
        total += files[f].size();
    }
    struct rusage r0, r1; getrusage(RUSAGE_SELF, &r0);
    auto t0 = std::chrono::steady_clock::now();
    auto P = seq_plan(files);
    double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    getrusage(RUSAGE_SELF, &r1);
    double mb = (r1.ru_maxrss - r0.ru_maxrss) / 1024.0;
    printf("planner: %zu riferimenti, %.2f s, +%.0f MB (%.0f byte/rif), nodi %zu, riferimenti dopo %llu\n", total, dt, mb, mb * 1048576 / total, P.nodes.size(), (unsigned long long)P.refs_after);
    CHECK(dt < 60, "il planner e' troppo lento (%.1f s)", dt);
    CHECK(P.refs_after < total / 3, "con 10 copie per base i riferimenti devono ridursi molto (%llu -> %llu)", (unsigned long long)total, (unsigned long long)P.refs_after);
    CHECK(mb * 1048576 / total < 160, "memoria per riferimento oltre la stima di 96 byte (%.0f)", mb * 1048576 / total);
}

// Volume finto per seq_run: liste di riferimenti e sequenze, con SEQ_APPLY che si comporta come il kernel.
struct FakeVolume {
    struct Seq { uint32_t len = 0; uint8_t depth = 1; std::vector<hfs_ref_info> kids; };
    std::map<uint64_t, std::vector<hfs_ref_info>> files;
    std::map<uint64_t, Seq> seqs;
    uint64_t next_seq = 100;
    std::set<uint64_t> busy;                                   // file che rifiutano SEQ_APPLY
    mutable uint64_t applies = 0;
    hfs_ioc_stat stats(uint64_t ino) const { hfs_ioc_stat s{}; s.ino = ino; s.gen = 7; return s; }
    mutable uint64_t biggest_page = 0;
    std::vector<hfs_ref_info> file_refs_page(uint64_t ino, uint64_t skip, uint32_t max, uint64_t* total) const {
        const auto& L = files.at(ino);
        if (total) *total = L.size();
        uint64_t from = std::min<uint64_t>(skip, L.size()), n = std::min<uint64_t>({max, L.size() - from, 4096});
        biggest_page = std::max(biggest_page, n);
        return {L.begin() + (long)from, L.begin() + (long)(from + n)};
    }
    std::vector<hfs_ref_info> seq_read(uint64_t id, hfs_ioc_seq_read* q = nullptr) const {
        const Seq& s = seqs.at(id);
        if (q) { q->len = s.len; q->depth = s.depth; }
        return s.kids;
    }
    void flat(const hfs_ref_info& r, std::vector<uint64_t>& out) const {
        if (r.kind == HFS_REF_CHUNK) { out.push_back(r.id); return; }
        for (auto& k : seqs.at(r.id).kids) flat(k, out);
    }
    std::vector<uint64_t> content(uint64_t ino) const { std::vector<uint64_t> v; for (auto& r : files.at(ino)) flat(r, v); return v; }
    uint32_t seq_apply(uint64_t ino, uint64_t, std::vector<hfs_seq_op>& ops, int* = nullptr) {
        ++applies;
        if (busy.count(ino)) throw std::runtime_error("file in uso");
        auto& L = files.at(ino);
        uint32_t done = 0;
        for (auto& op : ops) {
            std::vector<hfs_ref_info> run(L.begin() + op.start, L.begin() + op.start + op.count);
            uint64_t id = op.seq_id;
            if (!id) {
                Seq s; s.kids = run; for (auto& r : run) { s.len += r.len; s.depth = std::max<uint8_t>(s.depth, uint8_t((r.kind == HFS_REF_SEQ ? r.depth : 0) + 1)); }
                id = next_seq++; seqs[id] = s; op.out_id = (uint32_t)id;
            } else {
                std::vector<uint64_t> a, b; for (auto& r : run) flat(r, a); for (auto& r : seqs.at(id).kids) flat(r, b);
                if (a != b) throw std::runtime_error("successione diversa");
                op.out_id = (uint32_t)id;
            }
            hfs_ref_info r{}; r.id = id; r.kind = HFS_REF_SEQ; r.len = seqs[id].len; r.depth = seqs[id].depth;
            L.erase(L.begin() + op.start + 1, L.begin() + op.start + op.count); L[op.start] = r; ++done;
        }
        return done;
    }
    uint64_t total_refs() const { uint64_t n = 0; for (auto& [i, f] : files) n += f.size(); return n; }
};

static FakeVolume copies(unsigned n, uint64_t len) {
    FakeVolume v;
    for (uint64_t ino = 1; ino <= n; ino++) for (uint64_t i = 1; i <= len; i++) v.files[ino].push_back(mkref(i));
    return v;
}

// Simulazione e applicazione sullo stesso volume, a parita' di passate, devono dare gli stessi conti.
static void sim_vs_apply(const FakeVolume& start, const std::vector<uint64_t>& inos, SeqRunOpts o, const char* what) {
    FakeVolume a = start, b = start;
    o.apply = false; auto S = seq_run(a, inos, o);
    o.apply = true;  auto A = seq_run(b, inos, o);
    CHECK(a.applies == 0 && a.files.size() == start.files.size() && a.total_refs() == start.total_refs() && a.seqs.size() == start.seqs.size(), "%s: la simulazione ha scritto", what);
    for (auto& [ino, f] : start.files) CHECK(a.content(ino) == start.content(ino) && b.content(ino) == start.content(ino), "%s: contenuto del file %llu cambiato", what, (unsigned long long)ino);
    CHECK(S.refs_after <= S.refs_before, "%s: riferimenti finali simulati fuori scala (%llu)", what, (unsigned long long)S.refs_after);
    CHECK(S.refs_after == A.refs_after && A.refs_after == b.total_refs(), "%s: riferimenti finali: simulati %llu, applicati %llu, reali %llu", what,
          (unsigned long long)S.refs_after, (unsigned long long)A.refs_after, (unsigned long long)b.total_refs());
    CHECK(S.net == A.net, "%s: guadagno simulato %lld, applicato %lld", what, (long long)S.net, (long long)A.net);
    CHECK(S.planned_nodes == A.planned_nodes && A.planned_nodes == b.seqs.size() - start.seqs.size(), "%s: nodi: simulati %llu, applicati %llu, creati %zu", what,
          (unsigned long long)S.planned_nodes, (unsigned long long)A.planned_nodes, b.seqs.size() - start.seqs.size());
    CHECK(S.ops == A.ops, "%s: operazioni: simulate %llu, applicate %llu", what, (unsigned long long)S.ops, (unsigned long long)A.ops);
}

static void test_seqrun_dryrun() {
    const std::vector<uint64_t> three{1, 2, 3};
    for (uint64_t batch : {240u, 160u}) {                      // il caso della roadmap: un lotto, poi due con un file a cavallo
        FakeVolume v = copies(3, 80);
        SeqRunOpts o; o.batch_refs = batch;
        auto R = seq_run(v, three, o);
        CHECK(R.batches >= (batch == 240 ? 1u : 2u) && R.refs_before == 240, "lotti %llu", (unsigned long long)R.batches);
        CHECK(R.refs_after == 3 && R.planned_nodes == 1 && R.net == 1820, "lotto %llu: finali %llu, nodi %llu, netto %lld", (unsigned long long)batch,
              (unsigned long long)R.refs_after, (unsigned long long)R.planned_nodes, (long long)R.net);
        CHECK(v.applies == 0 && !R.partial, "la simulazione non scrive");
        sim_vs_apply(copies(3, 80), three, o, batch == 240 ? "un lotto" : "due lotti");
    }
    SeqRunOpts o;
    o.batch_refs = 80;  sim_vs_apply(copies(3, 80), three, o, "lotti da un file");
    o.batch_refs = 160;
    {   // file unici
        FakeVolume v; uint64_t n = 1; for (uint64_t ino = 1; ino <= 4; ino++) for (int i = 0; i < 80; i++) v.files[ino].push_back(mkref(n++));
        auto R = seq_run(v, {1, 2, 3, 4}, o);
        CHECK(R.refs_after == 320 && R.net == 0 && R.planned_nodes == 0, "file unici: %llu %lld", (unsigned long long)R.refs_after, (long long)R.net);
        sim_vs_apply(v, {1, 2, 3, 4}, o, "file unici");
    }
    {   // copie parziali, molti lotti
        FakeVolume v; std::vector<uint64_t> inos;
        for (uint64_t ino = 1; ino <= 12; ino++) {
            inos.push_back(ino);
            for (uint64_t i = 1; i <= 100; i++) v.files[ino].push_back(mkref(i <= 40 + ino * 5 ? i : 10000 * ino + i));
        }
        o.batch_refs = 250; sim_vs_apply(v, inos, o, "copie parziali");
        o.batch_refs = 160;
    }
    {   // sequenza gia' presente
        FakeVolume v = copies(2, 80); FakeVolume::Seq s; s.len = 80 * 4096; s.depth = 1; for (uint64_t i = 1; i <= 80; i++) s.kids.push_back(mkref(i));
        v.seqs[5] = s; hfs_ref_info r{}; r.id = 5; r.kind = HFS_REF_SEQ; r.len = s.len; r.depth = 1; v.files[3] = {r};
        sim_vs_apply(v, three, o, "sequenza esistente");
    }
    {   // un file oltre il tetto del lotto
        FakeVolume v = copies(2, 80); for (uint64_t i = 1; i <= 400; i++) v.files[3].push_back(mkref(i));
        auto R = seq_run(v, three, o);
        CHECK(R.windowed_files >= 1 && R.windows >= 3 && R.peak_batch_refs <= 160 && !R.deferred, "file grande a finestre: %llu file, %llu finestre, picco %llu",
              (unsigned long long)R.windowed_files, (unsigned long long)R.windows, (unsigned long long)R.peak_batch_refs);
        sim_vs_apply(v, three, o, "file oltre il tetto");
    }
    {   // un file molto oltre il tetto, fatto di una parte che si ripete: le finestre successive riusano le sequenze delle prime
        FakeVolume v; for (int r = 0; r < 100; r++) for (uint64_t i = 1; i <= 100; i++) v.files[1].push_back(mkref(i));
        FakeVolume before = v;
        SeqRunOpts p; p.batch_refs = 500; p.apply = true;
        auto R = seq_run(v, {1}, p);
        CHECK(v.content(1) == before.content(1), "contenuto cambiato dalle finestre");
        CHECK(R.windowed_files >= 1 && R.peak_batch_refs <= 500 && R.refs_after == v.total_refs() && R.refs_after < 200,
              "finestre: %llu, picco %llu, riferimenti %llu -> %llu", (unsigned long long)R.windows, (unsigned long long)R.peak_batch_refs,
              (unsigned long long)R.refs_before, (unsigned long long)R.refs_after);
        p.apply = false; p.mem_bytes = 16384;                  // in simulazione il file non sta nel tetto: rinviato con il motivo
        FakeVolume w = before; auto S = seq_run(w, {1}, p);
        CHECK(S.deferred == 1 && S.reasons.size() == 1 && S.reasons[0].second.find("riprende") != std::string::npos && !S.ops, "rinvio con motivo e ripresa");
    }
    {   // fallimento parziale: il file 1 rifiuta, i conti riportano solo il riuscito
        FakeVolume v = copies(3, 80); v.busy = {1};
        o.apply = true; o.batch_refs = 240;
        auto R = seq_run(v, three, o);
        CHECK(R.failed_files >= 1 && R.refs_after == v.total_refs() && R.refs_after == 82, "falliti %llu, finali %llu", (unsigned long long)R.failed_files, (unsigned long long)R.refs_after);
        CHECK(R.net == (240 - 82) * 12 - (64 + 80 * 12) && R.planned_ops >= R.ops, "netto %lld, pianificate %llu, riuscite %llu", (long long)R.net,
              (unsigned long long)R.planned_ops, (unsigned long long)R.ops);
        o.apply = false;
    }
    {   // stato simulato oltre il tetto di memoria: risultato dichiarato parziale
        FakeVolume v = copies(3, 80); SeqRunOpts p; p.batch_refs = 160; p.mem_bytes = 64;
        auto R = seq_run(v, three, p);
        CHECK(R.partial && R.refs_after <= R.refs_before, "atteso un risultato parziale");
    }
}

// Ridisposizione: un file in uso al momento dello scambio e' un rinvio, gli altri errori restano errori.
static void test_layout_deferred() {
    char tmpl[] = "/tmp/hfs-layout-XXXXXX";
    CHECK(mkdtemp(tmpl) != nullptr, "cartella temporanea");
    const std::string dir = tmpl, path = dir + "/prog", stg = dir + "/.hyperfs-staging/9.tmp";
    { std::ofstream f(path, std::ios::binary); for (int i = 0; i < 3 * 4096 + 10; i++) f.put(char(i * 7)); }
    for (int err : {EBUSY, ESTALE, EIO, 0}) {
        bool copied = false;
        auto r = apply_layout([&](const std::string& s) {
            std::ifstream a(path, std::ios::binary), b(s, std::ios::binary);
            copied = std::string(std::istreambuf_iterator<char>(a), {}) == std::string(std::istreambuf_iterator<char>(b), {});
            if (err) throw CtlError(err, "SWAP_LEAF");
        }, dir, path, 9, {2, 0});
        CHECK(copied, "l'appoggio deve essere una copia fedele (errore %d: %s)", err, r.why.c_str());
        CHECK(r.applied == (err == 0) && r.deferred == (err == EBUSY || err == ESTALE), "errore %d: applicato %d, rinviato %d", err, r.applied, r.deferred);
        CHECK(::access(stg.c_str(), F_OK) != 0, "appoggio non rimosso (errore %d)", err);
    }
    ::unlink(path.c_str()); ::rmdir((dir + "/.hyperfs-staging").c_str()); ::rmdir(dir.c_str());
}

// Tetto all'archivio simulato: oltre la quota si tengono solo le impronte; i conti restano gli stessi.
static void test_store_cap() {
    auto a = rnd(300000, 11), b = rnd(300000, 12);
    ChunkStore free_, cap; cap.max_payload = 100000;
    ArchiveStats s1, s2;
    free_.add(a, s1); free_.add(b, s1);
    auto ra = cap.add(a, s2), rb = cap.add(b, s2);
    CHECK(s1.stored == s2.stored && s1.new_chunks == s2.new_chunks, "conti diversi con il tetto (%llu/%llu)", (unsigned long long)s1.stored, (unsigned long long)s2.stored);
    CHECK(!ra.complete && !rb.complete && cap.payload_bytes() <= 100000, "tetto non rispettato (%llu)", (unsigned long long)cap.payload_bytes());
    cap.release(ra); cap.release(rb);
    CHECK(cap.payload_bytes() == 0 && cap.chunk_count() == 0, "rilascio");
}

// Ripresa della dedup gerarchica: un risultato parziale non chiude il lavoro (R-F29).
static void test_seq_resume() {
    const std::vector<uint64_t> three{1, 2, 3};
    FakeVolume v = copies(3, 80);
    SeqRunOpts o; o.batch_refs = 160; o.mem_bytes = 64;
    auto R = seq_run(v, three, o);
    CHECK(R.partial && R.deferred == 0, "atteso parziale senza rinvii (partial %d, rinviati %llu)", R.partial, (unsigned long long)R.deferred);
    SeqSchedule s;
    const uint64_t sig = 42;
    CHECK(s.due(sig, 1, 64), "il primo giro si fa");
    s.finished(sig, 1, 64, R);
    CHECK(!s.why.empty(), "motivo registrato");
    CHECK(s.due(sig, 2, 64), "il risultato parziale va ripreso al primo giro utile");
    // memoria sempre insufficiente: l'attesa raddoppia fino al massimo, niente tentativi continui
    unsigned runs = 0;
    for (uint64_t p = 2; p < 1000; p++) if (s.due(sig, p, 64)) { ++runs; s.finished(sig, p, 64, R); }
    CHECK(runs >= 10 && runs <= 25, "tentativi in 1000 periodi: %u", runs);
    // la memoria cresce, senza riavvio: si riprende subito e si finisce
    s.finished(sig, 1000, 64, R);
    CHECK(!s.due(sig, 1001, 64) && s.due(sig, 1001, 8u << 20), "con piu' memoria si anticipa");
    o.mem_bytes = 8u << 20;
    auto C = seq_run(v, three, o);
    CHECK(!C.partial && C.refs_after == 3, "il giro successivo termina (%llu)", (unsigned long long)C.refs_after);
    s.finished(sig, 1001, o.mem_bytes, C);
    CHECK(!s.due(sig, 1002, o.mem_bytes) && !s.due(sig, 5000, 1ull << 40) && s.why.empty(), "una scansione completa e invariata si salta");
    CHECK(s.due(sig + 1, 1002, o.mem_bytes), "se i file cambiano si rifa");
}

// Tabella dei file: oltre il tetto va a fette su disco; lo stato e la politica devono restare gli stessi.
static void test_filetable() {
    char tmpl[] = "/tmp/hfs-table-XXXXXX";
    CHECK(mkdtemp(tmpl) != nullptr, "cartella temporanea");
    const std::string dir = tmpl;
    FileTable mem, cut;
    mem.configure(0, "");
    cut.configure(64 << 10, dir, 3);                 // ~200 voci a fetta
    for (auto* t : {&mem, &cut}) t->init = [](uint64_t ino, Tracked& x) { x.st.size = 1000 + ino; x.st.kind = Kind::Other; };
    PolicyCfg pol; pol.idle_periods = 3; pol.window = 4;
    std::mt19937 g(3);
    auto path = [](uint64_t ino) { return "/inesistente/d" + std::to_string(ino % 17) + "/file con spazi\n a capo " + std::to_string(ino); };
    std::set<uint64_t> alive;
    for (uint64_t i = 1; i <= 3000; i++) alive.insert(i);
    uint64_t next = 3001;
    for (int period = 0; period < 8; period++) {
        if (period == 3) for (uint64_t i = 1; i <= 3000; i += 5) alive.erase(i);          // cancellati
        if (period == 5) for (int i = 0; i < 9000; i++) alive.insert(next++);              // cresce: piu' fette
        for (auto* t : {&mem, &cut}) { t->begin_scan(); for (uint64_t i : alive) t->seen(i, path(i)); t->end_scan(); }
        for (int e = 0; e < 500; e++) { uint64_t ino = 1 + g() % 3000; if (!alive.count(ino)) continue; bool w = g() % 4 == 0; mem.touch(ino, w, 5000); cut.touch(ino, w, 5000); }
        std::map<uint64_t, std::string> a, b;
        mem.for_each([&](uint64_t i, Tracked& x) { end_period(x.st, pol); if (x.st.idle >= 3) x.st.archived = true; a[i] = FileTable::line_of(i, x); });
        cut.for_each([&](uint64_t i, Tracked& x) { end_period(x.st, pol); if (x.st.idle >= 3) x.st.archived = true; b[i] = FileTable::line_of(i, x); });
        CHECK(a.size() == alive.size() && a == b, "periodo %d: tabella a fette diversa (%zu, %zu, %zu vivi)", period, a.size(), b.size(), alive.size());
        CHECK(cut.size() == alive.size(), "conteggio %llu", (unsigned long long)cut.size());
    }
    CHECK(!mem.sharded() && cut.sharded() && cut.shards() > 8, "fette %u", cut.shards());
    CHECK(cut.peak_loaded() < 1000, "in memoria al piu' una fetta (%llu voci)", (unsigned long long)cut.peak_loaded());
    const uint64_t probe = *alive.rbegin();
    CHECK(cut.path_of(probe) == path(probe) && cut.path_of(1) == "", "ricerca di una voce");
    uint64_t ino; Tracked back;
    CHECK(FileTable::parse(FileTable::line_of(7, Tracked{}) + "x", ino, back) && ino == 7 && back.path == "x", "formato dello stato");
}

// Un file puo' svuotarsi fra la scansione e il caricamento del lotto (troncato da un'applicazione): lista vuota.
static void test_seq_emptied() {
    std::vector<hfs_ref_info> L;
    for (uint64_t i = 1; i <= 80; i++) { hfs_ref_info r{}; r.kind = HFS_REF_CHUNK; r.id = i; r.len = 4096; L.push_back(r); }
    auto P = seq_plan({L, {}, L});
    CHECK(P.final_lists.size() == 3 && P.final_lists[1].empty() && P.refs_before == 160, "lista vuota nel lotto");
}

static void test_numa_assign() {
    std::vector<Trained> t(5);
    uint64_t b[5] = {900, 100, 500, 400, 300};
    for (int i = 0; i < 5; i++) t[i].bytes = b[i];
    assign_nodes(t, 2);
    uint64_t w[2] = {0, 0};
    for (auto& x : t) { CHECK(x.node == 0 || x.node == 1, "nodo fuori scala %d", x.node); w[x.node] += x.bytes; }
    CHECK(w[0] + w[1] == 2200 && (w[0] > w[1] ? w[0] - w[1] : w[1] - w[0]) <= 900, "pesi sbilanciati %llu/%llu", (unsigned long long)w[0], (unsigned long long)w[1]);
    std::vector<Trained> one(2); assign_nodes(one, 1);
    CHECK(one[0].node == -1, "con un solo nodo nessun suggerimento");
}
// Due famiglie di file con vocabolari diversi e la stessa estensione: il tipo non le distingue, il contenuto si'.
static void test_cluster() {
    std::vector<std::vector<uint8_t>> data;
    std::mt19937 g(5);
    std::vector<std::string> vocab[2];
    for (auto& v : vocab)
        for (int i = 0; i < 400; i++) { std::string w; for (int j = 0; j < 8; j++) w += (char)('a' + g() % 26); v.push_back(w + " "); }
    for (int f = 0; f < 400; f++) {
        std::string s;
        while (s.size() < 6000) s += vocab[(f / 7) % 2][g() % 400];
        data.emplace_back(s.begin(), s.end());
    }
    std::vector<std::string_view> views;
    std::vector<std::string> keys;
    std::vector<uint64_t> sizes;
    for (auto& d : data) { views.emplace_back((const char*)d.data(), d.size()); keys.push_back("eml"); sizes.push_back(d.size()); }
    auto co = clu::make_corpus(views);
    CHECK(clu::enough(co), "corpus di prova troppo piccolo");
    std::vector<int> one(co.cs.size(), 0);
    auto km = clu::kmeans(co.cs, co.train);
    CHECK(km == clu::kmeans(co.cs, co.train), "k-means non ripetibile");
    auto best = clu::refine(co, km);
    uint64_t plain = clu::eval_test(co, clu::Dicts{}, nullptr);
    uint64_t single = clu::eval_test(co, clu::train_dicts(co.cs, co.train, one, 1), nullptr);
    auto ds = clu::train_dicts(co.cs, co.train, best, clu::K);
    uint64_t grouped = clu::eval_test(co, ds, nullptr);
    CHECK(ds.bytes > 0 && ds.bytes <= clu::BUDGET, "dizionari %zu byte", ds.bytes);
    CHECK(single < plain && grouped < plain, "nessun guadagno: %llu %llu %llu", (unsigned long long)plain, (unsigned long long)single, (unsigned long long)grouped);
    fprintf(stderr, "raggruppamento: senza %llu, uno %llu, gruppi %llu byte\n", (unsigned long long)plain, (unsigned long long)single, (unsigned long long)grouped);
}

// base64: ricostruzione identica per larghezze, fine riga e resti diversi; cio' che non e' canonico non si tocca.
static void test_formats() {
    fmt::Registry reg;
    int found = 0;
    for (size_t n : {1u, 2000u, 2001u, 2002u, 57000u})
        for (uint32_t width : {60u, 76u})
            for (uint32_t eol : {1u, 2u}) {
                auto bin = rnd(n, (unsigned)(n + width + eol));
                uint32_t recipe[2] = {width, eol};
                std::vector<uint8_t> enc(fmt::b64::encoded_size(n, width, eol));
                CHECK(fmt::b64::join(bin.data(), n, recipe, enc.data(), enc.size()) == enc.size(), "lunghezza codificata");
                std::string mail = "Subject: x\r\n\r\n" + std::string(enc.begin(), enc.end()) + "--fine\n";
                reg.verified_parts((const uint8_t*)mail.data(), mail.size(), [&](const hfs_fmt_part& p) {
                    found++;
                    CHECK(p.data_len == n && !memcmp(p.data, bin.data(), n), "contenuto decodificato diverso (%zu %u %u)", n, width, eol);
                });
            }
    CHECK(found == 16, "tratti riconosciuti %d, attesi 16", found);
    std::string bad(76, 'A');
    std::string text;
    for (int i = 0; i < 40; i++) text += bad + "\n";
    text += "QR==\n";                          // bit di riempimento non nulli: la ricodifica darebbe "QQ=="
    int parts = 0;
    reg.verified_parts((const uint8_t*)text.data(), text.size(), [&](const hfs_fmt_part&) { parts++; });
    CHECK(parts == 0, "un tratto non canonico e' stato accettato");
    CHECK(reg.identify((const uint8_t*)"ciao mondo\n", 11) == "testo", "testo non riconosciuto");
}

// MP3: frame coerenti si', firma isolata, ID3 davanti ad altro e dati casuali no.
static void test_mp3() {
    std::vector<uint8_t> f;
    for (int i = 0; i < 4; i++) { std::vector<uint8_t> x(417); x[0] = 0xff, x[1] = 0xfb, x[2] = 0x90; f.insert(f.end(), x.begin(), x.end()); }
    const char* t = nullptr;
    CHECK(fmt::mp3::probe(f.data(), f.size(), &t) == 85, "frame mp3 non riconosciuti");
    CHECK(!fmt::mp3::probe(f.data(), 500, &t), "due soli frame accettati");
    std::vector<uint8_t> tag = {'I', 'D', '3', 3, 0, 0, 0, 0, 0, 20};
    tag.resize(30);
    auto g = tag;
    g.insert(g.end(), f.begin(), f.end());
    CHECK(fmt::mp3::probe(g.data(), g.size(), &t) == 95, "ID3 piu' frame non riconosciuti");
    tag.insert(tag.end(), {'f', 'L', 'a', 'C', 0, 0});
    CHECK(!fmt::mp3::probe(tag.data(), tag.size(), &t), "ID3 davanti a FLAC preso per mp3");
    for (unsigned seed = 1; seed <= 2000; seed++) {
        auto r = rnd(4096, seed);
        r[0] = 0xff, r[1] = 0xfb;
        CHECK(!fmt::mp3::probe(r.data(), r.size(), &t), "dati casuali presi per mp3 (seme %u)", seed);
    }
}

int main() {
    test_mp3();
    test_formats();
    test_cluster();
    test_seqdedup(); test_seqrun_dryrun(); test_layout_deferred(); test_store_cap(); test_seq_resume(); test_filetable(); test_seq_emptied(); test_seqdedup_scale(); test_numa_assign(); test_cdc(); test_store(); test_policy(); test_groups(); test_launch();
    if (failures) { fprintf(stderr, "%d controlli falliti\n", failures); return 1; }
    test_partition();
    test_train();
    printf("UNITTEST_OK\n");
    return 0;
}

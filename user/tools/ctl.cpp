#include <chrono>
// hyperfs-ctl: riga di comando sopra hfs::Control.
#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <map>
#include <cerrno>
#include <csetjmp>
#include <csignal>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/fs.h>
#include <random>
#include <fcntl.h>
#include <memory>
#include <string>
#include <vector>
#include "hyperfs_ctl.hpp"
#include "compactor.hpp"
#include <unordered_set>
#include "relayout.hpp"
#include "packer.hpp"
#include "resources.hpp"

using namespace hfs;
static const char* const kTypes[] = {"?", "OPEN", "OPEN_EXEC", "MMAP_EXEC", "READ", "WRITE", "READAHEAD", "CLOSE"};

static int usage() {
    fprintf(stderr,
        "uso: hyperfs-ctl <punto-di-montaggio> <comando> ...\n"
        "  info | telemetry on|off | events [da] | stats <file> | class <file> <n>\n"
        "  swap <file> <file-appoggio> | promote <file> | drop-cache <file>\n"
        "  pack [--no-dict] [--base64] [--hex] <file> | unpack <file>  archiviazione/ripristino (foglia PACKED)\n"
        "  refs <file> [-v] | seq-factor <file> <inizio> <n> [seq]   riferimenti di primo livello / fattorizzazione in sequenza\n"
        "  dict-train <etichetta> <file>...   addestra e registra un dizionario (campioni a misura di chunk)\n"
        "  resize [<MiB>]   ridimensiona il volume montato (senza argomento: tutto il dispositivo)\n  scrub [--snapshot <id>] [--step <blocchi>]\n        quota-set user|group <id> <blk-soft> <blk-hard> <ino-soft> <ino-hard> | quota-get user|group <id> | quota-report\n        tree-layout [--apply [--batch N]]   frammentazione delle foglie del B-tree / riordino fisico\n        dict-add <file-dizionario> [etichetta] [nodo-numa] | dict-list | dict-del <id> | dict-get <id> <file>\n"
        "  compact [--min-dead <percento>] [--max-seg <n>] [--dry-run]   compatta i segmenti con molto spazio morto\n"
        "  recompress [--dict <id>] [--max <n>] [--min-gain <percento>] [--force]   ricomprime i chunk con i dizionari (stesso contenuto)\n");
    return 2;
}

static sigjmp_buf g_jb;

int main(int argc, char** argv) try {
    if (argc < 3) return usage();
    Control c(argv[1]);
    std::string cmd = argv[2];
    auto path = [&](int i) { if (argc <= i) throw std::runtime_error("manca un argomento"); return std::string(argv[i]); };
    if (cmd == "info") {
        auto i = c.info();
        printf("generazione %llu  blocchi %llu (liberi %llu, in attesa %llu, usati %llu) da %u byte\n",
               (unsigned long long)i.gen, (unsigned long long)i.total_blocks, (unsigned long long)i.free_blocks,
               (unsigned long long)i.pending_blocks, (unsigned long long)i.used_blocks, i.block_size);
        printf("telemetria %s  eventi emessi %llu  persi %llu\n", i.telemetry ? "attiva" : "spenta",
               (unsigned long long)i.ev_next, (unsigned long long)i.ev_dropped);
        printf("supporto: %s%s\n", i.profile_measured ? "misurato" : "non misurato", i.rotational ? ", rotante" : "");
        printf("media: %s; discard %s: %llu run (%llu blocchi), %llu errori; fstrim %llu blocchi\n", i.media == 1 ? "HDD" : i.media == 2 ? "SSD" : "?", i.discard_on ? "attivo" : "spento",
               (unsigned long long)i.discard_runs, (unsigned long long)i.discard_blocks, (unsigned long long)i.discard_fail, (unsigned long long)i.trim_blocks);
        printf("letture di chunk: %llu, salti %llu, distanza totale %llu blocchi\n", (unsigned long long)i.rd_chunks, (unsigned long long)i.rd_seeks, (unsigned long long)i.rd_seek_blocks);
        printf("PACKED: %llu file, %llu chunk (%llu riferimenti), %llu byte decompressi, %llu memorizzati\n", (unsigned long long)i.packed_files,
               (unsigned long long)i.chunks, (unsigned long long)i.chunk_refs, (unsigned long long)i.chunk_raw_bytes, (unsigned long long)i.chunk_stored_bytes);
        printf("sequenze condivise: %llu (%llu riferimenti)\n", (unsigned long long)i.seqs, (unsigned long long)i.seq_refs);
        printf("dizionari: %u (%llu byte)\n", i.dicts, (unsigned long long)i.dict_bytes);
        printf("cache dizionari: %llu byte, %llu caricati, %llu espulsi\n", (unsigned long long)i.dcache_bytes,
               (unsigned long long)i.dcache_load, (unsigned long long)i.dcache_evict);
        printf("decompressione: %u spazi di lavoro su %u, %llu attese\n", i.zws_alloc, i.zws_max, (unsigned long long)i.zws_waits);
        if (i.repaired) printf("nodi riparati dalla copia dal montaggio: %llu\n", (unsigned long long)i.repaired);
        printf("B-tree: %llu nodi, %u livelli; riserva dinamica dei metadati: %llu blocchi (massimo %llu)\n", (unsigned long long)i.tree_nodes, i.tree_height, (unsigned long long)i.meta_resv, (unsigned long long)i.meta_resv_peak);
        printf("prenotati per pagine sporche: %llu blocchi; scritture rifiutate per spazio: %llu\n", (unsigned long long)i.resv_blocks, (unsigned long long)i.resv_fail);
        printf("chunk decompressi: %llu decompressioni; cache %llu byte, %llu successi, %llu mancati, %llu espulsi\n", (unsigned long long)i.decomp,
               (unsigned long long)i.cc_bytes, (unsigned long long)i.cc_hits, (unsigned long long)i.cc_miss, (unsigned long long)i.cc_evict);
    } else if (cmd == "telemetry") {
        c.telemetry(path(3) == "on");
    } else if (cmd == "events") {
        uint64_t since = argc > 3 ? strtoull(argv[3], nullptr, 0) : 0, dropped = 0;
        for (;;) {
            auto v = c.events(since, 1024, &dropped);
            for (auto& e : v)
                printf("%llu %llu.%09llu ino=%llu gen=%llu %s off=%llu len=%u pid=%u comm=%08x\n", (unsigned long long)e.seq,
                       (unsigned long long)(e.ns / 1000000000), (unsigned long long)(e.ns % 1000000000), (unsigned long long)e.ino,
                       (unsigned long long)e.gen, e.type < 8 ? kTypes[e.type] : "?", (unsigned long long)e.off, e.len, e.pid, e.comm_hash);
            if (v.size() < 1024) break;
        }
        printf("prossimo=%llu persi=%llu\n", (unsigned long long)since, (unsigned long long)dropped);
    } else if (cmd == "stats") {
        auto s = c.stats(Control::ino_of(path(3)));
        printf("ino %llu gen %llu foglia %u classe %u aperto %u\nletture %llu (%llu byte) scritture %llu (%llu byte) aperture %llu esecuzioni %llu da disco %llu\n",
               (unsigned long long)s.ino, (unsigned long long)s.gen, s.leaf_type, s.class_id, s.open_count, (unsigned long long)s.reads,
               (unsigned long long)s.bytes_read, (unsigned long long)s.writes, (unsigned long long)s.bytes_written,
               (unsigned long long)s.opens, (unsigned long long)s.execs, (unsigned long long)s.disk_reads);
    } else if (cmd == "class") {
        c.set_class(Control::ino_of(path(3)), (uint32_t)atoi(path(4).c_str()));
    } else if (cmd == "swap") {
        auto ino = Control::ino_of(path(3));
        c.swap_leaf(ino, c.stats(ino).gen, Control::ino_of(path(4)));
    } else if (cmd == "pack") {
        int at = 3;
        bool nodict = false, base64 = false, hex = false;
        for (;; at++) {
            if (path(at) == "--no-dict") nodict = true;
            else if (path(at) == "--base64") base64 = true;
            else if (path(at) == "--hex") hex = true;
            else break;
        }
        std::string f = path(at);
        std::unique_ptr<DictSet> ds;
        if (!nodict) ds = DictSet::load(c);
        uint64_t span = 16u << 20;
        if (const char* e = getenv("HYPERFS_PACK_SPAN_KB")) span = strtoull(e, nullptr, 0) << 10;     // prove: campate piccole
        auto ino = Control::ino_of(f);
        auto r = pack_file(c, f, ino, ds.get(), span, 3, 0.05, {}, false, base64, hex);
        printf("archiviato: %zu chunk (%u nuovi, %u gia' presenti), %llu byte di file, %llu byte nuovi memorizzati, %u campate\n", r.chunks,
               r.new_chunks, r.dedup_chunks, (unsigned long long)r.file_bytes, (unsigned long long)r.stored_bytes, r.spans);
    } else if (cmd == "snap-create") {
        auto s = c.snap_create(path(3));
        printf("snapshot %u '%s' creato (radice %llu, generazione %llu)\n", s.id, path(3).c_str(), (unsigned long long)s.root_blocknr, (unsigned long long)s.root_gen);
    } else if (cmd == "snap-delete") {
        std::string a = path(3); uint32_t id = 0;
        for (auto& s : c.snap_list()) if (a == std::to_string(s.id) || a == (const char*)s.name) id = s.id;
        if (!id) throw std::runtime_error("snapshot inesistente: " + a);
        c.snap_delete(id);
        printf("snapshot %u eliminato\n", id);
    } else if (cmd == "snap-list") {
        auto v = c.snap_list();
        for (auto& s : v) printf("%u\t%s\tradice %llu\tgenerazione %llu\tcreato %llu\n", s.id, (const char*)s.name, (unsigned long long)s.root_blocknr,
                                 (unsigned long long)s.root_gen, (unsigned long long)(s.created_ns / 1000000000ULL));
        printf("%zu snapshot\n", v.size());
    } else if (cmd == "trim") {
        int fd = ::open(argv[1], O_RDONLY | O_DIRECTORY);
        if (fd < 0) { perror("open"); return 1; }
        struct fstrim_range r{}; r.len = ~0ull;
        if (ioctl(fd, FITRIM, &r) != 0) { perror("FITRIM"); return 1; }
        printf("scartati %llu byte\n", (unsigned long long)r.len);
        ::close(fd);
    } else if (cmd == "pack-stage") {
        // pack-stage <file> <campate> [campata_KiB]: archivia solo le prime campate (non finali) e si ferma: prova dello stato intermedio
        std::string f = path(3);
        unsigned n = (unsigned)atoi(path(4).c_str());
        uint64_t span = (argc > 5 ? strtoull(argv[5], nullptr, 0) : 8192) << 10;
        auto ino = Control::ino_of(f);
        auto ds = DictSet::load(c);
        uint64_t size = file_size(f), off = 0;
        for (unsigned i = 0; i < n && off + span < size; i++) {
            auto plan = make_pack_plan(read_range(f, off, span), 3, 0.05, ds.get());
            uint64_t gen = off == 0 ? c.stats(ino).gen : 0;
            auto r = c.pack_span(ino, gen, off, true, plan.chunks, plan.data);
            printf("campata %u: offset %llu, %zu chunk (%u nuovi, %u gia' presenti)\n", i + 1, (unsigned long long)off, plan.chunks.size(), r.new_chunks, r.dedup_chunks);
            off += span;
        }
        printf("archiviati a campate %llu byte su %llu; il file resta PLAIN\n", (unsigned long long)off, (unsigned long long)size);
    } else if (cmd == "pack-abort") {
        c.pack_abort(Control::ino_of(path(3)));
    } else if (cmd == "pack-lie") {
        // prova negativa: il piano e' calcolato sul contenuto di un ALTRO file; il kernel deve rifiutare (EILSEQ)
        std::string f = path(3), donor = path(4);
        auto plan = make_pack_plan(read_whole_file(donor));
        auto ino = Control::ino_of(f);
        try { c.pack(ino, c.stats(ino).gen, plan.chunks, plan.data); printf("ERRORE: il kernel ha accettato un piano falso\n"); return 3; }
        catch (const CtlError& e) { printf("rifiutato come previsto: %s\n", e.code().message().c_str()); return e.code().value() == EILSEQ ? 0 : 4; }
    } else if (cmd == "mmaptouch") {
        // mmaptouch <file> <byte>: file sparso della dimensione indicata, scrive un byte per pagina via mmap;
        // le pagine che danno SIGBUS (volume pieno) si contano. Nessuna pagina accettata deve poi andare persa.
        struct sigaction sa{}; sa.sa_handler = [](int) { siglongjmp(g_jb, 1); }; sa.sa_flags = SA_NODEFER;
        sigaction(SIGBUS, &sa, nullptr);
        size_t len = (size_t)strtoull(path(4).c_str(), nullptr, 0);
        int fd = open(path(3).c_str(), O_RDWR | O_CREAT, 0644);
        struct stat fst{}; if (fd >= 0) fstat(fd, &fst);
        if (fd < 0 || ((size_t)fst.st_size != len && ftruncate(fd, (off_t)len) != 0)) throw std::runtime_error("apertura o ftruncate fallita");
        char* m = (char*)mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (m == MAP_FAILED) throw std::runtime_error("mmap fallita");
        volatile uint64_t ok = 0, bus = 0; volatile size_t o;
        for (o = 0; o < len; o += 4096) {
            if (sigsetjmp(g_jb, 1) == 0) { m[o] = (char)(o / 4096 % 251 + 1); ok++; } else bus++;
        }
        int rc = msync(m, len, MS_SYNC), er = errno;
        printf("pagine scritte %llu, SIGBUS %llu, msync %s (errno %d)\n", (unsigned long long)ok, (unsigned long long)bus, rc == 0 ? "ok" : "ERRORE", rc == 0 ? 0 : er);
        munmap(m, len); close(fd);
    } else if (cmd == "mmapverify") {
        // mmapverify <file> <byte>: conta le pagine con il byte scritto da mmaptouch (dopo rimontaggio)
        size_t len = (size_t)strtoull(path(4).c_str(), nullptr, 0);
        int fd = open(path(3).c_str(), O_RDONLY); if (fd < 0) throw std::runtime_error("apertura fallita");
        uint64_t good = 0; char b;
        for (size_t o = 0; o < len; o += 4096)
            if (pread(fd, &b, 1, (off_t)o) == 1 && b == (char)(o / 4096 % 251 + 1)) good++;
        printf("pagine con il contenuto atteso %llu\n", (unsigned long long)good);
        close(fd);
    } else if (cmd == "readrand") {
        // readrand <cpu> <seed> <file...>: legge ogni file a blocchi da 4 KiB in ordine casuale (accesso casuale)
        cpu_set_t set; CPU_ZERO(&set); CPU_SET(atoi(path(3).c_str()), &set);
        sched_setaffinity(0, sizeof(set), &set);
        std::mt19937_64 rng(strtoull(path(4).c_str(), nullptr, 0));
        uint64_t total = 0; char buf[4096];
        for (int i = 5; i < argc; i++) {
            int fd = open(argv[i], O_RDONLY); if (fd < 0) continue;
            off_t sz = lseek(fd, 0, SEEK_END);
            std::vector<off_t> blk; for (off_t o = 0; o < sz; o += 4096) blk.push_back(o);
            std::shuffle(blk.begin(), blk.end(), rng);
            for (auto o : blk) { ssize_t n = pread(fd, buf, sizeof buf, o); if (n > 0) total += (uint64_t)n; }
            close(fd);
        }
        printf("letti %llu byte in ordine casuale\n", (unsigned long long)total);
    } else if (cmd == "readcpu") {
        // readcpu <cpu> <file...>: legge i file restando sulla CPU indicata (prova dell'affinita' NUMA)
        cpu_set_t set; CPU_ZERO(&set); CPU_SET(atoi(path(3).c_str()), &set);
        if (sched_setaffinity(0, sizeof(set), &set) != 0) throw std::runtime_error("sched_setaffinity fallita");
        uint64_t total = 0;
        for (int i = 4; i < argc; i++) total += read_whole_file(argv[i]).size();
        printf("letti %llu byte sulla CPU %s\n", (unsigned long long)total, argv[3]);
    } else if (cmd == "dict-train") {
        // dict-train <etichetta> [--size B] [--partitions N] <file...>
        std::string label = path(3);
        size_t cap = res::max_dict_bytes(); unsigned parts = 1;
        std::vector<std::string> names;
        for (int i = 4; i < argc; i++) {
            std::string o = argv[i];
            if (o == "--size") cap = std::min<size_t>((size_t)strtoull(path(++i).c_str(), nullptr, 0), res::max_dict_bytes());
            else if (o == "--partitions") parts = (unsigned)atoi(path(++i).c_str());
            else names.push_back(o);
        }
        if (names.empty() || parts == 0) throw std::runtime_error("servono dei file di esempio e almeno una partizione");
        std::vector<std::vector<uint8_t>> files;
        std::vector<res::PartItem> items;
        for (auto& n : names) {
            files.push_back(read_whole_file(n));
            items.push_back({n, files.back().size(), res::genre_of(n, files.back().data(), files.back().size())});
        }
        auto groups = res::partition(items, parts);
        for (size_t g = 0; g < groups.size(); g++) {
            std::vector<std::vector<uint8_t>> sub;
            for (auto i : groups[g]) sub.push_back(files[i]);
            std::string lab = groups.size() > 1 ? label + "-p" + std::to_string(g + 1) : label;
            try {
                auto d = train_dict(sub, cap);
                auto r = c.dict_add(d, lab);
                printf("dizionario %u (%zu byte, %zu file)%s\n", r.id, d.size(), sub.size(), r.existed ? " gia' presente" : " creato");
            } catch (const std::runtime_error& e) {       // partizione troppo piccola: si salta, le altre proseguono
                if (groups.size() == 1) throw;
                printf("partizione %zu (%zu file) saltata: %s\n", g + 1, sub.size(), e.what());
            }
        }
    } else if (cmd == "resize") {
        // resize [<MiB>]: senza argomento usa tutto il dispositivo
        uint64_t mib = argc > 3 ? strtoull(argv[3], nullptr, 0) : 0;
        printf("blocchi: %llu\n", (unsigned long long)c.resize(mib * 256));
    } else if (cmd == "scrub") {
        // scrub [--snapshot <id>] [--step <blocchi>]: rilegge dal disco tutto cio' che ha un checksum; codice 1 se trova errori
        hfs_ioc_scrub io{}; io.max_blocks = 4096;
        for (int a = 3; a < argc; a++) { std::string s = argv[a]; if (s == "--snapshot" && a + 1 < argc) io.snap_id = (uint32_t)atoi(argv[++a]); else if (s == "--step" && a + 1 < argc) io.max_blocks = (uint32_t)atoi(argv[++a]); }
        std::vector<hfs_scrub_err> errs; uint64_t blocks = 0, nodes = 0, data = 0, chunks = 0, dicts = 0, errors = 0, skipped = 0, steps = 0, repaired = 0;
        for (;;) {
            io = c.scrub_step(io, errs); steps++;
            blocks += io.blocks; nodes += io.nodes; data += io.data_blocks; chunks += io.chunks; dicts += io.dicts; errors += io.errors; skipped += io.skipped; repaired += io.repaired;
            if (io.done) break;
            io.from_obj = io.next_obj; io.from_off = io.next_off; io.from_type = io.next_type;
        }
        static const char* names[] = {"?", "nodo", "dati", "chunk", "dizionario", "superblocco", "tabella-snapshot", "lettura"};
        for (auto& e : errs) printf("ERRORE %s blocco %llu oggetto %llu offset %llu\n", names[e.type < 8 ? e.type : 0], (unsigned long long)e.block, (unsigned long long)e.obj, (unsigned long long)e.off);
        printf("scrub: %llu passi, %llu blocchi letti, %llu nodi, %llu blocchi dati, %llu chunk, %llu dizionari, %llu saltati, %llu errori, %llu riparati\n", (unsigned long long)steps, (unsigned long long)blocks, (unsigned long long)nodes,
               (unsigned long long)data, (unsigned long long)chunks, (unsigned long long)dicts, (unsigned long long)skipped, (unsigned long long)errors, (unsigned long long)repaired);
        if (errors) return 1;
    } else if (cmd == "quota-set") {
        // quota-set user|group <id> <blocchi-soft> <blocchi-hard> <inode-soft> <inode-hard>; blocchi con suffisso K/M/G = byte
        auto size = [](const std::string& v) { char* e; uint64_t n = strtoull(v.c_str(), &e, 0); uint64_t mul = *e == 'K' ? 1024 : *e == 'M' ? 1048576 : *e == 'G' ? 1073741824 : 0; return mul ? (n * mul + 4095) / 4096 : n; };
        if (argc < 9) throw std::runtime_error("uso: quota-set user|group <id> <blk-soft> <blk-hard> <ino-soft> <ino-hard>");
        std::string k = argv[3];
        if (k != "user" && k != "group") throw std::runtime_error("tipo: user o group");
        hfs_ioc_quota q{}; q.kind = k == "group"; q.id = (uint32_t)strtoul(argv[4], nullptr, 0);
        q.blk_soft = size(argv[5]); q.blk_hard = size(argv[6]); q.ino_soft = strtoull(argv[7], nullptr, 0); q.ino_hard = strtoull(argv[8], nullptr, 0);
        c.quota_set(q);
    } else if (cmd == "quota-get" || cmd == "quota-report") {
        auto show = [](const hfs_ioc_quota& q) {
            printf("%s %u: blocchi %llu (soft %llu, hard %llu), inode %llu (soft %llu, hard %llu)%s", q.kind ? "gruppo" : "utente", q.id,
                   (unsigned long long)q.blk_used, (unsigned long long)q.blk_soft, (unsigned long long)q.blk_hard,
                   (unsigned long long)q.ino_used, (unsigned long long)q.ino_soft, (unsigned long long)q.ino_hard, q.over_soft ? " OLTRE IL SOFT" : "");
            if (q.over_soft) printf(" (grazia %llu s)", (unsigned long long)q.grace_left_s);
            printf("\n");
        };
        if (cmd == "quota-get") {
            if (argc < 5) throw std::runtime_error("uso: quota-get user|group <id>");
            show(c.quota_get(std::string(argv[3]) == "group", (uint32_t)strtoul(argv[4], nullptr, 0)));
        } else for (auto& q : c.quota_list()) show(q);
    } else if (cmd == "tree-layout") {
        // tree-layout [--apply [--batch N]]: misura la frammentazione delle foglie del B-tree; con --apply le riordina
        bool apply = false; uint32_t batch = 20000;
        for (int a = 3; a < argc; a++) { std::string s = argv[a]; if (s == "--apply") apply = true; else if (s == "--batch" && a + 1 < argc) batch = (uint32_t)atoi(argv[++a]); }
        auto show = [&](const char* t, const hfs_ioc_tree_layout& m) {
            printf("%s: %llu foglie in %llu sequenze contigue (%.1f%% frammentazione), distanza media fra foglie consecutive %.1f blocchi, %llu nodi\n", t,
                   (unsigned long long)m.leaves, (unsigned long long)m.runs, m.leaves ? 100.0 * (double)(m.runs - (m.runs ? 1 : 0)) / (double)m.leaves : 0.0,
                   m.leaves > 1 ? (double)m.seek_blocks / (double)(m.leaves - 1) : 0.0, (unsigned long long)m.nodes);
        };
        auto a0 = c.tree_measure(); show("prima", a0);
        if (apply) {
            auto t0 = std::chrono::steady_clock::now();
            uint64_t moved = c.tree_relayout(batch);
            printf("foglie spostate: %llu (%.2f s)\n", (unsigned long long)moved, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
            show("dopo", c.tree_measure());
        }
    } else if (cmd == "dict-add") {
        auto r = c.dict_add(read_whole_file(path(3)), argc > 4 ? argv[4] : "", argc > 5 ? atoi(argv[5]) : -1);
        printf("dizionario %u%s\n", r.id, r.existed ? " gia' presente" : " creato");
    } else if (cmd == "dict-list") {
        for (auto& d : c.dict_list())
            printf("%u  %u byte  chunk %u  DictID %u  creato %llu  nodo %d  '%.24s'\n", d.id, d.size, d.refs, d.zdict_id, (unsigned long long)(d.created_ns / 1000000000), (int)d.node, (const char*)d.label);
    } else if (cmd == "dict-del") {
        c.dict_del((uint32_t)atoi(path(3).c_str()));
    } else if (cmd == "dict-get") {
        auto b = c.dict_read((uint32_t)atoi(path(3).c_str()));
        FILE* f = fopen(path(4).c_str(), "wb"); if (!f) throw std::runtime_error("apertura fallita"); fwrite(b.data(), 1, b.size(), f); fclose(f);
    } else if (cmd == "recompress") {
        int only = -1; unsigned maxn = ~0u; double mg = 3.0; bool force = false;
        for (int i = 3; i < argc; i++) {
            std::string o = argv[i];
            if (o == "--dict") only = atoi(path(++i).c_str());
            else if (o == "--max") maxn = (unsigned)atoi(path(++i).c_str());
            else if (o == "--force") force = true;
            else if (o == "--min-gain") mg = atof(path(++i).c_str());
            else throw std::runtime_error("opzione sconosciuta: " + o);
        }
        auto ds = DictSet::load(c);
        uint64_t since = 0, seen = 0, done = 0, before = 0, after = 0; unsigned fails = 0;
        for (;;) {
            auto v = c.chunk_list(since);
            for (auto& ci : v) {
                if (done >= maxn) break;
                seen++;
                if (ci.codec != HFS_CODEC_ZSTD) continue;
                auto raw = c.chunk_read(ci.id);
                uint16_t used = 0;
                std::vector<uint8_t> z;
                if (only >= 0) {
                    DictSet tmp;                                 // solo il dizionario richiesto (puntatori presi in prestito)
                    for (auto& e : ds->v) if (e.id == only) tmp.v.push_back(e);
                    z = zstd_best(raw, 3, &tmp, &used);
                    tmp.v.clear();
                } else z = zstd_best(raw, 3, ds.get(), &used);
                if (used == ci.dict_id || (!force && z.size() >= ci.comp_len * (1.0 - mg / 100.0))) continue;
                try { auto r = c.chunk_recomp(ci.id, used, HFS_CODEC_ZSTD, z); before += r.old_comp_len; after += z.size(); done++; }
                catch (const CtlError& e) { fails++; if (fails < 5) fprintf(stderr, "chunk %llu: %s\n", (unsigned long long)ci.id, e.what()); }
            }
            if (!since || done >= maxn) break;
        }
        printf("chunk visti %llu, ricompressi %llu, errori %u, byte %llu -> %llu\n", (unsigned long long)seen, (unsigned long long)done, fails,
               (unsigned long long)before, (unsigned long long)after);
    } else if (cmd == "layout" || cmd == "relayout") {
        // layout|relayout [--dry-run] [--min-jump P] [--near KiB] <file>...: i file, nell'ordine dato, sono un gruppo di lettura
        RelayoutOpts o; std::vector<uint64_t> inos; std::vector<std::vector<uint64_t>> groups;
        std::unordered_set<uint64_t> placed; o.placed = &placed;
        for (int i = 3; i < argc; i++) {
            std::string a = argv[i];
            if (a == "--") { groups.push_back(std::move(inos)); inos.clear(); }
            else if (a == "--dry-run") o.dry = true;
            else if (a == "--min-jump") o.min_jump_pct = atof(path(++i).c_str());
            else if (a == "--near") o.near_bytes = strtoull(path(++i).c_str(), nullptr, 0) << 10;
            else inos.push_back(Control::ino_of(a));
        }
        groups.push_back(std::move(inos));        // i gruppi sono separati da "--"; i chunk condivisi restano al primo gruppo che li sistema
        if (cmd == "layout") o.dry = true;
        RelayoutResult r;
        size_t nseq = 0;
        for (auto& g : groups) { nseq += group_sequence(c, g).size(); relayout_group(c, g, o, r); }
        struct { size_t size() const { return n; } size_t n; } seq{nseq};
        printf("gruppo: %zu file, %zu chunk; salti %llu -> %llu (%.1f%% -> %.1f%%); spostati %llu chunk (%llu byte), saltati %llu\n", r.files, seq.size(),
               (unsigned long long)r.jumps_before, (unsigned long long)r.jumps_after, seq.size() > 1 ? 100.0 * r.jumps_before / (seq.size() - 1) : 0.0,
               seq.size() > 1 ? 100.0 * r.jumps_after / (seq.size() - 1) : 0.0, (unsigned long long)r.moved, (unsigned long long)r.bytes, (unsigned long long)r.skipped);
    } else if (cmd == "compact") {
        double mind = 25.0; unsigned maxseg = ~0u; bool dry = false;
        for (int i = 3; i < argc; i++) {
            std::string o = argv[i];
            if (o == "--min-dead") mind = atof(path(++i).c_str());
            else if (o == "--max-seg") maxseg = (unsigned)atoi(path(++i).c_str());
            else if (o == "--dry-run") dry = true;
            else throw std::runtime_error("opzione sconosciuta: " + o);
        }
        CompactOpts o; o.min_dead = mind; o.max_seg = maxseg; o.dry = dry;
        auto r = compact(c, o);
        printf("segmenti %zu, spazio %llu byte, morto %llu (%.1f%%), candidati (>= %.0f%% morto) %zu\n", r.segments, (unsigned long long)r.alloc,
               (unsigned long long)r.dead, r.dead_pct(), mind, r.candidates);
        if (!dry)
            printf("spostati %llu chunk (%llu byte), saltati %llu, blocchi usati %llu -> %llu (liberati %lld)\n", (unsigned long long)r.moved, (unsigned long long)r.bytes,
                   (unsigned long long)r.skipped, (unsigned long long)r.used_before, (unsigned long long)r.used_after, (long long)r.used_before - (long long)r.used_after);
    } else if (cmd == "recomp-lie") {
        // prova negativa: si offre per il primo chunk un contenuto compresso DIVERSO; il kernel deve rifiutare (EILSEQ)
        uint64_t since = 0; auto v = c.chunk_list(since, 1);
        if (v.empty()) throw std::runtime_error("nessun chunk");
        std::vector<uint8_t> fake(v[0].raw_len, 0x5a);
        std::vector<uint8_t> z(ZSTD_compressBound(fake.size()));
        size_t n = ZSTD_compress(z.data(), z.size(), fake.data(), fake.size(), 3); z.resize(n);
        try { c.chunk_recomp(v[0].id, 0, HFS_CODEC_ZSTD, z); printf("ERRORE: il kernel ha accettato una ricompressione falsa\n"); return 3; }
        catch (const CtlError& e) { printf("rifiutato come previsto: %s\n", e.code().message().c_str()); return e.code().value() == EILSEQ ? 0 : 4; }
    } else if (cmd == "refs") {
        // refs <file>: riferimenti di primo livello (chunk e sequenze condivise)
        uint64_t ino = Control::ino_of(path(3));
        uint64_t nseq = 0, nchunk = 0;
        for (auto& r : c.file_refs(ino)) {
            if (r.kind == HFS_REF_SEQ) { nseq++; printf("SEQ   %llu len=%u profondita'=%u refs=%u\n", (unsigned long long)r.id, r.len, r.depth, r.refs); }
            else { nchunk++; if (argc > 4) printf("CHUNK %016llx len=%u refs=%u\n", (unsigned long long)r.id, r.len, r.refs); }
        }
        printf("%llu chunk, %llu sequenze (primo livello)\n", (unsigned long long)nchunk, (unsigned long long)nseq);
    } else if (cmd == "seq-read") {
        hfs_ioc_seq_read q{};
        auto v = c.seq_read(strtoull(path(3).c_str(), nullptr, 0), &q);
        printf("sequenza: len=%llu profondita'=%u refs=%u figli=%u\n", (unsigned long long)q.len, q.depth, q.refs, q.nrefs);
        for (auto& r : v) printf("  %s %llu len=%u%s\n", r.kind == HFS_REF_SEQ ? "SEQ  " : "CHUNK", (unsigned long long)r.id, r.len, r.kind == HFS_REF_SEQ ? "" : "");
    } else if (cmd == "seq-factor") {
        // seq-factor <file> <inizio> <quanti> [seq_id]: raggruppa refs[inizio, inizio+quanti) in una sequenza (nuova o esistente)
        uint64_t ino = Control::ino_of(path(3));
        std::vector<hfs_seq_op> ops(1); ops[0].start = (uint32_t)strtoul(path(4).c_str(), nullptr, 0); ops[0].count = (uint32_t)strtoul(path(5).c_str(), nullptr, 0);
        ops[0].seq_id = argc > 6 ? (uint32_t)strtoul(path(6).c_str(), nullptr, 0) : 0;
        int err = 0; uint32_t done = c.seq_apply(ino, c.stats(ino).gen, ops, &err);
        printf("eseguite %u operazioni%s, sequenza %u\n", done, err ? " (rifiutata la successiva)" : "", ops[0].out_id);
    } else if (cmd == "unpack") {
        auto ino = Control::ino_of(path(3));
        c.unpack(ino, c.stats(ino).gen);
    } else if (cmd == "promote") {
        printf("foglia: %u\n", c.promote(Control::ino_of(path(3))));
    } else if (cmd == "drop-cache") {
        c.drop_cached(Control::ino_of(path(3)));
    } else return usage();
    return 0;
} catch (const std::exception& e) {
    fprintf(stderr, "hyperfs-ctl: %s\n", e.what());
    return 1;
}

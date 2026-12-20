// hyperfs-ctl: riga di comando sopra hfs::Control.
#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include "hyperfs_ctl.hpp"
#include "packer.hpp"

using namespace hfs;
static const char* const kTypes[] = {"?", "OPEN", "OPEN_EXEC", "MMAP_EXEC", "READ", "WRITE", "READAHEAD", "CLOSE"};

static int usage() {
    fprintf(stderr,
        "uso: hyperfs-ctl <punto-di-montaggio> <comando> ...\n"
        "  info | telemetry on|off | events [da] | stats <file> | class <file> <n>\n"
        "  swap <file> <file-appoggio> | promote <file> | drop-cache <file>\n"
        "  pack [--no-dict] <file> | unpack <file>     archiviazione/ripristino (foglia PACKED)\n"
        "  dict-train <etichetta> <file>...   addestra e registra un dizionario (campioni a misura di chunk)\n"
        "  dict-add <file-dizionario> [etichetta] | dict-list | dict-del <id> | dict-get <id> <file>\n"
        "  compact [--min-dead <percento>] [--max-seg <n>] [--dry-run]   compatta i segmenti con molto spazio morto\n"
        "  recompress [--dict <id>] [--max <n>] [--min-gain <percento>] [--force]   ricomprime i chunk con i dizionari (stesso contenuto)\n");
    return 2;
}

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
        printf("PACKED: %llu file, %llu chunk (%llu riferimenti), %llu byte decompressi, %llu memorizzati\n", (unsigned long long)i.packed_files,
               (unsigned long long)i.chunks, (unsigned long long)i.chunk_refs, (unsigned long long)i.chunk_raw_bytes, (unsigned long long)i.chunk_stored_bytes);
        printf("dizionari: %u (%llu byte)\n", i.dicts, (unsigned long long)i.dict_bytes);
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
        bool nodict = path(3) == "--no-dict";
        std::string f = path(nodict ? 4 : 3);
        auto content = read_whole_file(f);
        std::unique_ptr<DictSet> ds;
        if (!nodict) ds = DictSet::load(c);
        auto plan = make_pack_plan(content, 3, 0.05, ds.get());
        auto ino = Control::ino_of(f);
        auto r = c.pack(ino, c.stats(ino).gen, plan.chunks, plan.data);
        printf("archiviato: %zu chunk (%u nuovi, %u gia' presenti), %llu byte di file, %llu byte nuovi memorizzati\n", plan.chunks.size(),
               r.new_chunks, r.dedup_chunks, (unsigned long long)plan.file_bytes, (unsigned long long)r.stored_bytes);
    } else if (cmd == "pack-lie") {
        // prova negativa: il piano e' calcolato sul contenuto di un ALTRO file; il kernel deve rifiutare (EILSEQ)
        std::string f = path(3), donor = path(4);
        auto plan = make_pack_plan(read_whole_file(donor));
        auto ino = Control::ino_of(f);
        try { c.pack(ino, c.stats(ino).gen, plan.chunks, plan.data); printf("ERRORE: il kernel ha accettato un piano falso\n"); return 3; }
        catch (const CtlError& e) { printf("rifiutato come previsto: %s\n", e.code().message().c_str()); return e.code().value() == EILSEQ ? 0 : 4; }
    } else if (cmd == "dict-train") {
        std::string label = path(3);
        std::vector<std::vector<uint8_t>> files;
        for (int i = 4; i < argc; i++) files.push_back(read_whole_file(argv[i]));
        if (files.empty()) throw std::runtime_error("servono dei file di esempio");
        auto d = train_dict(files);
        auto r = c.dict_add(d, label);
        printf("dizionario %u (%zu byte)%s\n", r.id, d.size(), r.existed ? " gia' presente" : " creato");
    } else if (cmd == "dict-add") {
        auto r = c.dict_add(read_whole_file(path(3)), argc > 4 ? argv[4] : "");
        printf("dizionario %u%s\n", r.id, r.existed ? " gia' presente" : " creato");
    } else if (cmd == "dict-list") {
        for (auto& d : c.dict_list())
            printf("%u  %u byte  chunk %u  DictID %u  creato %llu  '%.24s'\n", d.id, d.size, d.refs, d.zdict_id, (unsigned long long)(d.created_ns / 1000000000), (const char*)d.label);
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
    } else if (cmd == "compact") {
        double mind = 25.0; unsigned maxseg = ~0u; bool dry = false;
        for (int i = 3; i < argc; i++) {
            std::string o = argv[i];
            if (o == "--min-dead") mind = atof(path(++i).c_str());
            else if (o == "--max-seg") maxseg = (unsigned)atoi(path(++i).c_str());
            else if (o == "--dry-run") dry = true;
            else throw std::runtime_error("opzione sconosciuta: " + o);
        }
        c.sync();                                              // chiude il segmento aperto: tutti i chunk diventano spostabili
        auto before = c.info();
        uint64_t total_moved = 0, total_bytes = 0, total_skipped = 0; unsigned segs_done = 0, passes = 0;
        for (; passes < 4; passes++) {
            auto segs = c.seg_list();
            std::map<uint64_t, uint64_t> live;                 // byte vivi per segmento
            std::map<uint64_t, std::vector<uint64_t>> members;
            uint64_t since = 0;
            do { for (auto& ch : c.chunk_list(since)) { live[ch.seg_start] += ch.comp_len; members[ch.seg_start].push_back(ch.id); } } while (since);
            struct Cand { uint64_t start, dead, alloc; };
            std::vector<Cand> cand;
            uint64_t dead_all = 0, alloc_all = 0;
            for (auto& sg : segs) {
                uint64_t alloc = (uint64_t)sg.nblocks * 4096, lv = live[sg.start];
                uint64_t dead = alloc > lv ? alloc - lv : 0;
                dead_all += dead; alloc_all += alloc;
                if (alloc && dead * 100.0 >= alloc * mind && dead >= 4096) cand.push_back({sg.start, dead, alloc});
            }
            std::sort(cand.begin(), cand.end(), [](const Cand& a, const Cand& b) { return a.dead > b.dead; });
            if (passes == 0)
                printf("segmenti %zu, spazio %llu byte, morto %llu (%.1f%%), candidati (>= %.0f%% morto) %zu\n", segs.size(), (unsigned long long)alloc_all,
                       (unsigned long long)dead_all, alloc_all ? 100.0 * dead_all / alloc_all : 0.0, mind, cand.size());
            if (dry || cand.empty() || segs_done >= maxseg) break;
            uint64_t moved_pass = 0;
            for (size_t ci = 0; ci < cand.size() && segs_done < maxseg; ci++) {
                auto& ids = members[cand[ci].start];
                for (size_t i = 0; i < ids.size(); i += 256) {
                    std::vector<uint64_t> b(ids.begin() + i, ids.begin() + std::min(ids.size(), i + 256));
                    auto m = c.chunk_move(b);
                    total_moved += m.moved; total_bytes += m.bytes_moved; total_skipped += m.skipped; moved_pass += m.moved;
                }
                segs_done++;
                if (segs_done % 16 == 0) c.sync();            // libera i segmenti svuotati: serve spazio per i successivi
            }
            c.sync();
            if (!moved_pass) break;
        }
        if (!dry) {
            auto after = c.info();
            printf("spostati %llu chunk (%llu byte), saltati %llu, blocchi usati %llu -> %llu (liberati %lld)\n", (unsigned long long)total_moved, (unsigned long long)total_bytes,
                   (unsigned long long)total_skipped, (unsigned long long)before.used_blocks, (unsigned long long)after.used_blocks,
                   (long long)before.used_blocks - (long long)after.used_blocks);
        }
    } else if (cmd == "recomp-lie") {
        // prova negativa: si offre per il primo chunk un contenuto compresso DIVERSO; il kernel deve rifiutare (EILSEQ)
        uint64_t since = 0; auto v = c.chunk_list(since, 1);
        if (v.empty()) throw std::runtime_error("nessun chunk");
        std::vector<uint8_t> fake(v[0].raw_len, 0x5a);
        std::vector<uint8_t> z(ZSTD_compressBound(fake.size()));
        size_t n = ZSTD_compress(z.data(), z.size(), fake.data(), fake.size(), 3); z.resize(n);
        try { c.chunk_recomp(v[0].id, 0, HFS_CODEC_ZSTD, z); printf("ERRORE: il kernel ha accettato una ricompressione falsa\n"); return 3; }
        catch (const CtlError& e) { printf("rifiutato come previsto: %s\n", e.code().message().c_str()); return e.code().value() == EILSEQ ? 0 : 4; }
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

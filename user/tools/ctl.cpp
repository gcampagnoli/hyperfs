// hyperfs-ctl: riga di comando sopra hfs::Control.
#include <cstdio>
#include <cstdlib>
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
        "  pack <file> | unpack <file>     archiviazione/ripristino (foglia PACKED)\n");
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
        std::string f = path(3);
        auto content = read_whole_file(f);
        auto plan = make_pack_plan(content);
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

// Client C++23 minimo per l'interfaccia ioctl del modulo (fase F4).
#pragma once
#include <functional>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>
#include <system_error>
#include <vector>
#include "hyperfs_format.h"
#include "hyperfs_ioctl.h"

namespace hfs {

struct CtlError : std::system_error {
    CtlError(int e, const std::string& what) : std::system_error(e, std::generic_category(), what) {}
};

// Descrittore di un punto qualsiasi del volume (di solito il punto di montaggio).
class Control {
    int fd_ = -1;
    template <class T> void call(unsigned long cmd, T& arg, const char* what) const {
        if (::ioctl(fd_, cmd, &arg) < 0) throw CtlError(errno, what);
    }
public:
    explicit Control(const std::string& path) {
        fd_ = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd_ < 0) throw CtlError(errno, "open " + path);
    }
    Control(const Control&) = delete;
    Control& operator=(const Control&) = delete;
    ~Control() { if (fd_ >= 0) ::close(fd_); }

    uint64_t resize(uint64_t blocks) const { hfs_ioc_resize r{}; r.blocks = blocks; call(HYPERFS_IOC_RESIZE, r, "RESIZE"); return r.blocks; }
    hfs_ioc_info info() const { hfs_ioc_info i{}; call(HYPERFS_IOC_INFO, i, "INFO"); return i; }
    void telemetry(bool on) const { uint32_t v = on; call(HYPERFS_IOC_SET_TELEMETRY, v, "SET_TELEMETRY"); }

    // Legge gli eventi a partire da `since`; aggiorna `since` con il prossimo numero.
    std::vector<hfs_event> events(uint64_t& since, uint32_t max = 1024, uint64_t* dropped = nullptr) const {
        std::vector<hfs_event> v(max);
        hfs_ioc_events q{};
        q.since = since; q.buf = reinterpret_cast<uintptr_t>(v.data()); q.max = max;
        call(HYPERFS_IOC_EVENTS, q, "EVENTS");
        v.resize(q.nret);
        since = q.next;
        if (dropped) *dropped = q.dropped;
        return v;
    }
    hfs_ioc_stat stats(uint64_t ino) const { hfs_ioc_stat s{}; s.ino = ino; call(HYPERFS_IOC_GET_STATS, s, "GET_STATS"); return s; }
    void set_class(uint64_t ino, uint32_t cls) const { hfs_ioc_class c{ino, cls, 0}; call(HYPERFS_IOC_SET_CLASS, c, "SET_CLASS"); }
    void swap_leaf(uint64_t ino, uint64_t expect_gen, uint64_t staging) const {
        hfs_ioc_swap s{ino, expect_gen, staging, 0, 0}; call(HYPERFS_IOC_SWAP_LEAF, s, "SWAP_LEAF");
    }
    uint32_t promote(uint64_t ino) const { hfs_ioc_promote p{ino, 0, 0}; call(HYPERFS_IOC_PROMOTE, p, "PROMOTE"); return p.leaf_type; }
    // Archiviazione PACKED. Il file non deve essere aperto da nessuno (neanche da noi).
    hfs_ioc_pack pack(uint64_t ino, uint64_t expect_gen, const std::vector<hfs_pack_chunk>& chunks, const std::vector<uint8_t>& data) const {
        hfs_ioc_pack p{};
        p.ino = ino; p.expect_gen = expect_gen;
        p.chunks = reinterpret_cast<uintptr_t>(chunks.data()); p.nchunks = (uint32_t)chunks.size();
        p.data = reinterpret_cast<uintptr_t>(data.data()); p.data_len = data.size();
        call(HYPERFS_IOC_PACK, p, "PACK");
        return p;
    }
    // Una campata di un file grande: offset = fine della campata precedente; part = non e' l'ultima (il file resta PLAIN).
    hfs_ioc_pack pack_span(uint64_t ino, uint64_t expect_gen, uint64_t offset, bool part, const std::vector<hfs_pack_chunk>& chunks,
                           const std::vector<uint8_t>& data) const {
        hfs_ioc_pack p{};
        p.ino = ino; p.expect_gen = expect_gen; p.offset = offset; p.flags = part ? HFS_PACK_PART : 0;
        p.chunks = reinterpret_cast<uintptr_t>(chunks.data()); p.nchunks = (uint32_t)chunks.size();
        p.data = reinterpret_cast<uintptr_t>(data.data()); p.data_len = data.size();
        call(HYPERFS_IOC_PACK, p, "PACK");
        return p;
    }
    // Scarta la parte gia' archiviata a campate (non fa nulla se non ce n'e').
    void pack_abort(uint64_t ino) const { hfs_ioc_pack p{}; p.ino = ino; p.flags = HFS_PACK_ABORT; call(HYPERFS_IOC_PACK, p, "PACK_ABORT"); }
    void unpack(uint64_t ino, uint64_t expect_gen) const { hfs_ioc_unpack u{ino, expect_gen, 0, 0}; call(HYPERFS_IOC_UNPACK, u, "UNPACK"); }
    // Quote (kind 0 = utente, 1 = gruppo; blocchi logici da 4 KiB; 0 = illimitato).
    void quota_set(hfs_ioc_quota q) const { call(HYPERFS_IOC_QUOTA_SET, q, "QUOTA_SET"); }
    hfs_ioc_quota quota_get(uint32_t kind, uint32_t id) const { hfs_ioc_quota q{}; q.kind = kind; q.id = id; call(HYPERFS_IOC_QUOTA_GET, q, "QUOTA_GET"); return q; }
    std::vector<hfs_ioc_quota> quota_list() const {
        std::vector<hfs_ioc_quota> v(4096); hfs_ioc_quota_list l{}; l.buf = reinterpret_cast<uintptr_t>(v.data()); l.max = 4096;
        call(HYPERFS_IOC_QUOTA_LIST, l, "QUOTA_LIST"); v.resize(l.nret); return v;
    }
    // Scrub: un passo da `io` (vedi hfs_ioc_scrub); `errs` riceve gli errori del passo.
    hfs_ioc_scrub scrub_step(hfs_ioc_scrub io, std::vector<hfs_scrub_err>& errs) const {
        std::vector<hfs_scrub_err> v(256); io.errbuf = reinterpret_cast<uintptr_t>(v.data()); io.nerr_max = 256;
        call(HYPERFS_IOC_SCRUB, io, "SCRUB"); v.resize(io.nerr); errs.insert(errs.end(), v.begin(), v.end()); return io;
    }
    // Disposizione fisica del B-tree: misura (tutto l'albero) o un passo di riordino da `io` (vedi hfs_ioc_tree_layout).
    hfs_ioc_tree_layout tree_layout(hfs_ioc_tree_layout io) const { call(HYPERFS_IOC_TREE_LAYOUT, io, "TREE_LAYOUT"); return io; }
    hfs_ioc_tree_layout tree_measure() const { hfs_ioc_tree_layout io{}; io.flags = HFS_TREE_MEASURE; return tree_layout(io); }
    // Riordina tutto l'albero a passi di `batch` foglie; restituisce la somma dei passi (moved/kept/leaves dell'ultimo).
    uint64_t tree_relayout(uint32_t batch, const std::function<void()>& pause = {}) const {
        hfs_ioc_tree_layout io{}; uint64_t moved = 0;
        for (unsigned guard = 0; guard < 1000000; guard++) {
            if (pause) pause();
            io.max_moves = batch; io.flags = 0; io = tree_layout(io); moved += io.moved;
            if (io.done) break;
            if (!io.moved) break;                       // niente spazio per procedere
            io.from_obj = io.next_obj; io.from_off = io.next_off; io.from_type = io.next_type;
        }
        return moved;
    }
    // Dizionari e chunk (richiedono CAP_SYS_ADMIN).
    hfs_ioc_dict_add dict_add(const std::vector<uint8_t>& d, const std::string& label, int node = -1) const {
        hfs_ioc_dict_add a{}; if (node >= 0) a.flags = HFS_DICT_F_NODE | ((uint32_t)node << 8); a.data = reinterpret_cast<uintptr_t>(d.data()); a.size = (uint32_t)d.size();
        std::strncpy(reinterpret_cast<char*>(a.label), label.c_str(), sizeof a.label - 1);
        call(HYPERFS_IOC_DICT_ADD, a, "DICT_ADD"); return a;
    }
    std::vector<hfs_dict_info> dict_list() const {
        std::vector<hfs_dict_info> v(1024); hfs_ioc_dict_list l{}; l.buf = reinterpret_cast<uintptr_t>(v.data()); l.max = 1024;
        call(HYPERFS_IOC_DICT_LIST, l, "DICT_LIST"); v.resize(l.nret); return v;
    }
    std::vector<uint8_t> dict_read(uint32_t id) const {
        std::vector<uint8_t> b(HFS_MODEL_SIZE); hfs_ioc_dict_read r{}; r.id = id; r.buf = reinterpret_cast<uintptr_t>(b.data()); r.buflen = (uint32_t)b.size();
        call(HYPERFS_IOC_DICT_READ, r, "DICT_READ"); b.resize(r.size); return b;
    }
    void dict_del(uint32_t id) const { hfs_ioc_dict_del d{id, 0}; call(HYPERFS_IOC_DICT_DEL, d, "DICT_DEL"); }
    // Chunk con id >= since; next != 0 se ce ne sono altri.
    std::vector<hfs_chunk_info> chunk_list(uint64_t& since, uint32_t max = 4096) const {
        std::vector<hfs_chunk_info> v(max); hfs_ioc_chunk_list l{}; l.since = since; l.buf = reinterpret_cast<uintptr_t>(v.data()); l.max = max;
        call(HYPERFS_IOC_CHUNK_LIST, l, "CHUNK_LIST"); v.resize(l.nret); since = l.next; return v;
    }
    std::vector<uint8_t> chunk_read(uint64_t id) const {
        std::vector<uint8_t> b(65536); hfs_ioc_chunk_read r{}; r.id = id; r.buf = reinterpret_cast<uintptr_t>(b.data()); r.buflen = (uint32_t)b.size();
        call(HYPERFS_IOC_CHUNK_READ, r, "CHUNK_READ"); b.resize(r.len); return b;
    }
    hfs_ioc_chunk_recomp chunk_recomp(uint64_t id, uint16_t dict_id, uint8_t codec, const std::vector<uint8_t>& data) const {
        hfs_ioc_chunk_recomp r{}; r.id = id; r.dict_id = dict_id; r.codec = codec; r.data = reinterpret_cast<uintptr_t>(data.data()); r.comp_len = (uint32_t)data.size();
        call(HYPERFS_IOC_CHUNK_RECOMP, r, "CHUNK_RECOMP"); return r;
    }
    // Compattamento: segmenti e spostamento di chunk. sync() fa il commit (chiude il segmento aperto, libera i vecchi).
    std::vector<hfs_seg_info> seg_list() const {
        std::vector<hfs_seg_info> all; uint64_t since = 0;
        do {
            std::vector<hfs_seg_info> v(4096); hfs_ioc_seg_list l{}; l.since = since; l.buf = reinterpret_cast<uintptr_t>(v.data()); l.max = 4096;
            call(HYPERFS_IOC_SEG_LIST, l, "SEG_LIST"); v.resize(l.nret); since = l.next;
            all.insert(all.end(), v.begin(), v.end());
        } while (since);
        return all;
    }
    // Chunk di un file PACKED nell'ordine del file, con la posizione fisica (vuoto se non e' PACKED).
    std::vector<hfs_chunk_info> file_chunks(uint64_t ino) const {
        std::vector<hfs_chunk_info> all; uint64_t skip = 0;
        for (;;) {
            std::vector<hfs_chunk_info> v(4096); hfs_ioc_file_chunks f{}; f.ino = ino; f.skip = skip; f.buf = reinterpret_cast<uintptr_t>(v.data()); f.max = 4096;
            call(HYPERFS_IOC_FILE_CHUNKS, f, "FILE_CHUNKS"); v.resize(f.nret);
            all.insert(all.end(), v.begin(), v.end()); skip += f.nret;
            if (!f.nret || skip >= f.total) break;
        }
        return all;
    }
    // Dedup gerarchica: riferimenti di primo livello di un file PACKED (chunk o sequenze).
    // Una pagina di riferimenti da `skip` (al piu' `max`, e al piu' 4096 per chiamata); `total` riceve quanti sono in tutto.
    std::vector<hfs_ref_info> file_refs_page(uint64_t ino, uint64_t skip, uint32_t max, uint64_t* total) const {
        std::vector<hfs_ref_info> v(std::min<uint32_t>(std::max<uint32_t>(max, 1), 4096)); hfs_ioc_file_chunks f{}; f.ino = ino; f.skip = skip;
        f.buf = reinterpret_cast<uintptr_t>(v.data()); f.max = (uint32_t)v.size();
        call(HYPERFS_IOC_FILE_REFS, f, "FILE_REFS"); v.resize(f.nret); if (total) *total = f.total; return v;
    }
    std::vector<hfs_ref_info> file_refs(uint64_t ino) const {
        std::vector<hfs_ref_info> all; uint64_t total = 0;
        do {
            auto v = file_refs_page(ino, all.size(), 4096, &total);
            if (v.empty()) break;
            all.insert(all.end(), v.begin(), v.end());
        } while (all.size() < total);
        return all;
    }
    // Figli di una sequenza (con profondita' e conteggio dei figli che sono sequenze).
    std::vector<hfs_ref_info> seq_read(uint64_t id, hfs_ioc_seq_read* info = nullptr) const {
        std::vector<hfs_ref_info> v(HFS_SEQ_READ_MAX); hfs_ioc_seq_read q{}; q.id = id; q.buf = reinterpret_cast<uintptr_t>(v.data()); q.max = HFS_SEQ_READ_MAX;
        call(HYPERFS_IOC_SEQ_READ, q, "SEQ_READ"); v.resize(q.nret); if (info) *info = q; return v;
    }
    // Applica fino a HFS_SEQ_OPS_MAX operazioni; ritorna quante ne ha eseguite (ops[i].out_id = sequenza). Un'operazione
    // rifiutata prima di toccare l'albero (EINVAL/E2BIG) non annulla le precedenti: *err = errno, ritorno = eseguite.
    uint32_t seq_apply(uint64_t ino, uint64_t gen, std::vector<hfs_seq_op>& ops, int* err = nullptr) const {
        hfs_ioc_seq_apply a{}; a.ino = ino; a.expect_gen = gen; a.ops = reinterpret_cast<uintptr_t>(ops.data()); a.nops = (uint32_t)ops.size();
        if (err) *err = 0;
        if (::ioctl(fd_, HYPERFS_IOC_SEQ_APPLY, &a) < 0) {
            int e = errno;
            if (a.done && (e == EINVAL || e == E2BIG) && err) { *err = e; return a.done; }
            throw CtlError(e, "SEQ_APPLY");
        }
        return a.done;
    }
    hfs_ioc_chunk_move chunk_move(const std::vector<uint64_t>& ids) const {
        hfs_ioc_chunk_move m{}; m.ids = reinterpret_cast<uintptr_t>(ids.data()); m.n = (uint32_t)ids.size();
        call(HYPERFS_IOC_CHUNK_MOVE, m, "CHUNK_MOVE"); return m;
    }
    // Snapshot (richiedono CAP_SYS_ADMIN, tranne l'elenco).
    hfs_ioc_snap snap_create(const std::string& name) const {
        hfs_ioc_snap s{}; std::strncpy(reinterpret_cast<char*>(s.name), name.c_str(), sizeof(s.name) - 1);
        call(HYPERFS_IOC_SNAP_CREATE, s, "SNAP_CREATE"); return s;
    }
    void snap_delete(uint32_t id) const { call(HYPERFS_IOC_SNAP_DELETE, id, "SNAP_DELETE"); }
    std::vector<hfs_ioc_snap> snap_list() const {
        std::vector<hfs_ioc_snap> v(48); hfs_ioc_snap_list l{}; l.buf = reinterpret_cast<uintptr_t>(v.data()); l.max = 48;
        call(HYPERFS_IOC_SNAP_LIST, l, "SNAP_LIST"); v.resize(l.nret); return v;
    }
    void sync() const { if (::syncfs(fd_) < 0) throw CtlError(errno, "syncfs"); }
    void drop_cached(uint64_t ino) const { hfs_ioc_ino i{ino}; call(HYPERFS_IOC_DROP_CACHED, i, "DROP_CACHED"); }

    static uint64_t ino_of(const std::string& path) {
        struct stat st;
        if (::lstat(path.c_str(), &st) < 0) throw CtlError(errno, "stat " + path);
        return st.st_ino;
    }
    // Stesso hash che il kernel mette nel campo comm_hash (FNV-1a 32 bit).
    static uint32_t comm_hash(std::string_view name) {
        uint32_t h = 2166136261u;
        for (unsigned char c : name) h = (h ^ c) * 16777619u;
        return h;
    }
};

} // namespace hfs

// Prepara l'archiviazione di un file per la foglia PACKED: FastCDC + BLAKE3 + zstd per chunk.
// Il kernel verifica tutto contro il contenuto del file: qui si fa solo il lavoro di calcolo.
#pragma once
#include <blake3.h>
#include <zdict.h>
#include <zstd.h>
#include <map>
#include <memory>
#include <string>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <fcntl.h>
#include <span>
#include <unistd.h>
#include <unordered_set>
#include <vector>
#include "fastcdc.hpp"
#include "hyperfs_ctl.hpp"
extern "C" {
#include "hyperfs_format.h"
}

namespace hfs {

struct PackPlan {
    std::vector<hfs_pack_chunk> chunks;
    std::vector<uint8_t> data;       // byte compressi, in ordine, solo per la prima occorrenza di ogni chunk nel file
    uint64_t file_bytes = 0, data_bytes = 0;
};

// Dizionari del volume pronti per comprimere (immutabili: l'id non cambia mai contenuto).
struct DictSet {
    struct E { uint16_t id; ZSTD_CDict* cd; };
    std::vector<E> v;
    DictSet() = default;
    DictSet(const DictSet&) = delete;
    DictSet& operator=(const DictSet&) = delete;
    ~DictSet() { for (auto& e : v) ZSTD_freeCDict(e.cd); }
    void add(uint16_t id, const std::vector<uint8_t>& bytes, int level = 3) { v.push_back({id, ZSTD_createCDict(bytes.data(), bytes.size(), level)}); }
    static std::unique_ptr<DictSet> load(const Control& c, int level = 3) {
        auto d = std::make_unique<DictSet>();
        for (auto& i : c.dict_list()) d->add((uint16_t)i.id, c.dict_read(i.id), level);
        return d;
    }
};

// Comprime un chunk con il miglior dizionario (o senza). Restituisce id usato in `used` (0 = nessuno).
inline std::vector<uint8_t> zstd_best(std::span<const uint8_t> piece, int level, const DictSet* ds, uint16_t* used) {
    std::vector<uint8_t> best(ZSTD_compressBound(piece.size())), t;
    size_t n = ZSTD_compress(best.data(), best.size(), piece.data(), piece.size(), level);
    if (ZSTD_isError(n)) n = best.size() + 1;
    best.resize(std::min(n, best.size()));
    *used = 0;
    if (ds && !ds->v.empty()) {
        ZSTD_CCtx* cc = ZSTD_createCCtx();
        t.resize(ZSTD_compressBound(piece.size()));
        for (auto& e : ds->v) {
            if (!e.cd) continue;
            size_t m = ZSTD_compress_usingCDict(cc, t.data(), t.size(), piece.data(), piece.size(), e.cd);
            if (!ZSTD_isError(m) && m < best.size() * 0.97) { best.assign(t.begin(), t.begin() + m); *used = e.id; }  // serve almeno il 3% per preferirlo
        }
        ZSTD_freeCCtx(cc);
    }
    if (n > t.size() && best.size() == 0) best.clear();
    return best;
}

// Addestra un dizionario con campioni a misura di chunk (taglio FastCDC) presi dai contenuti dati.
inline std::vector<uint8_t> train_dict(const std::vector<std::vector<uint8_t>>& files, size_t cap = 32768, size_t max_bytes = 16u << 20) {
    std::vector<uint8_t> samples; std::vector<size_t> sizes;
    uint64_t total = 0; for (auto& f : files) total += f.size();
    size_t stride = total > max_bytes ? (size_t)(total / max_bytes) + 1 : 1, k = 0;
    for (auto& f : files)
        for (auto c : cdc::split(f)) {
            if (k++ % stride) continue;
            samples.insert(samples.end(), f.begin() + c.off, f.begin() + c.off + c.len);
            sizes.push_back(c.len);
        }
    if (sizes.size() < 8) throw std::runtime_error("troppo pochi campioni per addestrare un dizionario");
    std::vector<uint8_t> d(cap);
    size_t n = ZDICT_trainFromBuffer(d.data(), d.size(), samples.data(), sizes.data(), (unsigned)sizes.size());
    if (ZDICT_isError(n)) throw std::runtime_error(std::string("addestramento fallito: ") + ZDICT_getErrorName(n));
    d.resize(n);
    return d;
}

// Guadagno percentuale (sui byte compressi, chunk FastCDC, livello 3) di un dizionario sui contenuti dati.
inline double dict_gain_pct(const std::vector<uint8_t>& dict, const std::vector<std::vector<uint8_t>>& files, int level = 3) {
    ZSTD_CDict* cd = ZSTD_createCDict(dict.data(), dict.size(), level);
    ZSTD_CCtx* cc = ZSTD_createCCtx();
    uint64_t plain = 0, with = 0;
    std::vector<uint8_t> t;
    for (auto& f : files)
        for (auto c : cdc::split(f)) {
            t.resize(ZSTD_compressBound(c.len));
            size_t a = ZSTD_compress(t.data(), t.size(), f.data() + c.off, c.len, level);
            size_t b = cd ? ZSTD_compress_usingCDict(cc, t.data(), t.size(), f.data() + c.off, c.len, cd) : a;
            if (ZSTD_isError(a)) a = c.len;
            if (ZSTD_isError(b)) b = a;
            plain += std::min<size_t>(a, c.len);
            with += std::min<size_t>(std::min(a, b), c.len);     // il pacchetto sceglie sempre il migliore dei due
        }
    ZSTD_freeCCtx(cc);
    ZSTD_freeCDict(cd);
    return plain ? 100.0 * (1.0 - (double)with / (double)plain) : 0.0;
}

inline PackPlan make_pack_plan(std::span<const uint8_t> content, int level = 3, double min_gain = 0.05, const DictSet* ds = nullptr) {
    PackPlan p;
    p.file_bytes = content.size();
    std::unordered_set<uint64_t> seen;
    for (auto c : cdc::split(content)) {
        auto piece = content.subspan(c.off, c.len);
        hfs_pack_chunk pc{};
        blake3_hasher h; blake3_hasher_init(&h);
        blake3_hasher_update(&h, piece.data(), piece.size());
        blake3_hasher_finalize(&h, pc.hash, 32);
        pc.raw_len = (uint32_t)c.len;
        uint64_t id; std::memcpy(&id, pc.hash, 8);
        if (seen.insert(id).second) {
            uint16_t used = 0;
            auto z = zstd_best(piece, level, ds, &used);
            size_t n = z.size();
            if (n && n <= (size_t)(c.len * (1.0 - min_gain))) {
                pc.codec = HFS_CODEC_ZSTD; pc.comp_len = (uint32_t)n; pc.dict_id = used;
                p.data.insert(p.data.end(), z.begin(), z.end());
            } else {
                pc.codec = HFS_CODEC_RAW; pc.comp_len = (uint32_t)c.len;
                p.data.insert(p.data.end(), piece.begin(), piece.end());
            }
            p.data_bytes += pc.comp_len;
        }
        p.chunks.push_back(pc);
    }
    return p;
}

// Stima rapida: il contenuto e' gia' compresso (o casuale)? Comprime a livello 1 quattro campioni da 16 KiB.
inline bool looks_incompressible(std::span<const uint8_t> d) {
    constexpr size_t S = 16384;
    if (d.size() < 2 * S) return false;
    size_t total = 0, comp = 0;
    for (size_t at : {size_t(0), d.size() / 3, 2 * d.size() / 3, d.size() - S}) {
        std::vector<uint8_t> z(ZSTD_compressBound(S));
        size_t n = ZSTD_compress(z.data(), z.size(), d.data() + at, S, 1);
        total += S; comp += ZSTD_isError(n) ? S : n;
    }
    return comp >= total * 0.95;
}

inline std::vector<uint8_t> read_whole_file(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) throw CtlError(errno, "open " + path);
    std::vector<uint8_t> v;
    uint8_t buf[1 << 16];
    for (;;) {
        ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0) { int e = errno; ::close(fd); throw CtlError(e, "read " + path); }
        if (n == 0) break;
        v.insert(v.end(), buf, buf + n);
    }
    ::close(fd);
    return v;
}

} // namespace hfs

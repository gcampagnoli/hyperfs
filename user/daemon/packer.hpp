// Prepara l'archiviazione di un file per la foglia PACKED: FastCDC + BLAKE3 + zstd per chunk.
// Il kernel verifica tutto contro il contenuto del file: qui si fa solo il lavoro di calcolo.
#pragma once
#include <blake3.h>
#include <zstd.h>
#include <cstdint>
#include <cstring>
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

inline PackPlan make_pack_plan(std::span<const uint8_t> content, int level = 3, double min_gain = 0.05) {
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
            std::vector<uint8_t> z(ZSTD_compressBound(c.len));
            size_t n = ZSTD_compress(z.data(), z.size(), piece.data(), piece.size(), level);
            if (!ZSTD_isError(n) && n <= (size_t)(c.len * (1.0 - min_gain))) {
                pc.codec = HFS_CODEC_ZSTD; pc.comp_len = (uint32_t)n;
                p.data.insert(p.data.end(), z.begin(), z.begin() + n);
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

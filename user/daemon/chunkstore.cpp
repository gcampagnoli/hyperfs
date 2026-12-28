#include "chunkstore.hpp"
#include <blake3.h>
#include <zstd.h>
#include <cstdio>
#include <fstream>

namespace hfs {

Hash blake3(std::span<const uint8_t> d) {
    blake3_hasher h;
    blake3_hasher_init(&h);
    blake3_hasher_update(&h, d.data(), d.size());
    Hash out;
    blake3_hasher_finalize(&h, out.data(), out.size());
    return out;
}

std::string hex(const Hash& h) {
    static const char* x = "0123456789abcdef";
    std::string s;
    for (uint8_t b : h) { s += x[b >> 4]; s += x[b & 15]; }
    return s;
}

std::vector<uint8_t> read_whole(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("impossibile aprire " + path);
    // a blocchi grandi: ogni read() del demone e' un evento nell'anello del volume, e a blocchi di 8 KiB un file grande lo riempie
    std::vector<uint8_t> out;
    constexpr size_t kBlock = 1u << 20;
    for (size_t n = 0;; ) {
        out.resize(n + kBlock);
        f.read((char*)out.data() + n, kBlock);
        n += (size_t)f.gcount();
        if (!f) { out.resize(n); return out; }
    }
}

Recipe ChunkStore::add(std::span<const uint8_t> data, ArchiveStats& st) {
    Recipe r;
    r.size = data.size();
    r.whole = blake3(data);
    st.files++;
    st.logical += data.size();
    for (auto c : cdc::split(data, params)) {
        auto piece = data.subspan(c.off, c.len);
        Hash h = blake3(piece);
        r.chunks.push_back(h);
        st.chunks++;
        auto it = chunks_.find(h);
        if (it != chunks_.end()) {
            it->second.refs++;
            if (it->second.bytes.empty()) r.complete = false;
            st.dup_chunks++;
            st.dedup_saved += c.len;
            continue;
        }
        StoredChunk sc;
        sc.raw_len = (uint32_t)c.len;
        sc.refs = 1;
        std::vector<uint8_t> z(ZSTD_compressBound(c.len));
        size_t n = ZSTD_compress(z.data(), z.size(), piece.data(), piece.size(), level_);
        if (!ZSTD_isError(n) && n <= (size_t)(c.len * (1.0 - min_gain_))) {
            z.resize(n);
            sc.compressed = true;
            sc.bytes = std::move(z);
        } else {
            sc.bytes.assign(piece.begin(), piece.end());
            st.raw_chunks++;
        }
        st.stored += sc.bytes.size();
        st.new_chunks++;
        if (payload_ + sc.bytes.size() > max_payload) { std::vector<uint8_t>().swap(sc.bytes); r.complete = false; }   // i conti restano giusti
        payload_ += sc.bytes.size();
        chunks_.emplace(h, std::move(sc));
    }
    return r;
}

std::vector<uint8_t> ChunkStore::restore(const Recipe& r) const {
    std::vector<uint8_t> out;
    out.reserve(r.size);
    for (const Hash& h : r.chunks) {
        auto it = chunks_.find(h);
        if (it == chunks_.end()) throw std::runtime_error("chunk mancante " + hex(h));
        const StoredChunk& sc = it->second;
        size_t at = out.size();
        out.resize(at + sc.raw_len);
        if (sc.compressed) {
            size_t n = ZSTD_decompress(out.data() + at, sc.raw_len, sc.bytes.data(), sc.bytes.size());
            if (ZSTD_isError(n) || n != sc.raw_len) throw std::runtime_error("decompressione fallita " + hex(h));
        } else {
            if (sc.bytes.size() != sc.raw_len) throw std::runtime_error("chunk grezzo di lunghezza errata");
            std::copy(sc.bytes.begin(), sc.bytes.end(), out.begin() + at);
        }
        if (blake3(std::span<const uint8_t>(out).subspan(at, sc.raw_len)) != h)
            throw std::runtime_error("hash del chunk non corrisponde " + hex(h));
    }
    if (out.size() != r.size || blake3(out) != r.whole) throw std::runtime_error("verifica finale del file fallita");
    return out;
}

void ChunkStore::release(const Recipe& r) {
    for (const Hash& h : r.chunks) {
        auto it = chunks_.find(h);
        if (it != chunks_.end() && --it->second.refs == 0) { payload_ -= it->second.bytes.size(); chunks_.erase(it); }
    }
}

uint64_t ChunkStore::stored_bytes() const {
    uint64_t n = 0;
    for (auto& [h, c] : chunks_) n += c.bytes.size();
    return n;
}

} // namespace hfs

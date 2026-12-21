// Archivio di chunk in user space: dedup per contenuto (BLAKE3), compressione zstd (o dati grezzi
// quando non conviene), ricette per ricostruire i file. Serve alla modalita' di simulazione e a
// dimostrare, byte per byte, che l'archiviazione e il ripristino sono reversibili.
#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>
#include "fastcdc.hpp"

namespace hfs {

using Hash = std::array<uint8_t, 32>;
Hash blake3(std::span<const uint8_t> d);
std::string hex(const Hash& h);
std::vector<uint8_t> read_whole(const std::string& path);

struct HashKey {
    size_t operator()(const Hash& h) const { size_t x; __builtin_memcpy(&x, h.data(), sizeof x); return x; }
};

struct StoredChunk {
    uint32_t raw_len = 0;
    bool compressed = false;          // false: dati grezzi (la compressione non conveniva)
    std::vector<uint8_t> bytes;       // payload memorizzato
    uint32_t refs = 0;
};

struct Recipe {
    uint64_t size = 0;
    Hash whole{};                     // BLAKE3 dell'intero file, per la verifica finale
    bool complete = true;             // falso: qualche contenuto non e' stato tenuto (tetto), non si puo' ricostruire
    std::vector<Hash> chunks;
};

struct ArchiveStats {
    uint64_t files = 0, logical = 0, stored = 0;      // stored: byte dei chunk NUOVI memorizzati
    uint64_t chunks = 0, new_chunks = 0, dup_chunks = 0, raw_chunks = 0;
    uint64_t dedup_saved = 0;                         // byte logici dei chunk gia' presenti
};

class ChunkStore {
public:
    explicit ChunkStore(int level = 3, double min_gain = 0.10) : level_(level), min_gain_(min_gain) {}

    // Archivia un file (contenuto in memoria) e restituisce la ricetta.
    Recipe add(std::span<const uint8_t> data, ArchiveStats& st);
    // Ricostruisce il file; lancia se un chunk manca o un hash non torna.
    std::vector<uint8_t> restore(const Recipe& r) const;
    // Libera i riferimenti di una ricetta (chunk non piu' usati vengono eliminati).
    void release(const Recipe& r);

    uint64_t stored_bytes() const;
    uint64_t max_payload = UINT64_MAX;   // tetto ai contenuti tenuti in memoria; oltre si tiene solo l'impronta
    uint64_t payload_bytes() const { return payload_; }
    size_t chunk_count() const { return chunks_.size(); }
    cdc::Params params;

private:
    int level_;
    uint64_t payload_ = 0;
    double min_gain_;
    std::unordered_map<Hash, StoredChunk, HashKey> chunks_;
};

} // namespace hfs

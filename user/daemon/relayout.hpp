// Riordino fisico per localita' (politica): i file che si leggono insieme (un gruppo, in ordine di lettura) devono avere
// i chunk uno dopo l'altro sul disco. Il kernel offre FILE_CHUNKS (chunk di un file con la posizione fisica) e
// CHUNK_MOVE (copia verificata dei chunk nel segmento aperto, in ordine): qui si decide cosa spostare.
#pragma once
#include <algorithm>
#include <cstdint>
#include <set>
#include <unordered_set>
#include <functional>
#include <vector>
#include "hyperfs_ctl.hpp"

namespace hfs {

struct RelayoutOpts {
    double min_jump_pct = 10.0;             // si riordina un gruppo se almeno questa percentuale di passaggi fra chunk consecutivi e' un salto
    uint64_t near_bytes = 128 * 1024;       // un chunk che segue il precedente entro questa distanza in avanti non e' un salto
    size_t min_chunks = 8;                  // gruppi piu' piccoli non valgono lo spostamento
    bool dry = false;
    std::unordered_set<uint64_t>* placed = nullptr;   // chunk gia' sistemati da un gruppo precedente della stessa passata: non si spostano piu'
    std::function<void()> pause;            // cortesia: chiamata fra un gruppo di spostamenti e l'altro
};

struct RelayoutResult {
    size_t groups = 0, relaid = 0, files = 0, chunks = 0;
    uint64_t jumps_before = 0, jumps_after = 0, moved = 0, bytes = 0, skipped = 0;
};

inline uint64_t phys_of(const hfs_chunk_info& c) { return c.seg_start * 4096ull + c.seg_off; }

// Salti fra chunk consecutivi: il successivo non segue il precedente in avanti, vicino.
inline uint64_t count_jumps(const std::vector<hfs_chunk_info>& seq, uint64_t near_bytes) {
    uint64_t j = 0;
    for (size_t i = 1; i < seq.size(); i++) {
        uint64_t end = phys_of(seq[i - 1]) + seq[i - 1].comp_len, p = phys_of(seq[i]);
        if (p < end || p - end > near_bytes) j++;
    }
    return j;
}

// Chunk del gruppo nell'ordine di lettura (ogni chunk una volta sola, alla prima comparsa).
inline std::vector<hfs_chunk_info> group_sequence(const Control& c, const std::vector<uint64_t>& inos, size_t* files = nullptr) {
    std::vector<hfs_chunk_info> seq;
    std::unordered_set<uint64_t> seen;
    for (uint64_t ino : inos) {
        std::vector<hfs_chunk_info> fc;
        try { fc = c.file_chunks(ino); } catch (const CtlError&) { continue; }       // cancellato nel frattempo
        if (fc.empty()) continue;
        if (files) ++*files;
        for (auto& ch : fc) if (seen.insert(ch.id).second) seq.push_back(ch);
    }
    return seq;
}

// Riordina un gruppo di file (in ordine di lettura). Ritorna true se ha spostato qualcosa.
inline bool relayout_group(const Control& c, const std::vector<uint64_t>& inos, const RelayoutOpts& o, RelayoutResult& r) {
    r.groups++;
    size_t files = 0;
    auto seq = group_sequence(c, inos, &files);
    r.files += files; r.chunks += seq.size();
    uint64_t j0 = count_jumps(seq, o.near_bytes);
    r.jumps_before += j0; r.jumps_after += j0;
    if (seq.size() < o.min_chunks || 100.0 * j0 < o.min_jump_pct * (seq.size() - 1) || o.dry) {
        if (o.placed && !o.dry) for (auto& ch : seq) o.placed->insert(ch.id);          // resta com'e': questi chunk appartengono a questo gruppo
        return false;
    }
    c.sync();                                                   // chiude il segmento aperto: tutti i chunk diventano spostabili
    seq = group_sequence(c, inos);
    if (o.placed) {                                             // i chunk condivisi con un gruppo precedente restano dove sono
        std::vector<hfs_chunk_info> mine;
        for (auto& ch : seq) if (o.placed->insert(ch.id).second) mine.push_back(ch);
        seq.swap(mine);
    }
    constexpr size_t kBatch = 256, kSyncEvery = 2048;
    size_t done = 0;
    for (size_t i = 0; i < seq.size(); i += kBatch) {
        if (o.pause) o.pause();
        std::vector<uint64_t> ids;
        for (size_t k = i; k < std::min(seq.size(), i + kBatch); k++) ids.push_back(seq[k].id);
        auto mv = c.chunk_move(ids);
        r.moved += mv.moved; r.bytes += mv.bytes_moved; r.skipped += mv.skipped;
        done += ids.size();
        if (done >= kSyncEvery) { c.sync(); done = 0; }         // libera i vecchi segmenti: serve spazio per i nuovi
    }
    c.sync();
    r.jumps_after -= j0;
    r.jumps_after += count_jumps(group_sequence(c, inos), o.near_bytes);          // (i chunk di gruppi successivi possono ancora spostarsi)
    r.relaid++;
    return true;
}

} // namespace hfs

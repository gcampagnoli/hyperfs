// Compattamento dei segmenti PACKED (politica): sceglie i segmenti con molto spazio morto e fa spostare i loro chunk
// al kernel (CHUNK_MOVE). Usato da `hyperfs-ctl compact` e da hyperfsd.
#pragma once
#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <vector>
#include "hyperfs_ctl.hpp"

namespace hfs {

struct CompactOpts {
    double min_dead = 25.0;                 // percentuale minima di spazio morto del segmento
    unsigned max_seg = ~0u;                 // segmenti al massimo
    bool dry = false;
    unsigned passes = 4;
    std::function<void()> pause;            // cortesia: chiamata fra un gruppo e l'altro
};

struct CompactResult {
    size_t segments = 0, candidates = 0;
    uint64_t alloc = 0, dead = 0;
    uint64_t moved = 0, bytes = 0, skipped = 0, used_before = 0, used_after = 0;
    double dead_pct() const { return alloc ? 100.0 * dead / alloc : 0.0; }
};

// Misura soltanto lo spazio morto dei segmenti.
inline CompactResult measure_segments(const Control& c, double min_dead, std::vector<std::pair<uint64_t, std::vector<uint64_t>>>* cand_out = nullptr, size_t max_cand = SIZE_MAX) {
    CompactResult r;
    auto segs = c.seg_list();
    std::map<uint64_t, uint64_t> live;
    uint64_t since = 0;
    do { for (auto& ch : c.chunk_list(since)) live[ch.seg_start] += ch.comp_len; } while (since);
    struct Cand { uint64_t start, dead; };
    std::vector<Cand> cand;
    for (auto& sg : segs) {
        uint64_t alloc = (uint64_t)sg.nblocks * 4096, lv = live[sg.start], dead = alloc > lv ? alloc - lv : 0;
        r.alloc += alloc; r.dead += dead;
        if (alloc && dead * 100.0 >= alloc * min_dead && dead >= 4096) cand.push_back({sg.start, dead});
    }
    std::sort(cand.begin(), cand.end(), [](const Cand& a, const Cand& b) { return a.dead > b.dead; });
    r.segments = segs.size(); r.candidates = cand.size();
    if (cand_out) {                 // seconda passata: gli id solo dei segmenti che si lavoreranno (non di tutto il volume)
        if (cand.size() > max_cand) cand.resize(max_cand);
        std::map<uint64_t, std::vector<uint64_t>> members;
        for (auto& cd : cand) members[cd.start];
        since = 0;
        if (!cand.empty()) do { for (auto& ch : c.chunk_list(since)) { auto it = members.find(ch.seg_start); if (it != members.end()) it->second.push_back(ch.id); } } while (since);
        for (auto& cd : cand) cand_out->push_back({cd.start, std::move(members[cd.start])});
    }
    return r;
}

inline CompactResult compact(const Control& c, const CompactOpts& o) {
    CompactResult res;
    c.sync();                                                   // chiude il segmento aperto: tutti i chunk diventano spostabili
    res.used_before = c.info().used_blocks;
    unsigned segs_done = 0;
    for (unsigned pass = 0; pass < o.passes; pass++) {
        std::vector<std::pair<uint64_t, std::vector<uint64_t>>> cand;
        auto m = measure_segments(c, o.min_dead, o.dry ? nullptr : &cand, o.max_seg - std::min(segs_done, o.max_seg));
        if (pass == 0) { res.segments = m.segments; res.candidates = m.candidates; res.alloc = m.alloc; res.dead = m.dead; }
        if (o.dry || cand.empty() || segs_done >= o.max_seg) break;
        uint64_t moved_pass = 0;
        for (auto& [start, ids] : cand) {
            if (segs_done >= o.max_seg) break;
            for (size_t i = 0; i < ids.size(); i += 256) {
                if (o.pause) o.pause();
                std::vector<uint64_t> b(ids.begin() + i, ids.begin() + std::min(ids.size(), i + 256));
                auto mv = c.chunk_move(b);
                res.moved += mv.moved; res.bytes += mv.bytes_moved; res.skipped += mv.skipped; moved_pass += mv.moved;
            }
            if (++segs_done % 16 == 0) c.sync();                // libera i segmenti svuotati: serve spazio per i successivi
        }
        c.sync();
        if (!moved_pass) break;
    }
    res.used_after = c.info().used_blocks;
    return res;
}

} // namespace hfs

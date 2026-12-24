// D6: voci di dizionario fatte di k MCU consecutive (un livello). Il riferimento puo' stare solo a inizio MCU
// e non attraversa i restart; la voce conserva i DC assoluti, quindi le differenze si ricalcolano esatte.
#pragma once
static const int SEQ_K[] = {16, 8, 4, 2, 1};

static std::vector<uint64_t> mcu_hashes(const Parsed& p, std::vector<uint32_t>& bits, std::vector<uint8_t>& ok) {
    size_t mb = p.h.mcu_comp.size(), n = p.s.pos.size() / mb; std::vector<uint64_t> h(n); bits.assign(n, 0); ok.assign(n, 1);
    uint64_t pat = mb; for (int c : p.h.mcu_comp) pat = mix(pat * 31 + (c ? 2 : 1));
    for (size_t m = 0; m < n; m++) {
        uint64_t x = pat;
        for (size_t j = 0; j < mb; j++) { const BlockPos& q = p.s.pos[m * mb + j]; x = mix(x ^ hash_block(p.s.coef[m * mb + j], 0, 0)) + j; bits[m] += q.end - q.start; ok[m] &= q.canonical; }
        h[m] = x;
    }
    return h;
}
// Scorre il file da sinistra a destra, prendendo a ogni MCU la voce piu' lunga disponibile.
template <class F> static void greedy(const Parsed& p, const Dict* dict, const Lookup& ids, F&& take) {
    std::vector<uint32_t> bits; std::vector<uint8_t> ok; auto h = mcu_hashes(p, bits, ok); size_t mb = p.h.mcu_comp.size();
    for (size_t m = 0; m < h.size();) {
        size_t step = 1; uint64_t acc[17]; uint32_t cost[17]; int got = 0; uint64_t x = 0; uint32_t c = 0;
        uint32_t iv = p.s.pos[m * mb].interval;
        for (size_t j = 0; j < 16 && m + j < h.size() && ok[m + j] && p.s.pos[(m + j) * mb].interval == iv; j++) { x = mix(x ^ h[m + j]) + j; c += bits[m + j]; acc[++got] = x; cost[got] = c; }
        for (int k : SEQ_K) {
            if (k > got) continue;
            auto it = ids.find(acc[k]); if (it == ids.end()) continue;
            if (take(m, size_t(k), it->second, cost[k])) { step = k; break; }
        }
        m += step;
    }
}
static bool same_blocks(const Dict& d, uint32_t id, const Parsed& p, size_t first, size_t n) {
    return d.off[id + 1] - d.off[id] == n && !memcmp(d.e.data() + d.off[id], p.s.coef.data() + first, n * sizeof(Block));
}

static Dict build_seq(const std::vector<const std::string*>& paths, Lookup& ids, bool par) {
    unsigned nt = par ? THREADS : 1; std::vector<std::vector<Cand>> per(nt);
    auto each = [&](size_t n, const std::function<void(size_t, unsigned)>& f) { if (par) parallel(n, f); else for (size_t i = 0; i < n; i++) f(i, 0); };
    each(paths.size(), [&](size_t i, unsigned t) {
        Bytes d = read_file(*paths[i]); Parsed p; if (!load_parsed(d, p)) return;
        std::vector<uint32_t> bits; std::vector<uint8_t> ok; auto h = mcu_hashes(p, bits, ok); size_t mb = p.h.mcu_comp.size();
        for (size_t m = 0; m < h.size(); m++) {
            uint64_t x = 0; uint32_t c = 0; uint32_t iv = p.s.pos[m * mb].interval;
            for (size_t j = 0; j < 16 && m + j < h.size() && ok[m + j] && p.s.pos[(m + j) * mb].interval == iv; j++) {
                x = mix(x ^ h[m + j]) + j; c += bits[m + j];
                if (std::has_single_bit(j + 1) && c > 40) per[t].push_back({x, c});
            }
        }
    });
    std::vector<Cand> all; for (auto& v : per) { all.insert(all.end(), v.begin(), v.end()); std::vector<Cand>().swap(v); }
    if (par) __gnu_parallel::sort(all.begin(), all.end()); else std::sort(all.begin(), all.end());
    std::vector<uint64_t> keep; std::vector<uint32_t> kcost;
    for (size_t i = 0, j; i < all.size(); i = j) {
        for (j = i + 1; j < all.size() && all[j].h == all[i].h; j++) {}
        uint64_t n = j - i; if (n >= 2 && int64_t(n) * (int64_t(all[i].cost) - 36) > int64_t(all[i].cost) + 24) { keep.push_back(all[i].h); kcost.push_back(all[i].cost); }
    }
    std::vector<Cand>().swap(all);
    // secondo giro: usi reali senza sovrapposizioni; restano le voci che si ripagano
    ids.clear(); ids.reserve(keep.size() * 2); for (uint32_t i = 0; i < keep.size(); i++) ids[keep[i]] = i;
    Dict d; d.seq = true; d.full = true;
    std::vector<std::atomic<uint32_t>> uses(keep.size()); std::vector<std::vector<Block>> ent(keep.size()); std::mutex mu;
    if (!keep.empty()) each(paths.size(), [&](size_t i, unsigned) {
        Bytes f = read_file(*paths[i]); Parsed p; if (!load_parsed(f, p)) return; size_t mb = p.h.mcu_comp.size();
        greedy(p, nullptr, ids, [&](size_t m, size_t k, uint32_t id, uint32_t) {
            uses[id]++;
            std::lock_guard g(mu); if (ent[id].empty()) ent[id].assign(p.s.coef.begin() + m * mb, p.s.coef.begin() + (m + k) * mb);
            return true;
        });
    });
    Lookup kept; d.off.push_back(0);
    unsigned w = width_for(keep.size());
    for (size_t i = 0; i < keep.size(); i++) {
        uint64_t n = uses[i];
        if (n < 2 || int64_t(n) * (int64_t(kcost[i]) - int64_t(w) - 16) <= int64_t(kcost[i]) + 24) continue;
        kept[keep[i]] = uint32_t(d.off.size() - 1); d.e.insert(d.e.end(), ent[i].begin(), ent[i].end()); d.off.push_back(uint32_t(d.e.size()));
    }
    ids.swap(kept); d.w = width_for(d.off.size() - 1);
    return d;
}

static Bytes make_recipe_seq(const Bytes& d, const Parsed& p, const Dict& dict, const Lookup& ids, uint64_t* refs_out) {
    const Header& h = p.h; const Scan& s = p.s; size_t mb = h.mcu_comp.size(), nm = s.pos.size() / mb;
    std::vector<uint32_t> ref(nm, UINT32_MAX), len(nm, 1); size_t refs = 0, covered = 0;
    const Huff& t = h.dc[h.comps[h.mcu_comp[0]].td];
    greedy(p, &dict, ids, [&](size_t m, size_t k, uint32_t id, uint32_t cost) {
        if (cost <= dict.w + t.escape || !same_blocks(dict, id, p, m * mb, k * mb)) return false;
        ref[m] = id; len[m] = uint32_t(k); refs++; covered += k; return true;
    });
    bool flag = nm - covered + refs < refs * t.escape;
    Bytes o; put_b(o, d.data(), h.scan_begin); put_b(o, d.data() + s.scan_end, d.size() - s.scan_end); o.push_back(flag);
    size_t m = 0;
    for (uint32_t v = 0; v < s.iv.size(); v++) {
        BitWriter w; const Bytes& iv = s.iv[v]; size_t last = 0;
        while (m < nm && s.pos[m * mb].interval == v) {
            bool r = ref[m] != UINT32_MAX; size_t k = len[m];
            if (flag) w.put(r, 1); else if (r) w.put((1u << t.escape) - 1, t.escape);
            if (r) w.put(ref[m], dict.w); else w.copy(iv.data(), iv.size(), s.pos[m * mb].start, s.pos[m * mb + mb - 1].end);
            last = s.pos[(m + k) * mb - 1].end; m += k;
        }
        unsigned pad = unsigned(iv.size() * 8 - last);
        w.put(pad, 3); BitReader rd(iv.data(), iv.size()); rd.pos = last; if (pad) w.put(rd.get(pad), pad);
        Bytes b = w.finish(); put_b(o, b.data(), b.size());
    }
    if (refs_out) *refs_out = refs;
    return o;
}

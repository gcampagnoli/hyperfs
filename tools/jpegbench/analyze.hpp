// Statistiche sui coefficienti (analyze) e controlli di correttezza (selftest).
#pragma once
struct Rec { uint64_t h; uint32_t file; uint32_t bits; bool operator<(const Rec& o) const { return h < o.h || (h == o.h && file < o.file); } };

static unsigned zz2nat(int k) {
    static const uint8_t z[64] = {0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63};
    return z[k];
}
static int rank8(const Block& b) {                   // tolleranza 1e-6 sul pivot
    double m[8][8] = {}; for (int k = 0; k < 64; k++) m[zz2nat(k) / 8][zz2nat(k) % 8] = b[k];
    int r = 0;
    for (int c = 0; c < 8 && r < 8; c++) {
        int p = r; for (int i = r + 1; i < 8; i++) if (std::fabs(m[i][c]) > std::fabs(m[p][c])) p = i;
        if (std::fabs(m[p][c]) < 1e-6) continue;
        std::swap(m[p], m[r]);
        for (int i = r + 1; i < 8; i++) { double f = m[i][c] / m[r][c]; for (int j = c; j < 8; j++) m[i][j] -= f * m[r][j]; }
        r++;
    }
    return r;
}
struct Stats {
    uint64_t blocks = 0, dconly = 0, noncanon = 0, scan_bits = 0, ac_bits = 0, dc_bits = 0, nnz[65] = {}, last[64] = {}, rows[9] = {}, cols[9] = {};
    uint64_t zero[2][64] = {}; double absum[2][64] = {}; uint64_t val[2][64][19] = {}; uint64_t nb[2] = {};
    double e_dc = 0, e_ac = 0, e_axis = 0, e_off = 0; uint64_t rank[9] = {};
    void add(const Stats& o) {
        const uint64_t* s = &o.blocks; (void)s;
        blocks += o.blocks; dconly += o.dconly; noncanon += o.noncanon; scan_bits += o.scan_bits; ac_bits += o.ac_bits; dc_bits += o.dc_bits;
        for (int i = 0; i < 65; i++) nnz[i] += o.nnz[i];
        for (int i = 0; i < 9; i++) { rows[i] += o.rows[i]; cols[i] += o.cols[i]; rank[i] += o.rank[i]; }
        for (int c = 0; c < 2; c++) { nb[c] += o.nb[c]; for (int k = 0; k < 64; k++) { zero[c][k] += o.zero[c][k]; absum[c][k] += o.absum[c][k]; for (int v = 0; v < 19; v++) val[c][k][v] += o.val[c][k][v]; } }
        for (int k = 0; k < 64; k++) last[k] += o.last[k];
        e_dc += o.e_dc; e_ac += o.e_ac; e_axis += o.e_axis; e_off += o.e_off;
    }
};

// Ripetizioni per chiave: blocchi completi, senza i blocchi con AC tutti nulli a richiesta.
static void repeats(FILE* f, const char* name, std::vector<Rec>& v, uint64_t total_bits, bool with_entry) {
    __gnu_parallel::sort(v.begin(), v.end());
    uint64_t distinct = 0, reusable = 0, rep_bits = 0, ext = 0, internal = 0, shared_entries = 0, gain = 0, n_all = v.size(), maxf = 0;
    unsigned w = 1;
    for (size_t i = 0, j; i < v.size(); i = j) { for (j = i + 1; j < v.size() && v[j].h == v[i].h; j++) {} distinct++; }
    w = width_for(distinct / 8 + 2);
    for (size_t i = 0, j; i < v.size(); i = j) {
        uint64_t files = 1, sum = v[i].bits;
        for (j = i + 1; j < v.size() && v[j].h == v[i].h; j++) { if (v[j].file != v[j - 1].file) files++; if (v[j].file != v[i].file) ext++; else internal++; sum += v[j].bits; }
        uint64_t n = j - i; if (n < 2) continue;
        reusable += n - 1; rep_bits += sum; if (files > 1) shared_entries++; maxf = std::max(maxf, files);
        int64_t g = int64_t(sum) - int64_t(n * (w + 16)) - int64_t(v[i].bits); if (g > 0) gain += g;
    }
    fprintf(f, "\"%s\":{\"occurrences\":%lu,\"distinct\":%lu,\"reusable\":%lu,\"external_reuse\":%lu,\"internal_reuse\":%lu,\"entries_in_2plus_files\":%lu,\"max_files_per_entry\":%lu,"
               "\"bit_share_of_repeated\":%.6f,\"net_gain_bound_bytes\":%lu}%s\n", name, n_all, distinct, reusable, ext, internal, shared_entries, maxf,
            total_bits ? double(rep_bits) / total_bits : 0, with_entry ? gain / 8 : 0, ",");
}

static void cmd_analyze(const std::vector<Item>& items, const std::string& out) {
    fs::create_directories(out);
    std::set<std::string> seen; std::vector<const Item*> u; for (auto& it : items) if (seen.insert(it.sha).second) u.push_back(&it);
    std::vector<Stats> st(THREADS); std::map<std::string, Stats> by_dqt; std::mutex m;
    std::vector<std::vector<Rec>> full(u.size()), ac(u.size()), mask(u.size());
    std::vector<std::vector<uint64_t>> bh(u.size()), col16(u.size()), row16(u.size()); std::vector<std::vector<uint32_t>> bbits(u.size()); std::vector<std::vector<uint8_t>> bcomp(u.size());
    std::atomic<uint64_t> opaque{0}, opaque_bytes{0}, total_bytes{0};
    parallel(u.size(), [&](size_t i, unsigned t) {
        Bytes d = read_file(u[i]->root + "/" + u[i]->rel); Parsed p; total_bytes += d.size();
        if (!load_parsed(d, p)) { opaque++; opaque_bytes += d.size(); return; }
        std::map<std::string, Stats> local;
        std::array<std::string, 4> key; for (size_t c = 0; c < p.h.comps.size(); c++) key[c] = (c ? "C-" : "Y-") + hex(sha((const uint8_t*)p.h.qt[p.h.comps[c].tq].data(), 128).data(), 4);
        std::array<std::vector<uint32_t>, 4> per_comp;
        for (size_t k = 0; k < p.s.pos.size(); k++) {
            const BlockPos& q = p.s.pos[k]; const Block& b = p.s.coef[k]; const auto& qt = p.h.qt[p.h.comps[q.comp].tq]; int cc = q.comp ? 1 : 0;
            Stats& s = local[key[q.comp]];
            int nz = 0, lastk = 0; unsigned rm = 0, cm = 0; uint64_t msk = 0;
            for (int z = 0; z < 64; z++) {
                int v = b[z], n = zz2nat(z); double e = double(v) * qt[z]; e *= e;
                (z ? s.e_ac : s.e_dc) += e;
                if (z) ((n < 8 || n % 8 == 0) ? s.e_axis : s.e_off) += e;
                if (!v) s.zero[cc][n]++; else { nz++; lastk = z; rm |= 1u << (n / 8); cm |= 1u << (n % 8); if (z) msk |= 1ULL << z; }
                s.absum[cc][n] += std::abs(v); s.val[cc][n][v < -8 ? 0 : v > 8 ? 18 : v + 9]++;
            }
            uint32_t acb = q.end - q.dc_end, allb = q.end - q.start;
            s.blocks++; s.nb[cc]++; s.nnz[nz]++; s.last[lastk]++; s.rows[std::popcount(rm)]++; s.cols[std::popcount(cm)]++; s.scan_bits += allb; s.ac_bits += acb; s.dc_bits += allb - acb;
            s.dconly += !msk; s.noncanon += !q.canonical;
            if (k % 997 == 0) s.rank[rank8(b)]++;
            uint64_t hf = hash_block(b, 0, 0);
            full[i].push_back({hf, uint32_t(i), allb});
            if (msk) { ac[i].push_back({hash_block(b, 1, 0), uint32_t(i), acb}); uint32_t codebits = acb; for (int z = 1; z < 64; z++) if (b[z]) codebits -= std::min<uint32_t>(codebits, cat(b[z]) + 1);
                       mask[i].push_back({mix(msk), uint32_t(i), codebits}); }
            bh[i].push_back(hf); bbits[i].push_back(allb); bcomp[i].push_back(q.comp); per_comp[q.comp].push_back(uint32_t(k));
        }
        // segmenti di 16 valori: stessa frequenza su 16 blocchi (colonne) contro 16 valori consecutivi per righe
        for (auto& idx : per_comp) for (size_t k = 0; k + 16 <= idx.size(); k += 16) {
            for (int z = 0; z < 64; z++) { uint64_t h = 1469598103934665603ULL; bool any = false; for (int j = 0; j < 16; j++) { int v = p.s.coef[idx[k + j]][z]; any |= v != 0; h = (h ^ uint16_t(v)) * 1099511628211ULL; } if (any) col16[i].push_back(mix(h)); }
            for (int j = 0; j < 16; j++) for (int z = 0; z < 64; z += 16) { uint64_t h = 1469598103934665603ULL; bool any = false; for (int x = 0; x < 16; x++) { int v = p.s.coef[idx[k + j]][z + x]; any |= v != 0; h = (h ^ uint16_t(v)) * 1099511628211ULL; } if (any) row16[i].push_back(mix(h)); }
        }
        std::lock_guard g(m); for (auto& [k, s] : local) by_dqt[k].add(s); (void)t;
    });
    Stats all; for (auto& [k, s] : by_dqt) all.add(s);
    FILE* f = fopen((out + "/stats.json").c_str(), "w"); if (!f) throw std::runtime_error("stats.json");
    fprintf(f, "{\n\"files_unique\":%zu,\"bytes_unique\":%lu,\"opaque_files\":%lu,\"opaque_bytes\":%lu,\"blocks\":%lu,\"dc_only_blocks\":%lu,\"noncanonical_blocks\":%lu,\"dc_bytes\":%lu,\"ac_bytes\":%lu,\n",
            u.size(), total_bytes.load(), opaque.load(), opaque_bytes.load(), all.blocks, all.dconly, all.noncanon, all.dc_bits / 8, all.ac_bits / 8);
    auto arr = [&](const char* n, const uint64_t* a, int c) { fprintf(f, "\"%s\":[", n); for (int i = 0; i < c; i++) fprintf(f, "%s%lu", i ? "," : "", a[i]); fprintf(f, "],\n"); };
    arr("nonzero_histogram", all.nnz, 65); arr("last_zigzag_histogram", all.last, 64); arr("rows_used", all.rows, 9); arr("cols_used", all.cols, 9); arr("rank_sample", all.rank, 9);
    fprintf(f, "\"energy\":{\"dc\":%.6g,\"ac\":%.6g,\"ac_on_axes\":%.6g,\"ac_off_axes\":%.6g},\n", all.e_dc, all.e_ac, all.e_axis, all.e_off);
    auto collect = [&](std::vector<std::vector<Rec>>& x) { std::vector<Rec> v; size_t n = 0; for (auto& a : x) n += a.size(); v.reserve(n); for (auto& a : x) { v.insert(v.end(), a.begin(), a.end()); std::vector<Rec>().swap(a); } return v; };
    { auto v = collect(full); repeats(f, "full_blocks", v, all.scan_bits, true); }
    { auto v = collect(ac); repeats(f, "ac_vectors_nonzero", v, all.scan_bits, true); }
    { // D4: limite superiore; dai bit di codice si toglie 1 bit per valore, il minimo per trasmetterne la grandezza
      auto v = collect(mask); __gnu_parallel::sort(v.begin(), v.end()); uint64_t distinct = 0; for (size_t i = 0; i < v.size(); i++) if (!i || v[i].h != v[i - 1].h) distinct++;
      unsigned w = width_for(distinct / 8 + 2); int64_t gain = 0;
      for (size_t i = 0, j; i < v.size(); i = j) { int64_t g = -64; for (j = i; j < v.size() && v[j].h == v[i].h; j++) g += std::max<int64_t>(0, int64_t(v[j].bits) - w); if (j - i > 1 && g > 0) gain += g; }
      fprintf(f, "\"D4_masks\":{\"distinct\":%lu,\"upper_bound_bytes\":%ld},\n", distinct, gain / 8); }
    for (auto [name, x] : {std::pair{"D5_columns16", &col16}, std::pair{"D5_rows16", &row16}}) {
        std::vector<uint64_t> v; for (auto& a : *x) { v.insert(v.end(), a.begin(), a.end()); std::vector<uint64_t>().swap(a); }
        __gnu_parallel::sort(v.begin(), v.end()); uint64_t d = 0; for (size_t i = 0; i < v.size(); i++) if (!i || v[i] != v[i - 1]) d++;
        fprintf(f, "\"%s\":{\"nonzero_segments\":%zu,\"repeated_share\":%.6f},\n", name, v.size(), v.empty() ? 0 : double(v.size() - d) / v.size());
    }
    fprintf(f, "\"D6_sequences\":{");
    for (int len : {2, 4, 8, 16}) {            // sequenze di blocchi della stessa componente, riusi senza sovrapposizione
        struct S { uint64_t h; uint32_t file, pos, bits; bool operator<(const S& o) const { return h != o.h ? h < o.h : file != o.file ? file < o.file : pos < o.pos; } };
        std::vector<S> v;
        for (size_t i = 0; i < u.size(); i++) for (int c = 0; c < 4; c++) {
            std::vector<size_t> idx; for (size_t k = 0; k < bh[i].size(); k++) if (bcomp[i][k] == c) idx.push_back(k);
            for (size_t s = 0; s + len <= idx.size(); s++) { uint64_t h = len; uint32_t bits = 0; for (int j = 0; j < len; j++) { h = mix(h ^ bh[i][idx[s + j]]) + j; bits += bbits[i][idx[s + j]]; } v.push_back({h, uint32_t(i), uint32_t(c) << 28 | uint32_t(s), bits}); }
        }
        __gnu_parallel::sort(v.begin(), v.end());
        // Stima senza sovrapposizioni: una finestra gia' vista si riusa da sinistra a destra, ogni blocco una volta sola.
        const int64_t ref = 20 + 16;                                  // ID piu' codice di fuga
        std::vector<std::vector<std::vector<std::pair<uint32_t, uint32_t>>>> hit(u.size(), std::vector<std::vector<std::pair<uint32_t, uint32_t>>>(4));   // (posizione, gruppo)
        std::vector<uint32_t> cost;
        for (size_t i = 0, j; i < v.size(); i = j) {
            for (j = i + 1; j < v.size() && v[j].h == v[i].h; j++) {}
            if (j - i < 2 || int64_t(v[i].bits) <= ref) continue;
            uint32_t g = uint32_t(cost.size()); cost.push_back(v[i].bits);
            for (size_t k = i + 1; k < j; k++) hit[v[k].file][v[k].pos >> 28].push_back({v[k].pos & 0x0fffffff, g});
        }
        size_t cand = cost.size(); std::vector<S>().swap(v);
        std::vector<uint64_t> n(cost.size()), sum(cost.size());
        for (auto& f4 : hit) for (auto& h : f4) { std::sort(h.begin(), h.end()); uint64_t next = 0; for (auto [pos, g] : h) if (pos >= next) { next = uint64_t(pos) + len; n[g]++; sum[g] += cost[g]; } }
        uint64_t used = 0, entries = 0; int64_t gain = 0;
        for (size_t g = 0; g < cost.size(); g++) { int64_t x = int64_t(sum[g]) - int64_t(n[g]) * ref; if (x > 0 && x > 16) { gain += x; used += n[g]; entries++; } }
        fprintf(f, "%s\"%d\":{\"repeated_candidates\":%zu,\"entries\":%lu,\"reuses\":%lu,\"estimate_bytes\":%ld}", len == 2 ? "" : ",", len, cand, entries, used, gain / 8);
    }
    fprintf(f, "}\n}\n"); fclose(f);
    FILE* mp = fopen((out + "/maps8x8.csv").c_str(), "w");
    fprintf(mp, "component_dqt,v,u,blocks,p_zero,mean_abs"); for (int x = -9; x <= 9; x++) fprintf(mp, ",n_%s", x == -9 ? "lt-8" : x == 9 ? "gt8" : std::to_string(x).c_str()); fprintf(mp, "\n");
    for (auto& [k, s] : by_dqt) { int c = k[0] == 'Y' ? 0 : 1; for (int n = 0; n < 64; n++) { fprintf(mp, "%s,%d,%d,%lu,%.6f,%.4f", k.c_str(), n / 8, n % 8, s.nb[c], double(s.zero[c][n]) / s.nb[c], s.absum[c][n] / s.nb[c]); for (int x = 0; x < 19; x++) fprintf(mp, ",%lu", s.val[c][n][x]); fprintf(mp, "\n"); } }
    fclose(mp);
}

// Confronto con libjpeg sui coefficienti e controllo della DCT sui blocchi sintetici.
static void cmd_selftest(const std::vector<Item>& items) {
    auto dct = [](const std::function<int(int, int)>& px) { std::array<double, 64> o{}; for (int v = 0; v < 8; v++) for (int u = 0; u < 8; u++) { double s = 0; for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++) s += (px(x, y) - 128) * std::cos((2 * x + 1) * u * M_PI / 16) * std::cos((2 * y + 1) * v * M_PI / 16); o[8 * v + u] = s * 0.25 * (u ? 1 : M_SQRT1_2) * (v ? 1 : M_SQRT1_2); } return o; };
    int bad = 0; auto near = [](double a, double b) { return std::fabs(a - b) < 1e-9; };
    auto a = dct([](int, int) { return 128; }); for (double x : a) bad += !near(x, 0);
    a = dct([](int, int) { return 120; }); bad += !near(a[0], -64); for (int i = 1; i < 64; i++) bad += !near(a[i], 0);
    a = dct([](int x, int) { return 100 + 7 * x; }); for (int i = 8; i < 64; i++) bad += !near(a[i], 0);          // righe identiche
    a = dct([](int, int y) { return 100 + 7 * y; }); for (int i = 0; i < 64; i++) if (i % 8) bad += !near(a[i], 0);  // colonne identiche
    printf("DCT sintetica: %s\n", bad ? "FALLITA" : "ok");
    size_t checked = 0, opaque = 0, diff = 0; std::map<std::string, size_t> why;
    for (auto& it : items) {
        Bytes d = read_file(it.root + "/" + it.rel); Parsed p;
        if (!load_parsed(d, p)) { opaque++; try { parse_header(d.data(), d.size()); Header h = parse_header(d.data(), d.size()); decode_scan(h, d.data(), d.size()); why["ricostruzione scansione"]++; } catch (const std::exception& e) { why[e.what()]++; } continue; }
        Bytes r = make_recipe(d, p, nullptr, nullptr, false, nullptr);
        if (rebuild(r.data(), r.data() + r.size(), nullptr) != d) { diff++; continue; }
        jpeg_decompress_struct c{}; jpeg_error_mgr e; c.err = jpeg_std_error(&e); e.output_message = [](j_common_ptr) {}; jpeg_create_decompress(&c);
        jpeg_mem_src(&c, d.data(), d.size()); jpeg_read_header(&c, TRUE); jvirt_barray_ptr* co = jpeg_read_coefficients(&c);
        std::array<std::vector<Block>, 4> mine; for (size_t k = 0; k < p.s.pos.size(); k++) mine[p.s.pos[k].comp].push_back(p.s.coef[k]);
        bool same = true;
        for (size_t ci = 0; ci < p.h.comps.size() && same; ci++) {
            auto& k = p.h.comps[ci]; bool inter = p.h.comps.size() > 1;
            uint32_t hmax = 1, vmax = 1; for (auto& x : p.h.comps) { hmax = std::max<uint32_t>(hmax, x.h); vmax = std::max<uint32_t>(vmax, x.v); }
            uint32_t mcux = inter ? (p.h.width + 8 * hmax - 1) / (8 * hmax) : k.bw;
            for (uint32_t by = 0; by < k.bh && same; by++) {
                JBLOCKARRAY row = c.mem->access_virt_barray((j_common_ptr)&c, co[ci], by, 1, FALSE);
                for (uint32_t bx = 0; bx < k.bw && same; bx++) {      // solo blocchi logici, non quelli di riempimento
                    size_t idx = inter ? size_t((by / k.v) * mcux + bx / k.h) * (k.h * k.v) + (by % k.v) * k.h + bx % k.h : size_t(by) * k.bw + bx;
                    for (int z = 0; z < 64; z++) if (row[0][bx][zz2nat(z)] != mine[ci][idx][z]) { same = false; break; }
                }
            }
        }
        jpeg_destroy_decompress(&c);
        checked++; diff += !same;
    }
    printf("confronto con libjpeg e ricostruzione: %zu file, %zu diversi, %zu opachi\n", checked, diff, opaque);
    for (auto& [k, n] : why) printf("  opaco: %s: %zu\n", k.c_str(), n);
    if (bad || diff) exit(1);
}

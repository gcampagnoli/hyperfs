// Varianti H (tabelle di Huffman ottimizzate per file) e HS (comuni alla raccolta): la scansione viene
// salvata con le nuove tabelle, senza byte di riempimento, e ricodificata con quelle originali in lettura.
#pragma once

using Freq = std::array<std::array<uint64_t, 256>, 4>;          // DC luma, AC luma, DC croma, AC croma
using Tables = std::array<Huff, 4>;

static void count_block(Freq& f, int comp, int diff, const Block& b) {
    int t = comp ? 2 : 0; f[t][cat(diff)]++;
    int run = 0;
    for (int k = 1; k < 64; k++) {
        if (!b[k]) { run++; continue; }
        for (; run > 15; run -= 16) f[t + 1][0xf0]++;
        f[t + 1][run << 4 | cat(b[k])]++; run = 0;
    }
    if (run) f[t + 1][0]++;
}
static void count_file(Freq& f, const Parsed& p) {
    int pred[4] = {0, 0, 0, 0}; uint32_t iv = 0;
    for (size_t i = 0; i < p.s.pos.size(); i++) {
        const BlockPos& q = p.s.pos[i];
        if (q.interval != iv) { iv = q.interval; std::fill(pred, pred + 4, 0); }
        count_block(f, q.comp, p.s.coef[i][0] - pred[q.comp], p.s.coef[i]); pred[q.comp] = p.s.coef[i][0];
    }
}
// Huffman ottimo limitato a 16 bit (ITU T.81, allegato K.2). Uscita: 16 conteggi + simboli.
static void huff_spec(const std::array<uint64_t, 256>& freq, Bytes& out) {
    uint64_t f[257]; int size[257] = {0}, other[257];
    for (int i = 0; i < 256; i++) f[i] = freq[i];
    f[256] = 1; std::fill(other, other + 257, -1);
    for (;;) {
        int a = -1, b = -1;
        for (int i = 0; i < 257; i++) if (f[i] && (a < 0 || f[i] <= f[a])) a = i;
        for (int i = 0; i < 257; i++) if (f[i] && i != a && (b < 0 || f[i] <= f[b])) b = i;
        if (b < 0) break;
        f[a] += f[b]; f[b] = 0;
        for (size[a]++; other[a] >= 0;) { a = other[a]; size[a]++; }
        other[a] = b;
        for (size[b]++; other[b] >= 0;) { b = other[b]; size[b]++; }
    }
    int bits[300] = {0}, top = 0;
    for (int i = 0; i < 257; i++) if (size[i]) { bits[size[i]]++; top = std::max(top, size[i]); }
    for (int i = top; i > 16; i--)
        while (bits[i] > 0) { int j = i - 2; while (!bits[j]) j--; bits[i] -= 2; bits[i - 1]++; bits[j + 1] += 2; bits[j]--; }
    int l = 16; while (l && !bits[l]) l--;
    if (l) bits[l]--;                                           // toglie il simbolo fittizio
    for (int i = 1; i <= 16; i++) out.push_back(uint8_t(bits[i]));
    for (int s = 1; s <= top; s++) for (int i = 0; i < 256; i++) if (size[i] == s) out.push_back(uint8_t(i));
}
static Bytes table_specs(const Freq& f) { Bytes o; for (auto& x : f) huff_spec(x, o); return o; }
static const uint8_t* load_tables(const uint8_t* p, const uint8_t* e, Tables& t) {
    for (auto& h : t) {
        if (e - p < 16) throw std::runtime_error("tabelle");
        int n = 0; for (int i = 0; i < 16; i++) n += p[i];
        if (n > 256 || e - p < 16 + n) throw std::runtime_error("tabelle");
        h.build(p, p + 16); p += 16 + n;
    }
    return p;
}

// shared = nullptr: le tabelle del file stanno nella ricetta
static Bytes make_recipe_huff(const Bytes& d, const Parsed& p, const Tables* shared) {
    const Header& h = p.h; const Scan& s = p.s;
    for (auto& q : s.pos) if (!q.canonical) return d;           // non ricostruibile dai soli coefficienti: resta intero
    Bytes o; put_b(o, d.data(), h.scan_begin); put_b(o, d.data() + s.scan_end, d.size() - s.scan_end);
    Tables own;
    if (!shared) {
        Freq f{}; count_file(f, p); Bytes spec = table_specs(f); o.insert(o.end(), spec.begin(), spec.end());
        load_tables(spec.data(), spec.data() + spec.size(), own); shared = &own;
    }
    size_t i = 0;
    for (uint32_t v = 0; v < s.iv.size(); v++) {
        BitWriter w; size_t last = 0; int pred[4] = {0, 0, 0, 0}; const Bytes& iv = s.iv[v];
        for (; i < s.pos.size() && s.pos[i].interval == v; i++) {
            const BlockPos& q = s.pos[i]; int t = q.comp ? 2 : 0;
            enc_dc(w, (*shared)[t], s.coef[i][0] - pred[q.comp]); pred[q.comp] = s.coef[i][0];
            enc_ac(w, (*shared)[t + 1], s.coef[i]); last = q.end;
        }
        unsigned pad = unsigned(iv.size() * 8 - last);
        w.put(pad, 3); BitReader rd(iv.data(), iv.size()); rd.pos = last; if (pad) w.put(rd.get(pad), pad);
        Bytes b = w.finish(); put_b(o, b.data(), b.size());
    }
    return o;
}
static Bytes rebuild_huff(const uint8_t* p, const uint8_t* e, const Tables* shared) {
    size_t hl = get_v(p, e); const uint8_t* head = p; if (hl > size_t(e - p)) throw std::runtime_error("ricetta"); p += hl;
    size_t tl = get_v(p, e); const uint8_t* tail = p; if (tl > size_t(e - p)) throw std::runtime_error("ricetta"); p += tl;
    Tables own; if (!shared) { p = load_tables(p, e, own); shared = &own; }
    Header h = parse_header(head, hl);
    Bytes out(head, head + hl); uint32_t niv = h.restart ? (h.mcus + h.restart - 1) / h.restart : 1;
    for (uint32_t v = 0; v < niv; v++) {
        size_t bl = get_v(p, e); if (bl > size_t(e - p)) throw std::runtime_error("ricetta");
        BitReader r(p, bl); p += bl; BitWriter w; w.out.reserve(bl + bl / 4); int in[4] = {0, 0, 0, 0}, last[4] = {0, 0, 0, 0}; Block b;
        for (uint32_t m = mcus_in(h, v); m; m--)
            for (int c : h.mcu_comp) {
                const Comp& k = h.comps[c]; int t = c ? 2 : 0;
                in[c] += dec_dc(r, (*shared)[t]); dec_ac(r, (*shared)[t + 1], b);
                enc_dc(w, h.dc[k.td], in[c] - last[c]); last[c] = in[c]; enc_ac(w, h.ac[k.ta], b);
            }
        unsigned pad = r.get(3); if (pad) w.put(r.get(pad), pad);
        Bytes x = w.finish();
        if (v) { out.push_back(0xff); out.push_back(uint8_t(0xd0 + ((v - 1) & 7))); }
        stuff(out, x);
    }
    out.insert(out.end(), tail, tail + tl);
    return out;
}

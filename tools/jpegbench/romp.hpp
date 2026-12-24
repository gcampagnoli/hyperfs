// Variante R: Huffman comune con tabella scelta per contesto, sul modello di ROMP (Xu et al., arXiv 1912.11145).
// Contesto AC = (luma/croma, posizione zig-zag, energia nel blocco, energia nei 3 blocchi precedenti).
// Non specificati dall'articolo e scelti qui: livelli a radice quadrata, DC per categoria del DC precedente,
// tabella di riserva per posizione, codice di fuga per i simboli assenti, tabelle tenute solo se si ripagano.
#pragma once

constexpr unsigned ESC_AC = 0x10, ESC_DC = 0xff;            // simboli che il JPEG non usa

struct Code {
    std::array<uint16_t, 256> code{}; std::array<uint8_t, 256> len{};
    std::array<uint16_t, 256> look{}; std::array<int32_t, 17> maxcode{}, delta{}; std::vector<uint8_t> sym;
    void build(const uint8_t counts[16], const uint8_t* s) {
        uint32_t c = 0; int k = 0, n = 0; for (int i = 0; i < 16; i++) n += counts[i];
        sym.assign(s, s + n);
        for (int l = 1; l <= 16; l++, c <<= 1) {
            delta[l] = k - int(c);
            for (int i = 0; i < counts[l - 1]; i++, k++, c++) {
                if (c >= (1u << l)) throw std::runtime_error("tabella R non valida");
                code[s[k]] = uint16_t(c); len[s[k]] = uint8_t(l);
                if (l <= 8) for (uint32_t x = c << (8 - l), e = x + (1u << (8 - l)); x < e; x++) look[x] = uint16_t(l << 8 | s[k]);
            }
            maxcode[l] = counts[l - 1] ? int32_t(c) - 1 : -1;
        }
    }
    unsigned dec(BitReader& r) const {
        uint32_t v = r.peek(16); uint16_t e = look[v >> 8];
        if (e) { r.get(e >> 8); return e & 255; }
        for (int l = 9; l <= 16; l++) { int32_t c = int32_t(v >> (16 - l)); if (c <= maxcode[l]) { size_t i = size_t(c + delta[l]); if (i >= sym.size()) break; r.get(l); return sym[i]; } }
        throw std::runtime_error("codice R sconosciuto");
    }
    void enc(BitWriter& w, unsigned s) const { w.put(code[s], len[s]); }
};

struct Model {
    unsigned L = 20; std::array<std::array<uint8_t, 64>, 2> maxs{};     // taglia massima osservata per posizione
    std::vector<int32_t> slot; std::vector<Code> codes;                 // contesto -> tabella (-1: riserva)
    std::array<std::array<uint32_t, 16>, 128> ratio{}; std::array<uint8_t, 4097> lev{};
    unsigned n_ac() const { return 2 * 64 * L * L; }
    unsigned contexts() const { return n_ac() + 2 * 17; }
    unsigned fallbacks() const { return 2 * 65; }                        // 64 posizioni AC + DC, per classe
    unsigned fallback_of(unsigned ctx) const { return ctx < n_ac() ? (ctx / (L * L) / 64) * 65 + ctx / (L * L) % 64 : ((ctx - n_ac()) / 17) * 65 + 64; }
    void prepare() {
        for (int c = 0; c < 2; c++) for (int p = 0; p < 64; p++) for (unsigned s = 0; s < 16; s++)
            ratio[c * 64 + p][s] = s ? std::min<uint32_t>(65536, s * 65536 / std::max<unsigned>(1, maxs[c][p])) : 0;
        for (unsigned i = 0; i <= 4096; i++) lev[i] = uint8_t(std::min<unsigned>(L - 1, unsigned(std::sqrt(i / 4096.0) * L)));
    }
};

// stato del contesto, uguale in scrittura e lettura
struct Context {
    const Model& m; uint8_t ring[4][3][64] = {}; uint32_t S[4][64] = {}; unsigned at[4] = {}, prevdc[4] = {};
    explicit Context(const Model& m) : m(m) {}
    unsigned dc(int c) const { return m.n_ac() + (c ? 17 : 0) + prevdc[c]; }
    unsigned ac(int c, int k, uint32_t intra) const {
        int cls = c ? 1 : 0, end = std::min(64, k + 5); uint32_t inter = 0;
        for (int j = k; j < end; j++) inter += S[c][j];
        unsigned a = m.lev[std::min<uint32_t>(65536, intra / k) >> 4], b = m.lev[std::min<uint32_t>(65536, inter / (3 * (end - k))) >> 4];
        return ((cls * 64 + k) * m.L + a) * m.L + b;
    }
    void push(int c, const uint8_t size[64]) {                // taglie del blocco appena trattato
        uint8_t* old = ring[c][at[c]]; int cls = c ? 1 : 0;
        for (int j = 0; j < 64; j++) { S[c][j] += m.ratio[cls * 64 + j][size[j]] - m.ratio[cls * 64 + j][old[j]]; old[j] = size[j]; }
        at[c] = (at[c] + 1) % 3; prevdc[c] = size[0];
    }
};

// percorre i simboli di un blocco: emit(contesto, simbolo, bit grezzi, quanti)
template <class F> static void walk(Context& x, int c, int diff, const Block& b, F&& emit) {
    uint8_t size[64] = {}; int cls = c ? 1 : 0; unsigned s = cat(diff); size[0] = uint8_t(s);
    emit(x.dc(c), s, uint32_t(diff < 0 ? diff - 1 : diff), s);
    uint32_t intra = x.m.ratio[cls * 64][s]; int k = 1;
    for (int z = 1; z < 64; z++) {
        if (!b[z]) continue;
        for (; z - k > 15; k += 16) emit(x.ac(c, k, intra), 0xf0u, 0u, 0u);
        unsigned n = cat(b[z]); emit(x.ac(c, k, intra), unsigned((z - k) << 4 | n), uint32_t(b[z] < 0 ? b[z] - 1 : b[z]), n);
        size[z] = uint8_t(n); intra += x.m.ratio[cls * 64 + z][n]; k = z + 1;
    }
    if (k < 64) emit(x.ac(c, k, intra), 0u, 0u, 0u);
    x.push(c, size);
}

template <class F> static void walk_file(const Model& m, const Parsed& p, F&& emit) {
    Context x(m); int pred[4] = {0, 0, 0, 0}; uint32_t iv = 0;
    for (size_t i = 0; i < p.s.pos.size(); i++) {
        const BlockPos& q = p.s.pos[i];
        if (q.interval != iv) { iv = q.interval; std::fill(pred, pred + 4, 0); }
        walk(x, q.comp, p.s.coef[i][0] - pred[q.comp], p.s.coef[i], emit); pred[q.comp] = p.s.coef[i][0];
    }
}

// tabella compatta: numero di simboli, simboli in ordine di lunghezza, lunghezze a 4 bit
static void put_table(Bytes& o, const Bytes& spec) {
    size_t n = spec.size() - 16; put_v(o, n); o.insert(o.end(), spec.begin() + 16, spec.end());
    Bytes l; for (int i = 0; i < 16; i++) for (int k = 0; k < spec[i]; k++) l.push_back(uint8_t(i));
    for (size_t i = 0; i < n; i += 2) o.push_back(uint8_t(l[i] << 4 | (i + 1 < n ? l[i + 1] : 0)));
}
static void get_table(const uint8_t*& p, const uint8_t* e, Code& c) {
    size_t n = get_v(p, e); if (n > 256 || size_t(e - p) < n + (n + 1) / 2) throw std::runtime_error("tabella R");
    const uint8_t* s = p; p += n; uint8_t counts[16] = {}; int last = 0; std::array<unsigned, 16> tot{};
    for (size_t i = 0; i < n; i++) { int l = (p[i / 2] >> (i & 1 ? 0 : 4)) & 15; if (l < last || ++tot[l] > 255) throw std::runtime_error("tabella R"); counts[l]++; last = l; }
    p += (n + 1) / 2; c.build(counts, s);
}
static std::unique_ptr<Model> load_model(const uint8_t* p, const uint8_t* e) {
    auto m = std::make_unique<Model>();
    if (e - p < 129) throw std::runtime_error("modello R");
    m->L = *p++; if (m->L < 1 || m->L > 32) throw std::runtime_error("modello R");
    for (auto& a : m->maxs) for (auto& v : a) v = *p++;
    m->prepare(); m->slot.assign(m->contexts(), -1);
    size_t fb = m->fallbacks(); m->codes.resize(fb); for (auto& c : m->codes) get_table(p, e, c);
    uint64_t n = get_v(p, e); if (n > m->contexts()) throw std::runtime_error("modello R");
    for (uint64_t i = 0; i < n; i++) { uint64_t id = get_v(p, e); if (id >= m->contexts()) throw std::runtime_error("modello R"); m->slot[id] = int32_t(m->codes.size()); m->codes.emplace_back(); get_table(p, e, m->codes.back()); }
    return m;
}

// addestramento: due passate (taglie massime, poi conteggi per contesto); restituisce il modello serializzato
static Bytes train_model(const std::vector<std::string>& src, unsigned L) {
    Model m; m.L = L; std::mutex mu;
    parallel(src.size(), [&](size_t i, unsigned) {
        Bytes d = read_file(src[i]); Parsed p; if (!load_parsed(d, p)) return;
        std::array<std::array<uint8_t, 64>, 2> x{};
        for (size_t k = 0; k < p.s.pos.size(); k++) { int c = p.s.pos[k].comp ? 1 : 0; for (int z = 1; z < 64; z++) x[c][z] = std::max<uint8_t>(x[c][z], uint8_t(cat(p.s.coef[k][z]))); }
        std::lock_guard g(mu); for (int c = 0; c < 2; c++) for (int z = 0; z < 64; z++) m.maxs[c][z] = std::max(m.maxs[c][z], x[c][z]);
    });
    for (auto& a : m.maxs) a[0] = 11;
    m.prepare();
    std::vector<std::vector<uint32_t>> per(THREADS);
    parallel(src.size(), [&](size_t i, unsigned t) {
        Bytes d = read_file(src[i]); Parsed p; if (!load_parsed(d, p)) return;
        if (per[t].empty()) per[t].assign(size_t(m.contexts()) * 256, 0);
        walk_file(m, p, [&](unsigned ctx, unsigned s, uint32_t, unsigned) { per[t][size_t(ctx) * 256 + s]++; });
    });
    std::vector<uint32_t> f(size_t(m.contexts()) * 256, 0);
    for (auto& v : per) { for (size_t i = 0; i < v.size(); i++) f[i] += v[i]; std::vector<uint32_t>().swap(v); }
    std::vector<std::array<uint64_t, 256>> fb(m.fallbacks());
    for (auto& a : fb) a.fill(0);
    for (unsigned c = 0; c < m.contexts(); c++) for (int s = 0; s < 256; s++) fb[m.fallback_of(c)][s] += f[size_t(c) * 256 + s];
    Bytes o; o.push_back(uint8_t(L)); for (auto& a : m.maxs) o.insert(o.end(), a.begin(), a.end());
    std::vector<Code> fbc(m.fallbacks());
    for (unsigned t = 0; t < m.fallbacks(); t++) {            // le riserve codificano ogni simbolo lecito
        if (t % 65 == 64) for (int s = 0; s < 16; s++) fb[t][s]++;
        else { for (int r = 0; r < 16; r++) for (int z = 1; z < 16; z++) fb[t][r << 4 | z]++; fb[t][0]++; fb[t][0xf0]++; }
        Bytes spec; huff_spec(fb[t], spec); fbc[t].build(spec.data(), spec.data() + 16); put_table(o, spec);
    }
    Bytes body; uint64_t kept = 0;
    for (unsigned c = 0; c < m.contexts(); c++) {
        const uint32_t* h = &f[size_t(c) * 256]; std::array<uint64_t, 256> a; uint64_t tot = 0;
        for (int s = 0; s < 256; s++) { a[s] = h[s]; tot += h[s]; }
        if (tot < 16) continue;
        a[c < m.n_ac() ? ESC_AC : ESC_DC] = 1;
        Bytes spec, rec; huff_spec(a, spec); Code own; own.build(spec.data(), spec.data() + 16); put_v(rec, c); put_table(rec, spec);
        int64_t gain = 0; const Code& r = fbc[m.fallback_of(c)];
        for (int s = 0; s < 256; s++) if (h[s]) gain += int64_t(h[s]) * (int(r.len[s]) - int(own.len[s]));
        if (gain > int64_t(rec.size() * 8)) { body.insert(body.end(), rec.begin(), rec.end()); kept++; }
    }
    put_v(o, kept); o.insert(o.end(), body.begin(), body.end());
    return o;
}

static Bytes make_recipe_romp(const Bytes& d, const Parsed& p, const Model& m) {
    const Header& h = p.h; const Scan& s = p.s;
    for (auto& q : s.pos) if (!q.canonical) return d;
    Bytes o; put_b(o, d.data(), h.scan_begin); put_b(o, d.data() + s.scan_end, d.size() - s.scan_end);
    Context x(m); size_t i = 0;
    for (uint32_t v = 0; v < s.iv.size(); v++) {
        BitWriter w; size_t last = 0; int pred[4] = {0, 0, 0, 0}; const Bytes& iv = s.iv[v];
        for (; i < s.pos.size() && s.pos[i].interval == v; i++) {
            const BlockPos& q = s.pos[i];
            walk(x, q.comp, s.coef[i][0] - pred[q.comp], s.coef[i], [&](unsigned ctx, unsigned sym, uint32_t bits, unsigned n) {
                int32_t t = m.slot[ctx]; const Code& fb = m.codes[m.fallback_of(ctx)];
                if (t >= 0 && m.codes[t].len[sym]) m.codes[t].enc(w, sym);
                else { if (t >= 0) m.codes[t].enc(w, ctx < m.n_ac() ? ESC_AC : ESC_DC); fb.enc(w, sym); }
                w.put(bits, n);
            });
            pred[q.comp] = s.coef[i][0]; last = q.end;
        }
        unsigned pad = unsigned(iv.size() * 8 - last);
        w.put(pad, 3); BitReader rd(iv.data(), iv.size()); rd.pos = last; if (pad) w.put(rd.get(pad), pad);
        Bytes b = w.finish(); put_b(o, b.data(), b.size());
    }
    return o;
}

static Bytes rebuild_romp(const uint8_t* p, const uint8_t* e, const Model& m) {
    size_t hl = get_v(p, e); const uint8_t* head = p; if (hl > size_t(e - p)) throw std::runtime_error("ricetta"); p += hl;
    size_t tl = get_v(p, e); const uint8_t* tail = p; if (tl > size_t(e - p)) throw std::runtime_error("ricetta"); p += tl;
    Header h = parse_header(head, hl);
    Bytes out(head, head + hl); uint32_t niv = h.restart ? (h.mcus + h.restart - 1) / h.restart : 1;
    Context x(m);
    for (uint32_t v = 0; v < niv; v++) {
        size_t bl = get_v(p, e); if (bl > size_t(e - p)) throw std::runtime_error("ricetta");
        BitReader r(p, bl); p += bl; BitWriter w; w.out.reserve(bl + bl / 3); int in[4] = {0, 0, 0, 0}, last[4] = {0, 0, 0, 0}; Block b;
        auto next = [&](unsigned ctx) {
            int32_t t = m.slot[ctx];
            if (t >= 0) { unsigned s = m.codes[t].dec(r); if (s != (ctx < m.n_ac() ? ESC_AC : ESC_DC)) return s; }
            return m.codes[m.fallback_of(ctx)].dec(r);
        };
        for (uint32_t mc = mcus_in(h, v); mc; mc--)
            for (int c : h.mcu_comp) {
                const Comp& k = h.comps[c]; int cls = c ? 1 : 0; uint8_t size[64] = {};
                unsigned s = next(x.dc(c)); if (s > 15) throw std::runtime_error("DC"); size[0] = uint8_t(s);
                in[c] += extend(r.get(s), s); enc_dc(w, h.dc[k.td], in[c] - last[c]); last[c] = in[c];
                uint32_t intra = m.ratio[cls * 64][s]; b.fill(0);
                for (int z = 1; z < 64;) {
                    unsigned rs = next(x.ac(c, z, intra)); unsigned run = rs >> 4, n = rs & 15;
                    if (!n) { if (run == 15) { z += 16; continue; } if (!run) break; throw std::runtime_error("AC"); }
                    z += run; if (z > 63) throw std::runtime_error("AC oltre il blocco");
                    b[z] = int16_t(extend(r.get(n), n)); size[z] = uint8_t(n); intra += m.ratio[cls * 64 + z][n]; z++;
                }
                enc_ac(w, h.ac[k.ta], b); x.push(c, size);
            }
        unsigned pad = r.get(3); if (pad) w.put(r.get(pad), pad);
        Bytes y = w.finish();
        if (v) { out.push_back(0xff); out.push_back(uint8_t(0xd0 + ((v - 1) & 7))); }
        stuff(out, y);
    }
    out.insert(out.end(), tail, tail + tl);
    return out;
}

// Ricodificatore a contesti dei coefficienti JPEG, ritorno identico al byte. Ogni bit e' predetto da piu' modelli
// combinati da un mescolatore logistico in virgola mobile: si rilegge solo con lo stesso eseguibile. Varianti (bit):
//  1 K      contesto dal salto LF con i vicini sinistro e sopra
//  2 DC4    predizione dei primi AC dai DC di tutti i vicini (anche destra e sotto)
//  4 BORDO  predizione di riga e colonna 0 dalla continuita' con i blocchi interi a sinistra e sopra
//  8 DCFINE DC codificato per ultimo dal bordo (ordine di Lepton); esclude K e DC4
//  lfc pack <src> <dir> <thread> <variante> | unpack <src> <dir> <thread> <variante>
#include "common.hpp"
#include "lf.hpp"
struct P { uint16_t p = 32768, n = 0; };
static constexpr int LIM = 255; static constexpr float LR = 0.004f;   // regolati su una foto ogni dieci
static inline void adapt(P& s, int b) { int d = int(s.n) + 2; if (b) s.p = uint16_t(s.p - s.p / d); else s.p = uint16_t(s.p + (65535 - s.p) / d); if (s.n < LIM) s.n++; }
static constexpr int NIN = 8;
struct In { P* p[NIN]; int n = 0; void add(P& x) { p[n++] = &x; } };
struct Wt { float w[NIN + 1]; };
static const auto STRETCH = [] { std::array<float, 4096> t{}; for (int i = 0; i < 4096; i++) { double p = (i + 0.5) / 4096; t[i] = float(std::log(p / (1 - p))); } return t; }();
// probabilita' di un 1 (16 bit) dalla combinazione logistica dei modelli; P::p e' la probabilita' di uno 0
struct Mixed { float st[NIN + 1], pr; int n; uint32_t p1;
    Mixed(const In& in, const Wt& w) { n = in.n; float d = 0; for (int i = 0; i < n; i++) { st[i] = STRETCH[(65535 - in.p[i]->p) >> 4]; d += w.w[i] * st[i]; } st[n] = 0.5f; d += w.w[n] * st[n];
        d = std::clamp(d, -20.f, 20.f); pr = 1 / (1 + std::exp(-d)); p1 = std::clamp<uint32_t>(uint32_t(pr * 65536), 16, 65520); }
    void update(const In& in, Wt& w, int b) const { float err = LR * (b - pr); for (int i = 0; i <= n; i++) w.w[i] += err * st[i]; for (int i = 0; i < n; i++) adapt(*in.p[i], b); } };
struct Enc { static constexpr bool enc = true; uint64_t low = 0; uint32_t range = 0xffffffffu; uint8_t cache = 0; uint64_t pend = 1; Bytes out;
    void shift() { if (uint32_t(low) < 0xff000000u || (low >> 32)) { uint8_t c = cache, carry = uint8_t(low >> 32); do { out.push_back(uint8_t(c + carry)); c = 0xff; } while (--pend); cache = uint8_t(low >> 24); } pend++; low = (low & 0xffffff) << 8; }
    void code_(uint32_t p0, int b) { uint32_t m = (range >> 16) * p0; if (!b) range = m; else low += m, range -= m; while (range < (1u << 24)) range <<= 8, shift(); }
    int bit(P& s, int b) { code_(std::clamp<uint32_t>(s.p, 32, 65503), b); adapt(s, b); return b; }
    int mix(const In& in, Wt& w, int b) { Mixed x(in, w); code_(65536 - x.p1, b); x.update(in, w, b); return b; }
    void finish() { for (int i = 0; i < 5; i++) shift(); } };
struct Dec { static constexpr bool enc = false; const uint8_t* p; const uint8_t* e; uint32_t range = 0xffffffffu, code = 0;
    uint8_t next() { return p < e ? *p++ : 0; }
    Dec(const uint8_t* a, const uint8_t* b) : p(a), e(b) { for (int i = 0; i < 5; i++) code = code << 8 | next(); }
    int code_(uint32_t p0) { uint32_t m = (range >> 16) * p0; int b; if (code < m) range = m, b = 0; else code -= m, range -= m, b = 1; while (range < (1u << 24)) range <<= 8, code = code << 8 | next(); return b; }
    int bit(P& s, int) { int b = code_(std::clamp<uint32_t>(s.p, 32, 65503)); adapt(s, b); return b; }
    int mix(const In& in, Wt& w, int) { Mixed x(in, w); int b = code_(65536 - x.p1); x.update(in, w, b); return b; } };
struct Models {                                  // [luma/croma][...]
    P m1[2][64][14][14], m2[2][64][14][14], m3[2][64][28][14], m4[2][64][6][12][14], m5[2][64][13][13][14], m6[2][64][13][13][14];
    P s1[2][64][3][3], s2[2][64][28], s3[2][64][3][3][6], s4[2][64][3][3], man[2][64][14][14], manp[2][28][14];
    P cnt[2][12][64], ecnt[2][2][8][8][8];
    P dlen[2][14][14], dsgn[2][3], dman[2][14][14];
    Wt wl[2][14], wl2[2][64], ws[2][64];
    Models() { auto init = [](Wt* a, int n, float v) { for (int i = 0; i < n; i++) for (auto& x : a[i].w) x = v; }; init(&wl[0][0], 28, 0.2f); init(&wl2[0][0], 128, 0.2f); init(&ws[0][0], 128, 0.2f); }
};
static int bw(int v) { return std::bit_width(unsigned(std::abs(v))); }
// lunghezza (unaria), segno, mantissa: i due bit alti con contesto, il resto a contesto fisso per posizione
template <class C> static int value(C& c, P* len, P& sgn, P (*man)[14], int v) {
    int a = std::abs(v), want = bw(v), l = 0; while (l < 13 && c.bit(len[l], C::enc ? want > l : 0)) l++; if (!l) return 0;
    int s = c.bit(sgn, C::enc ? v < 0 : 0), x = 1; for (int k = l - 2; k >= 0; k--) x = x << 1 | c.bit(man[l][k], C::enc ? (a >> k) & 1 : 0);
    return s ? -x : x;
}
static int med(int l, int t, int tl) { return tl >= std::max(l, t) ? std::min(l, t) : tl <= std::min(l, t) ? std::max(l, t) : l + t - tl; }
static const auto INNER = [] { std::vector<int> v; for (int z = 1; z < 64; z++) if (zz[z] % 8 && zz[z] / 8) v.push_back(z); return v; }();

template <class C> static void codec(C& c, Img& m, int var) {
    auto M = std::make_unique<Models>();
    const bool LAST = var & 8, K = (var & 1) && !LAST, DC4 = (var & 2) && !LAST, EG = var & 4;
    for (size_t comp = 0; comp < m.p.size(); comp++) {
        Plane& p = m.p[comp]; const int ch = comp > 0, W = p.w;
        if (!LAST) for (int y = 0; y < p.h; y++) for (int x = 0; x < W; x++) {          // piano LF
            size_t i = size_t(y) * W + x; int l = x ? p.b[i - 1][0] : y ? p.b[i - W][0] : 0, t = y ? p.b[i - W][0] : l, tl = x && y ? p.b[i - W - 1][0] : t;
            int pr = med(l, t, tl), ctx = std::min(13, bw(std::abs(l - tl) + std::abs(t - tl)));
            p.b[i][0] = int16_t(pr + value(c, M->dlen[ch][ctx], M->dsgn[ch][0], M->dman[ch], C::enc ? p.b[i][0] - pr : 0));
        }
        std::vector<Nat> D(EG || LAST ? p.b.size() : 0); std::vector<uint8_t> nz(p.b.size(), 0);
        for (int y = 0; y < p.h; y++) for (int x = 0; x < W; x++) {
            size_t i = size_t(y) * W + x; Block& b = p.b[i];
            const Block* L = x ? &p.b[i - 1] : nullptr; const Block* T = y ? &p.b[i - W] : nullptr; const Block* TL = x && y ? &p.b[i - W - 1] : nullptr;
            int lf = 0, sl = 0, st = 0;
            if (K) { int a = L ? (b[0] - (*L)[0]) * p.q[0] : 0, d = T ? (b[0] - (*T)[0]) * p.q[0] : 0; lf = std::min(4, (bw(std::max(std::abs(a), std::abs(d))) + 1) / 2 - 0); sl = a > 0 ? 1 : a < 0 ? 2 : 0; st = d > 0 ? 1 : d < 0 ? 2 : 0; }
            if (EG || LAST) { D[i].fill(0); D[i][0] = float(b[0]) * p.q[0]; }
            auto avg = [&](int z) { int a = L ? std::abs((*L)[z]) : 0, t = T ? std::abs((*T)[z]) : 0, d = TL ? std::abs((*TL)[z]) : 0; if (!L) a = t; if (!T) t = a; if (!TL) d = (a + t) / 2; return (13 * a + 13 * t + 6 * d) / 32.0; };
            auto one = [&](int z, int left, float pred, bool has) {                      // un coefficiente AC
                int n = zz[z]; int a = std::min(13, int(std::bit_width(unsigned(avg(z) * 4))));
                int pm = has ? std::min(13, int(std::bit_width(unsigned(std::fabs(pred) * 4)))) : 0, pb = has ? 1 + pm + (pred < 0 ? 13 : 0) : 0;
                int lv = L ? std::min(12, bw((*L)[z])) : 12, tv = T ? std::min(12, bw((*T)[z])) : 12;
                int u = n % 8, v0 = n / 8;                                     // vicini nello stesso blocco, gia' scritti
                int bu = u >= 2 ? b[UNZZ[n - 1]] : u == 0 ? b[UNZZ[n + 1]] : 0, bv = v0 >= 2 ? b[UNZZ[n - 8]] : v0 == 0 ? b[UNZZ[n + 8]] : 0;
                int want = C::enc ? std::abs(b[z]) : 0, wl = bw(want), l = 0;
                while (l < 13) {
                    In in; in.add(M->m1[ch][n][a][l]); in.add(M->m2[ch][n][bw(left)][l]);
                    if (DC4 || EG) in.add(M->m3[ch][n][pb][l]);
                    if (K) in.add(M->m4[ch][n][lf][a / 2 + (a > 11)][l]);
                    in.add(M->m5[ch][n][lv][tv][l]); in.add(M->m6[ch][n][std::min(12, bw(bu))][std::min(12, bw(bv))][l]);
                    Wt& w = has && l == 0 ? M->wl2[ch][n] : M->wl[ch][l];
                    if (!c.mix(in, w, C::enc ? wl > l : 0)) break; l++;
                }
                int val = 0;
                if (l) {
                    auto sg = [](int q) { return q > 0 ? 1 : q < 0 ? 2 : 0; };
                    In in; in.add(M->s1[ch][n][L ? sg((*L)[z]) : 0][T ? sg((*T)[z]) : 0]);
                    if (DC4 || EG) in.add(M->s2[ch][n][pb]);
                    if (K) in.add(M->s3[ch][n][sl][st][std::min(5, lf)]);
                    in.add(M->s4[ch][n][sg(bu)][sg(bv)]);
                    int sign = c.mix(in, M->ws[ch][n], C::enc ? b[z] < 0 : 0), x = 1;
                    for (int k = l - 2; k >= 0; k--) { P& m = has && k >= l - 3 ? M->manp[ch][pb][k] : M->man[ch][n][l][k]; x = x << 1 | c.bit(m, C::enc ? (want >> k) & 1 : 0); }
                    val = sign ? -x : x;
                }
                b[z] = int16_t(val); if (EG || LAST) D[i][n] = float(val) * p.q[z];
                return val;
            };
            // interni 7x7
            int ni = 0; if constexpr (C::enc) for (int z : INNER) ni += b[z] != 0;
            int ctx = std::min(11, bw(x && y ? (nz[i - 1] + nz[i - W] + 1) / 2 : x ? nz[i - 1] : y ? nz[i - W] : 0) + (lf > 2 ? 6 : 0));
            { int node = 1; for (int k = 5; k >= 0; k--) node = node << 1 | c.bit(M->cnt[ch][ctx][node], C::enc ? (ni >> k) & 1 : 0); ni = node - 64; }
            int left = ni;
            for (int z : INNER) { if (!left) { b[z] = 0; continue; }
                float pred = 0; bool has = false; if (DC4 && z == 4) pred = dc_predf(p, x, y, 9), has = true;
                if (one(z, left, pred, has)) left--; }
            // riga v=0 (da sopra) e colonna u=0 (da sinistra)
            for (int e = 0; e < 2; e++) {
                int step = e ? 8 : 1, cnt = 0; if constexpr (C::enc) for (int k = 1; k < 8; k++) cnt += b[UNZZ[k * step]] != 0;
                { int node = 1; for (int k = 2; k >= 0; k--) node = node << 1 | c.bit(M->ecnt[ch][e][std::min(7, (ni + 3) / 4)][lf > 7 ? 7 : lf][node], C::enc ? (cnt >> k) & 1 : 0); cnt = node - 8; }
                int lft = cnt, dir = e ? 0 : 1; bool nb = dir ? T != nullptr : L != nullptr;
                for (int k = 1; k < 8; k++) { int n = k * step, z = UNZZ[n]; if (!lft) { b[z] = 0; continue; }
                    float pred = 0; bool has = false;
                    if (EG && nb) pred = edge_value(D[i], D[i - (dir ? W : 1)], dir, n) / p.q[z], has = true;
                    else if (DC4 && k <= 2) pred = dc_predf(p, x, y, n), has = true;
                    if (one(z, lft, pred, has)) lft--; }
                ni += cnt;
            }
            nz[i] = uint8_t(std::min(63, ni));
            if (LAST) {                                                                   // DC dal bordo, per ultimo
                float sum = 0, q0 = p.q[0]; int got = 0; float est[2] = {0, 0};
                D[i][0] = 0;
                for (int dir = 0; dir < 2; dir++) { if (dir ? !y : !x) continue; const Nat& N = D[i - (dir ? W : 1)]; int stp = dir ? 8 : 1;
                    float there = 0, here = 0; for (int k = 0; k < 8; k++) there += N[k * stp] * (k & 1 ? -EDGE[k] : EDGE[k]); for (int k = 1; k < 8; k++) here += D[i][k * stp] * EDGE[k];
                    est[got] = (there - here) / EDGE[0] / q0; sum += est[got++]; }
                int pr = got ? int(std::lround(sum / got)) : 0, spread = got == 2 ? std::min(13, bw(int(std::lround(est[0] - est[1])))) : 13;
                b[0] = int16_t(pr + value(c, M->dlen[ch][spread], M->dsgn[ch][0], M->dman[ch], C::enc ? b[0] - pr : 0));
                D[i][0] = float(b[0]) * q0;
            }
        }
    }
}
int main(int argc, char** argv) {
    std::string cmd = argv[1]; Store s; s.read_src(argv[2]); s.dir = argv[3]; unsigned th = atoi(argv[4]); int var = atoi(argv[5]);
    auto open_ = [&](int i) { Bytes d = slurp(s.bin(i)); uint8_t coded = d.back(); d.pop_back();
        if (coded) { const uint8_t* p = d.data(); Img m; get_shell(p, m, nullptr); Dec c(p, d.data() + d.size()); codec(c, m, var); d = assemble(m); } return d; };
    if (cmd == "latency") {                       // stesse 300 richieste delle altre prove
        std::mt19937 g(42); std::vector<double> ms; size_t err = 0;
        for (int k = 0; k < 300; k++) { int i = s.items[g() % s.items.size()]; auto t = Clock::now(); Bytes d = open_(i); ms.push_back(std::chrono::duration<double>(Clock::now() - t).count() * 1000); err += sha(d) != s.u[i].sha; }
        std::sort(ms.begin(), ms.end()); printf("{\"var\":%d,\"prova\":\"latency\",\"errori\":%zu,\"p50_ms\":%.0f,\"p95_ms\":%.0f,\"p99_ms\":%.0f}\n", var, err, ms[150], ms[285], ms[297]); return 0; }
    std::atomic<size_t> S{0}, A{0}, bad{0}, raw{0}; auto t0 = Clock::now();
    parallel(s.u.size(), th, [&](size_t i) {
        try {
            if (cmd == "pack") {
                Bytes d = slurp(s.u[i].path), o; Img m;
                if (decompose(d, m)) { put_shell(o, m, nullptr); Enc c; Img w = m; codec(c, w, var); c.finish(); o.insert(o.end(), c.out.begin(), c.out.end()); o.push_back(1); }
                else o = d, o.push_back(0), raw++;
                S += d.size(); A += o.size() - 1; spit(s.bin(int(i)), o);
            } else {
                Bytes d = open_(int(i));
                if (sha(d) != s.u[i].sha) bad++; else S += d.size();
            }
        } catch (const std::exception&) { bad++; }
    });
    double secs = std::chrono::duration<double>(Clock::now() - t0).count();
    printf("{\"var\":%d,\"prova\":\"%s\",\"originali\":%zu,\"archivio\":%zu,\"non_convertiti\":%zu,\"errori\":%zu,\"secondi\":%.1f,\"cpu_secondi\":%.1f,\"peak_rss_mib\":%ld}\n",
           var, cmd.c_str(), S.load(), A.load(), raw.load(), bad.load(), secs, cpu(), rss());
}

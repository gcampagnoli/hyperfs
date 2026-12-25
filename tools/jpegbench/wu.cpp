// Ricostruzione del metodo di Wu e altri (TIP 2016). Dalle slide: struttura a MST, trasformazione geometrica e
// fotometrica, modo intra/inter, residuo nel dominio DCT, classi DC/AC e contatori dei non nulli, codifica aritmetica.
// Scelte nostre (non note): descrittori, angoli di Harris + RANSAC, blocchi 16x16, modi intra, contesti esatti.
//   wu pack <sorgenti> <cartella> <thread> [catena massima, 0 = senza limite]
//   wu latency <sorgenti> <cartella> <richieste> | unpack <sorgenti> <cartella> <thread>
#include <functional>
#include "common.hpp"
#include <cmath>
#include <numeric>

static const int zz[64] = {0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63};
static const auto COS = [] { std::array<std::array<float, 8>, 8> c; for (int u = 0; u < 8; u++) for (int x = 0; x < 8; x++) c[u][x] = float((u ? 0.5 : std::sqrt(0.125)) * std::cos((2 * x + 1) * u * M_PI / 16)); return c; }();

struct Pix { int w = 0, h = 0; std::vector<uint8_t> v; void init(int W, int H) { w = W; h = H; v.assign(size_t(W) * H, 128); }
    uint8_t at(int x, int y) const { return v[size_t(std::clamp(y, 0, h - 1)) * w + std::clamp(x, 0, w - 1)]; } };

static void idct_block(const Block& b, const std::array<uint16_t, 64>& q, Pix& p, int bx, int by) {
    float F[64] = {0}, t[64];
    for (int k = 0; k < 64; k++) F[zz[k]] = float(b[k]) * q[k];
    for (int v = 0; v < 8; v++) for (int x = 0; x < 8; x++) { float s = 0; for (int u = 0; u < 8; u++) s += COS[u][x] * F[v * 8 + u]; t[v * 8 + x] = s; }
    for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++) { float s = 0; for (int v = 0; v < 8; v++) s += COS[v][y] * t[v * 8 + x]; p.v[size_t(by * 8 + y) * p.w + bx * 8 + x] = uint8_t(std::clamp(int(std::lrintf(s)) + 128, 0, 255)); }
}
static void predict_q(const uint8_t* src, int stride, const std::array<uint16_t, 64>& q, Block& out) {   // FDCT + quantizzazione
    float t[64], F[64];
    for (int y = 0; y < 8; y++) for (int u = 0; u < 8; u++) { float s = 0; for (int x = 0; x < 8; x++) s += COS[u][x] * (float(src[y * stride + x]) - 128); t[y * 8 + u] = s; }
    for (int v = 0; v < 8; v++) for (int u = 0; u < 8; u++) { float s = 0; for (int y = 0; y < 8; y++) s += COS[v][y] * t[y * 8 + u]; F[v * 8 + u] = s; }
    for (int k = 0; k < 64; k++) out[k] = int16_t(std::lrintf(F[zz[k]] / q[k]));
}
static Pix pixels(const Plane& p) { Pix o; o.init(p.w * 8, p.h * 8); for (int y = 0; y < p.h; y++) for (int x = 0; x < p.w; x++) idct_block(p.b[size_t(y) * p.w + x], p.q, o, x, y); return o; }

// ---------- struttura di predizione (dominio delle caratteristiche) ----------
struct Kp { float x, y; std::array<float, 64> d; };
struct Feat { bool ok = false; float scale = 1; std::array<float, 1024> thumb{}; std::vector<Kp> kp; };
static Feat extract(const Img& m) {
    Feat f; f.ok = true; const Plane& p = m.p[0]; const auto& h = m.h;
    for (int y = 0; y < 32; y++) for (int x = 0; x < 32; x++) f.thumb[y * 32 + x] = float(p.b[size_t(y * p.h / 32) * p.w + x * p.w / 32][0]) * p.q[0] / 8;
    float mean = std::accumulate(f.thumb.begin(), f.thumb.end(), 0.f) / 1024, nn = 0; for (auto& v : f.thumb) v -= mean, nn += v * v; for (auto& v : f.thumb) v /= std::sqrt(nn) + 1e-6f;
    Pix full = pixels(p); int step = std::max(1, (int(std::max(h.width, h.height)) + 639) / 640), W = int(h.width) / step, H = int(h.height) / step; f.scale = float(step);
    if (W < 48 || H < 48) return f;
    std::vector<float> g(size_t(W) * H), bl(g.size()), R(g.size());
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) { int s = 0; for (int j = 0; j < step; j++) for (int i = 0; i < step; i++) s += full.v[size_t(y * step + j) * full.w + x * step + i]; g[size_t(y) * W + x] = float(s) / (step * step); }
    bl = g; for (int y = 1; y < H - 1; y++) for (int x = 1; x < W - 1; x++) { float s = 0; for (int j = -1; j <= 1; j++) for (int i = -1; i <= 1; i++) s += g[size_t(y + j) * W + x + i]; bl[size_t(y) * W + x] = s / 9; }
    for (int y = 3; y < H - 3; y++) for (int x = 3; x < W - 3; x++) {
        float a = 0, b = 0, c = 0; for (int j = -2; j <= 2; j++) for (int i = -2; i <= 2; i++) { size_t o = size_t(y + j) * W + x + i; float dx = bl[o + 1] - bl[o - 1], dy = bl[o + W] - bl[o - W]; a += dx * dx; b += dy * dy; c += dx * dy; }
        R[size_t(y) * W + x] = a * b - c * c - 0.04f * (a + b) * (a + b);
    }
    std::vector<std::pair<float, int>> pk;
    for (int y = 16; y < H - 16; y++) for (int x = 16; x < W - 16; x++) { float v = R[size_t(y) * W + x]; if (v <= 1000) continue; bool top = true; for (int j = -3; j <= 3 && top; j++) for (int i = -3; i <= 3; i++) if (R[size_t(y + j) * W + x + i] > v) { top = false; break; } if (top) pk.push_back({v, y * W + x}); }
    std::sort(pk.rbegin(), pk.rend()); if (pk.size() > 400) pk.resize(400);
    for (auto& [v, o] : pk) {
        Kp k{float(o % W), float(o / W), {}}; float mu = 0, s = 0;
        for (int j = 0; j < 8; j++) for (int i = 0; i < 8; i++) mu += k.d[j * 8 + i] = bl[size_t(int(k.y) - 14 + 4 * j) * W + int(k.x) - 14 + 4 * i];
        for (auto& d : k.d) d -= mu / 64, s += d * d; for (auto& d : k.d) d /= std::sqrt(s) + 1e-6f; f.kp.push_back(k);
    }
    return f;
}
using Hom = std::array<float, 9>;
static bool solve(double A[8][9]) {
    for (int c = 0; c < 8; c++) { int p = c; for (int r = c + 1; r < 8; r++) if (std::fabs(A[r][c]) > std::fabs(A[p][c])) p = r; if (std::fabs(A[p][c]) < 1e-9) return false; std::swap(A[p], A[c]);
        for (int r = 0; r < 8; r++) if (r != c) { double k = A[r][c] / A[c][c]; for (int j = c; j < 9; j++) A[r][j] -= k * A[c][j]; } }
    for (int c = 0; c < 8; c++) A[c][8] /= A[c][c]; return true;
}
// H manda i punti di a in quelli di b (coordinate di luminanza a piena risoluzione); ritorna gli inlier
static int match(const Feat& a, const Feat& b, Hom& H) {
    if (a.kp.size() < 8 || b.kp.size() < 8) return 0;
    auto nearest = [](const Kp& k, const std::vector<Kp>& v, bool ratio) { float b1 = -2, b2 = -2; int at = -1; for (size_t i = 0; i < v.size(); i++) { float s = 0; for (int z = 0; z < 64; z++) s += k.d[z] * v[i].d[z]; if (s > b1) b2 = b1, b1 = s, at = int(i); else if (s > b2) b2 = s; }
        return b1 > 0.7f && (!ratio || (1 - b1) < 0.64f * (1 - b2)) ? at : -1; };
    std::vector<std::array<double, 4>> m;
    for (size_t i = 0; i < a.kp.size(); i++) { int j = nearest(a.kp[i], b.kp, true); if (j >= 0 && nearest(b.kp[j], a.kp, false) == int(i)) m.push_back({a.kp[i].x / 320.0, a.kp[i].y / 320.0, b.kp[j].x / 320.0, b.kp[j].y / 320.0}); }
    if (m.size() < 8) return 0;
    const double sb = 320.0 * b.scale, thr = std::pow(3.0 / 320, 2); std::mt19937 g(1); int best = 0; std::vector<int> in, cur;
    auto row = [](const std::array<double, 4>& p, double r0[9], double r1[9]) { double x = p[0], y = p[1], X = p[2], Y = p[3]; double u[9] = {x, y, 1, 0, 0, 0, -X * x, -X * y, X}, v[9] = {0, 0, 0, x, y, 1, -Y * x, -Y * y, Y}; std::copy_n(u, 9, r0); std::copy_n(v, 9, r1); };
    for (int it = 0; it < 500; it++) {
        double A[8][9]; int id[4]; for (int k = 0; k < 4; k++) id[k] = int(g() % m.size());
        for (int k = 0; k < 4; k++) row(m[id[k]], A[2 * k], A[2 * k + 1]);
        if (!solve(A)) continue;
        cur.clear(); for (size_t i = 0; i < m.size(); i++) { double x = m[i][0], y = m[i][1], w = A[6][8] * x + A[7][8] * y + 1; double dx = (A[0][8] * x + A[1][8] * y + A[2][8]) / w - m[i][2], dy = (A[3][8] * x + A[4][8] * y + A[5][8]) / w - m[i][3]; if (dx * dx + dy * dy < thr) cur.push_back(int(i)); }
        if (int(cur.size()) > best) best = int(cur.size()), in = cur;
    }
    if (best < 8) return 0;
    double N[8][9] = {{0}};                                       // minimi quadrati sugli inlier
    for (int i : in) { double r0[9], r1[9]; row(m[i], r0, r1); for (double* r : {r0, r1}) for (int p = 0; p < 8; p++) for (int q = 0; q < 9; q++) N[p][q] += r[p] * r[q]; }
    if (!solve(N)) return 0;
    double sa = 320.0 * a.scale;
    H = {float(N[0][8] * sb / sa), float(N[1][8] * sb / sa), float(N[2][8] * sb), float(N[3][8] * sb / sa), float(N[4][8] * sb / sa), float(N[5][8] * sb), float(N[6][8] / sa), float(N[7][8] / sa), 1.f};
    return best;
}

// ---------- compensazione globale ----------
struct Ref { bool ok = false; Pix p; };
static Ref warp(const Img& child, int c, const Img& par, const Pix& src, const Hom& H) {
    Ref r; const Plane& a = child.p[c]; const Plane& b = par.p[c]; r.ok = true; r.p.init(a.w * 8, a.h * 8);
    int W = int(par.h.width) / b.hs, Hh = int(par.h.height) / b.vs;
    for (int y = 0; y < r.p.h; y++) for (int x = 0; x < r.p.w; x++) {
        float X = (x + .5f) * a.hs - .5f, Y = (y + .5f) * a.vs - .5f, w = H[6] * X + H[7] * Y + H[8]; if (std::fabs(w) < 1e-6f) continue;
        float u = ((H[0] * X + H[1] * Y + H[2]) / w + .5f) / b.hs - .5f, v = ((H[3] * X + H[4] * Y + H[5]) / w + .5f) / b.vs - .5f;
        if (!(u >= 0 && v >= 0 && u <= W - 1 && v <= Hh - 1)) continue;
        int x0 = int(u), y0 = int(v); float fx = u - x0, fy = v - y0;
        float s = src.at(x0, y0) * (1 - fx) * (1 - fy) + src.at(x0 + 1, y0) * fx * (1 - fy) + src.at(x0, y0 + 1) * (1 - fx) * fy + src.at(x0 + 1, y0 + 1) * fx * fy;
        r.p.v[size_t(y) * r.p.w + x] = uint8_t(s + .5f);
    }
    return r;
}
static void adjust(Pix& p, float a, float b) { for (auto& v : p.v) v = uint8_t(std::clamp(int(std::lrintf(a * v + b)), 0, 255)); }

// ---------- predizione a blocchi 16x16 ----------
struct Mode { uint8_t m = 0; int8_t dx = 0, dy = 0; };            // 0 DC, 1 orizz., 2 vert., 3 planare, 4 inter (mezzi pixel)
static void predict(const Mode& md, const Pix& rec, const Pix* ref, int x0, int y0, uint8_t out[256]) {
    if (md.m == 4) { for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) { int X = 2 * (x0 + x) + md.dx, Y = 2 * (y0 + y) + md.dy, ix = X >> 1, iy = Y >> 1, fx = X & 1, fy = Y & 1;
        out[y * 16 + x] = uint8_t((ref->at(ix, iy) + ref->at(ix + fx, iy) + ref->at(ix, iy + fy) + ref->at(ix + fx, iy + fy) + 2) / 4); } return; }
    int top[16], left[16]; bool ht = y0 > 0, hl = x0 > 0;
    for (int i = 0; i < 16; i++) { top[i] = ht ? rec.at(x0 + i, y0 - 1) : 128; left[i] = hl ? rec.at(x0 - 1, y0 + i) : 128; }
    if (!ht && hl) std::fill(top, top + 16, left[0]); if (!hl && ht) std::fill(left, left + 16, top[0]);
    int dc = (std::accumulate(top, top + 16, 0) + std::accumulate(left, left + 16, 0) + 16) / 32;
    for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++)
        out[y * 16 + x] = uint8_t(md.m == 0 ? dc : md.m == 1 ? left[y] : md.m == 2 ? top[x] : ((15 - x) * left[y] + (x + 1) * top[15] + (15 - y) * top[x] + (y + 1) * left[15] + 16) / 32);
}

// ---------- codifica aritmetica adattiva ----------
struct Enc { static constexpr bool enc = true; uint64_t low = 0; uint32_t range = 0xffffffffu; uint8_t cache = 0; uint64_t pend = 1; Bytes out;
    void shift() { if (uint32_t(low) < 0xff000000u || (low >> 32)) { uint8_t c = cache, carry = uint8_t(low >> 32); do { out.push_back(uint8_t(c + carry)); c = 0xff; } while (--pend); cache = uint8_t(low >> 24); } pend++; low = (low & 0xffffff) << 8; }
    int bit(uint16_t& p, int b) { uint32_t m = (range >> 12) * p; if (!b) range = m, p += (4096 - p) >> 4; else low += m, range -= m, p -= p >> 4; while (range < (1u << 24)) range <<= 8, shift(); return b; }
    void finish() { for (int i = 0; i < 5; i++) shift(); } };
struct Dec { static constexpr bool enc = false; const uint8_t* p; const uint8_t* e; uint32_t range = 0xffffffffu, code = 0;
    uint8_t next() { return p < e ? *p++ : 0; }
    Dec(const uint8_t* a, const uint8_t* b) : p(a), e(b) { for (int i = 0; i < 5; i++) code = code << 8 | next(); }
    int bit(uint16_t& pr, int) { uint32_t m = (range >> 12) * pr; int b; if (code < m) range = m, pr += (4096 - pr) >> 4, b = 0; else code -= m, range -= m, pr -= pr >> 4, b = 1; while (range < (1u << 24)) range <<= 8, code = code << 8 | next(); return b; } };

struct Models {
    uint16_t mode[6][8], mv[2][3][40], n[2][3][8][64], len[2][4][64][8][16], sign[2][3], man[2][4][16][16], dclen[2][16][16];
    Models() { auto* a = reinterpret_cast<uint16_t*>(this); std::fill(a, a + sizeof(*this) / 2, 2048); }
};
template <class C> static int unary(C& c, uint16_t* p, int v, int max) { int i = 0; for (; i < max; i++) if (!c.bit(p[i], C::enc ? v > i : 0)) break; return i; }
template <class C> static int value(C& c, uint16_t* lenp, uint16_t* manp, uint16_t& sign, int v) {   // lunghezza, segno, piani di bit
    int a = std::abs(v), l = unary(c, lenp, std::bit_width(unsigned(a)), 15); if (!l) return 0;
    int s = c.bit(sign, C::enc ? v < 0 : 0), x = 1; for (int k = l - 2; k >= 0; k--) x = x << 1 | c.bit(manp[k], C::enc ? (a >> k) & 1 : 0);
    return s ? -x : x;
}
static const int GRP_N[3] = {7, 7, 49};
static const auto GRP = [] { std::array<std::vector<int>, 3> g; for (int k = 1; k < 64; k++) { int z = zz[k]; g[z < 8 ? 0 : z % 8 == 0 ? 1 : 2].push_back(k); } return g; }();
static int bucket(int n) { return n < 3 ? n : n < 5 ? 3 : n < 9 ? 4 : n < 13 ? 5 : n < 25 ? 6 : 7; }

// Codifica o decodifica i piani di un'immagine. par == nullptr: solo intra.
template <class C> static void codec(C& c, Img& m, const std::vector<Ref>& ref) {
    auto M = std::make_unique<Models>();
    for (size_t comp = 0; comp < m.p.size(); comp++) {
        Plane& p = m.p[comp]; int chroma = comp > 0; Pix rec; rec.init(p.w * 8, p.h * 8); const Pix* r = comp < ref.size() && ref[comp].ok ? &ref[comp].p : nullptr;
        std::vector<std::array<uint8_t, 3>> nz(p.b.size(), {0, 0, 0}); std::vector<uint8_t> dcl(p.b.size(), 0);
        int mw = (p.w + 1) / 2; std::vector<Mode> modes(size_t(mw) * ((p.h + 1) / 2));
        for (int my = 0; my * 2 < p.h; my++) for (int mx = 0; mx < mw; mx++) {
            Mode md, left = mx ? modes[size_t(my) * mw + mx - 1] : Mode{}; uint8_t pred[256];
            std::vector<std::pair<int, int>> blk; for (int j = 0; j < 2; j++) for (int i = 0; i < 2; i++) if (2 * mx + i < p.w && 2 * my + j < p.h) blk.push_back({2 * mx + i, 2 * my + j});
            if constexpr (C::enc) {                                  // scelta del modo
                auto cost = [&](const Mode& t) { predict(t, rec, r, mx * 16, my * 16, pred); double s = t.m == 4 ? 4 + std::log2(1.0 + std::abs(t.dx - left.dx) + std::abs(t.dy - left.dy)) * 2 : 3;
                    for (auto [x, y] : blk) { Block q; predict_q(pred + (y - 2 * my) * 128 + (x - 2 * mx) * 8, 16, p.q, q); const Block& b = p.b[size_t(y) * p.w + x]; for (int k = 0; k < 64; k++) { int d = std::abs(b[k] - q[k]); if (d) s += 2 + 2 * std::log2(1.0 + d); } } return s; };
                for (auto [x, y] : blk) idct_block(p.b[size_t(y) * p.w + x], p.q, rec, x, y);   // originali = ricostruiti (senza perdita)
                double best = 1e30; for (uint8_t i = 0; i < 4; i++) { Mode t{i}; double s = cost(t); if (s < best) best = s, md = t; }
                if (r) {
                    uint8_t tgt[256]; for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) tgt[y * 16 + x] = rec.at(mx * 16 + x, my * 16 + y);
                    int bs = INT32_MAX; Mode mv{4};
                    auto sad = [&](Mode t) { predict(t, rec, r, mx * 16, my * 16, pred); int s = 0; for (int y = 0; y < 16 && s < bs; y++) for (int x = 0; x < 16; x++) s += std::abs(tgt[y * 16 + x] - pred[y * 16 + x]); if (s < bs) bs = s, mv = t; };
                    sad({4, 0, 0}); sad({4, left.dx, left.dy}); for (int dy = -8; dy <= 8; dy += 2) for (int dx = -8; dx <= 8; dx += 2) sad({4, int8_t(dx), int8_t(dy)});
                    Mode ctr = mv; for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) sad({4, int8_t(ctr.dx + dx), int8_t(ctr.dy + dy)});
                    if (cost(mv) < best) md = mv;
                }
            }
            int v = unary(c, M->mode[left.m], md.m, r ? 4 : 3); md.m = uint8_t(v);
            if (md.m == 4) { uint16_t* lp = M->mv[chroma][0]; uint16_t* mp = M->mv[chroma][1]; uint16_t& sg = M->mv[chroma][2][0];
                md.dx = int8_t(left.dx + value(c, lp, mp, sg, md.dx - left.dx)); md.dy = int8_t(left.dy + value(c, lp, mp, sg, md.dy - left.dy)); }
            else md.dx = md.dy = 0;
            modes[size_t(my) * mw + mx] = md; predict(md, rec, r, mx * 16, my * 16, pred);
            for (auto [x, y] : blk) {
                size_t i = size_t(y) * p.w + x; Block& b = p.b[i]; Block q; predict_q(pred + (y - 2 * my) * 128 + (x - 2 * mx) * 8, 16, p.q, q);
                int inter = md.m == 4, lc = ((x ? dcl[i - 1] : 0) + (y ? dcl[i - p.w] : 0) + 1) / 2;
                int res = value(c, M->dclen[inter][lc], M->man[chroma][3][0], M->sign[chroma][0], C::enc ? b[0] - q[0] : 0);
                dcl[i] = uint8_t(std::min<int>(15, std::bit_width(unsigned(std::abs(res))))); b[0] = int16_t(q[0] + res);
                for (int g = 0; g < 3; g++) {
                    int have = 0, cnt = 0; if (x) have += nz[i - 1][g], cnt++; if (y) have += nz[i - p.w][g], cnt++; int ctx = cnt ? bucket((have + cnt / 2) / cnt) : 0;
                    int n = 0; if constexpr (C::enc) for (int k : GRP[g]) n += b[k] != q[k];
                    int bits = g < 2 ? 3 : 6, node = 1; for (int k = bits - 1; k >= 0; k--) node = node << 1 | c.bit(M->n[chroma][g][ctx][node], C::enc ? (n >> k) & 1 : 0);
                    n = node - (1 << bits); if (n > GRP_N[g]) throw std::runtime_error("flusso"); nz[i][g] = uint8_t(n);
                    int left_n = n, z = 0;
                    for (int k : GRP[g]) {
                        int d = 0;
                        if (left_n) { int pos = g < 2 ? z : std::min(z, 48); d = value(c, M->len[chroma][g][pos][bucket(left_n)], M->man[chroma][g][std::min(left_n, 15)], M->sign[chroma][g], C::enc ? b[k] - q[k] : 0); if (d) left_n--; }
                        b[k] = int16_t(q[k] + d); z++;
                    }
                }
                idct_block(b, p.q, rec, x, y);
            }
        }
    }
}

static std::vector<Ref> references(const Img& m, const Img* par, const Hom& H, std::vector<std::pair<float, float>>& photo, bool fit) {
    std::vector<Ref> ref(m.p.size()); if (!par) return ref; photo.resize(m.p.size(), {1.f, 0.f});
    for (size_t c = 0; c < m.p.size() && c < par->p.size(); c++) {
        ref[c] = warp(m, int(c), *par, pixels(par->p[c]), H);
        if (fit) { Pix t = pixels(m.p[c]); double n = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;          // trasformazione fotometrica
            for (size_t i = 0; i < t.v.size(); i += 7) { double x = ref[c].p.v[i], y = t.v[i]; if (x == 128) continue; n++; sx += x; sy += y; sxx += x * x; sxy += x * y; }
            double den = n * sxx - sx * sx; if (n > 100 && den > 1) { float a = float((n * sxy - sx * sy) / den); if (a > 0.3f && a < 3) photo[c] = {a, float((sy - a * sx) / n)}; } }
        adjust(ref[c].p, photo[c].first, photo[c].second);
    }
    return ref;
}
static Img decode(const Store& s, int i) {
    Img m;
    if (!s.u[i].coded) { if (!decompose(slurp(s.u[i].path), m, false)) throw std::runtime_error("base"); return m; }
    Bytes d = slurp(s.bin(i)); const uint8_t* r = d.data(); int parent = int(get_v(r)) - 1; Img par; if (parent >= 0) par = decode(s, parent);
    get_shell(r, m, nullptr); Hom H{}; std::vector<std::pair<float, float>> photo;
    if (parent >= 0) { memcpy(H.data(), r, sizeof(H)); r += sizeof(H); photo.resize(m.p.size()); for (auto& ph : photo) { memcpy(&ph.first, r, 4); memcpy(&ph.second, r + 4, 4); r += 8; } }
    auto ref = references(m, parent >= 0 ? &par : nullptr, H, photo, false);
    Dec c(r, d.data() + d.size()); codec(c, m, ref); return m;
}
static Bytes encode(Img& m, const Img* par, int parent, const Hom& H) {
    Bytes o; put_v(o, uint64_t(par ? parent + 1 : 0)); put_shell(o, m, nullptr); std::vector<std::pair<float, float>> photo;
    auto ref = references(m, par, H, photo, true);
    if (par) { o.insert(o.end(), (const uint8_t*)H.data(), (const uint8_t*)H.data() + sizeof(H)); for (auto& ph : photo) { o.insert(o.end(), (uint8_t*)&ph.first, (uint8_t*)&ph.first + 4); o.insert(o.end(), (uint8_t*)&ph.second, (uint8_t*)&ph.second + 4); } }
    Enc c; codec(c, m, ref); c.finish(); o.insert(o.end(), c.out.begin() + 0, c.out.end()); return o;
}
int main(int argc, char** argv) {
    if (argc < 5) return 2;
    std::string cmd = argv[1]; Store s; s.read_src(argv[2]); s.dir = argv[3]; unsigned arg = std::stoul(argv[4]);
    if (cmd != "pack") return measure(cmd, s, decode, arg);
    int maxdepth = argc > 5 ? std::stoi(argv[5]) : 0;
    auto t0 = Clock::now(); size_t n = s.u.size(); std::vector<Feat> f(n);
    parallel(n, arg, [&](size_t i) { Bytes d = slurp(s.u[i].path); s.u[i].orig = s.u[i].stored = d.size(); Img m; if (decompose(d, m)) f[i] = extract(m); });
    struct Edge { int w, a, b; }; std::vector<std::vector<Edge>> found(n);
    parallel(n, arg, [&](size_t i) {                               // candidati per miniatura, peso = inlier dell'omografia
        if (!f[i].ok) return; std::vector<std::pair<float, int>> c;
        for (size_t j = 0; j < n; j++) { if (j == i || !f[j].ok) continue; float v = 0; for (int k = 0; k < 1024; k++) v += f[i].thumb[k] * f[j].thumb[k]; c.push_back({v, int(j)}); }
        size_t top = std::min<size_t>(12, c.size()); std::partial_sort(c.begin(), c.begin() + top, c.end(), std::greater<>());
        for (size_t k = 0; k < top; k++) { Hom H; int w = match(f[i], f[c[k].second], H); if (w >= 16) found[i].push_back({w, int(i), c[k].second}); }
    });
    std::vector<Edge> e; for (auto& v : found) e.insert(e.end(), v.begin(), v.end());
    std::stable_sort(e.begin(), e.end(), [](const Edge& a, const Edge& b) { return a.w > b.w; });
    std::vector<int> uf(n); std::iota(uf.begin(), uf.end(), 0); std::function<int(int)> root = [&](int x) { return uf[x] == x ? x : uf[x] = root(uf[x]); };
    std::vector<std::vector<int>> adj(n);                        // albero ricoprente di peso massimo
    for (auto& x : e) if (root(x.a) != root(x.b)) { uf[root(x.a)] = root(x.b); adj[x.a].push_back(x.b); adj[x.b].push_back(x.a); }
    std::vector<int> par(n, -1), depth(n, 0); std::vector<char> seen(n); std::vector<Hom> hom(n);
    for (size_t r = 0; r < n; r++) { if (seen[r]) continue; std::vector<int> q{int(r)}; seen[r] = 1;
        for (size_t h = 0; h < q.size(); h++) for (int v : adj[q[h]]) if (!seen[v]) { seen[v] = 1; q.push_back(v);
            if ((!maxdepth || depth[q[h]] < maxdepth) && match(f[v], f[q[h]], hom[v]) >= 16) par[v] = q[h], depth[v] = depth[q[h]] + 1; } }
    std::atomic<size_t> errors{0};
    parallel(n, arg, [&](size_t i) {
        if (!f[i].ok) return; Bytes d = slurp(s.u[i].path); Img m, p; decompose(d, m); if (par[i] >= 0) decompose(slurp(s.u[par[i]].path), p);
        Bytes o = encode(m, par[i] >= 0 ? &p : nullptr, par[i], hom[i]);
        if (o.size() < d.size()) { Rec& r = s.u[i]; r.coded = true; r.parent = par[i]; r.stored = o.size(); spit(s.bin(int(i)), o); }
    });
    for (size_t i = 0; i < n; i++) { int k = 0; for (int x = int(i); s.u[x].parent >= 0; x = s.u[x].parent) k++; s.u[i].depth = k; }
    parallel(n, arg, [&](size_t i) { if (s.u[i].coded && sha(serve(s, int(i), decode)) != s.u[i].sha) errors++; });
    size_t tree = 0; for (size_t i = 0; i < n; i++) tree += par[i] >= 0;
    char extra[64]; snprintf(extra, sizeof extra, ",\"figli_mst\":%zu", tree);
    report_pack(s, std::chrono::duration<double>(Clock::now() - t0).count(), errors.load(), extra);
}

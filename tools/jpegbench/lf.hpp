// Predittori dei coefficienti (ordine naturale n = v*8+u, v frequenza verticale).
#pragma once
static const int zz[64] = {0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63};
using Nat = std::array<float, 64>;
inline void dequant_block(const Block& b, const std::array<uint16_t, 64>& q, Nat& o) { for (int z = 0; z < 64; z++) o[zz[z]] = float(b[z]) * q[z]; }
inline std::vector<Nat> dequant(const Plane& p) { std::vector<Nat> d(p.b.size()); for (size_t i = 0; i < p.b.size(); i++) dequant_block(p.b[i], p.q, d[i]); return d; }
inline const auto UNZZ = [] { std::array<int, 64> a{}; for (int z = 0; z < 64; z++) a[zz[z]] = z; return a; }();
// e[u]: valore estrapolato al bordo (1.5*f(0) - 0.5*f(1)) della base u
inline const auto EDGE = [] { std::array<float, 8> e{}; for (int u = 0; u < 8; u++) { auto b = [&](int x) { return (u ? 1.0 : std::sqrt(0.5)) / 2 * std::cos((2 * x + 1) * u * std::acos(-1.0) / 16); }; e[u] = float(1.5 * b(0) - 0.5 * b(1)); } return e; }();
// Coefficiente n (u=0 da sinistra, v=0 da sopra) che rende continuo il bordo; la base riflessa vale (-1)^u.
inline float edge_value(const Nat& cur, const Nat& nb, int dir, int n) {
    int fix = dir ? n % 8 : n / 8, step = dir ? 8 : 1, start = dir ? fix : fix * 8;
    float there = 0, here = 0;
    for (int k = 0; k < 8; k++) there += nb[start + k * step] * (k & 1 ? -EDGE[k] : EDGE[k]);
    for (int k = 1; k < 8; k++) here += cur[start + k * step] * EDGE[k];
    return (there - here) / EDGE[0];
}
inline int edge_pred(const std::vector<Nat>& D, const Plane& p, size_t i, int dir, int n) { return int(std::lround(edge_value(D[i], D[i - (dir ? p.w : 1)], dir, n) / p.q[UNZZ[n]])); }
// JPEG allegato K.8: i primi cinque AC dai DC dei 3x3 blocchi attorno (anche destra e sotto).
inline float dc_predf(const Plane& p, int x, int y, int n) {
    auto D = [&](int dx, int dy) { int X = std::clamp(x + dx, 0, p.w - 1), Y = std::clamp(y + dy, 0, p.h - 1); return float(p.b[size_t(Y) * p.w + X][0]) * p.q[0]; };
    float v;
    if (n == 1) v = 36 * (D(-1, 0) - D(1, 0)); else if (n == 8) v = 36 * (D(0, -1) - D(0, 1));
    else if (n == 2) v = 9 * (D(-1, 0) + D(1, 0) - 2 * D(0, 0)); else if (n == 16) v = 9 * (D(0, -1) + D(0, 1) - 2 * D(0, 0));
    else if (n == 9) v = 5 * (D(-1, -1) - D(1, -1) - D(-1, 1) + D(1, 1)); else return 0;
    return v / 256 / p.q[UNZZ[n]];
}
inline int dc_pred(const Plane& p, int x, int y, int n) { return int(std::lround(dc_predf(p, x, y, n))); }

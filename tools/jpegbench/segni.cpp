// Ipotesi del segno sul canale Y: coefficienti omologhi di blocchi adiacenti e predittori alternativi.
#include "common.hpp"
#include "lf.hpp"
struct Acc { uint64_t cls[3][2][2] = {}; uint64_t pz[3][3] = {}; uint64_t n = 0, zq = 0, zr = 0; double e2q = 0, e2r = 0; };
int main(int argc, char** argv) {
    Store s; s.read_src(argv[1]); std::mutex mu; Acc A; std::vector<uint32_t> dh(4096, 0);
    auto each = [&](auto&& f) { parallel(s.u.size(), atoi(argv[2]), [&](size_t i) { Img m; if (decompose(slurp(s.u[i].path), m, false)) f(m.p[0]); }); };
    each([&](Plane& p) { std::vector<uint32_t> h(4096, 0); for (int y = 0; y < p.h; y++) for (int x = 1; x < p.w; x++) h[std::min(4095, std::abs(p.b[y * p.w + x][0] - p.b[y * p.w + x - 1][0]) * p.q[0])]++;
        std::lock_guard g(mu); for (int k = 0; k < 4096; k++) dh[k] += h[k]; });
    uint64_t tot = 0, acc = 0; for (auto v : dh) tot += v; int p50 = -1, p90 = -1; for (int k = 0; k < 4096; k++) { acc += dh[k]; if (p50 < 0 && acc * 2 >= tot) p50 = k; if (p90 < 0 && acc * 10 >= tot * 9) p90 = k; }
    each([&](Plane& p) {
        Acc a; auto D = dequant(p);
        for (int y = 0; y < p.h; y++) for (int x = 0; x < p.w; x++) for (int dir = 0; dir < 2; dir++) {   // 0 sinistra, 1 sopra
            if (dir == 0 ? !x : !y) continue; size_t i = size_t(y) * p.w + x, j = i - (dir ? p.w : 1);
            int d = std::abs(p.b[i][0] - p.b[j][0]) * p.q[0], c = d <= p50 ? 0 : d <= p90 ? 1 : 2;
            for (int z = 1; z < 64; z++) {
                int q = p.b[i][z], n = p.b[j][z], u = zz[z] % 8, v = zz[z] / 8;
                a.n++; a.zq += !q; a.zr += q == n; a.e2q += double(q) * q; a.e2r += double(q - n) * (q - n);
                if (q && n) a.cls[c][(dir ? v : u) & 1][(q > 0) != (n > 0)]++;
                if (!q) continue;
                if ((dir == 0 && u == 0) || (dir == 1 && v == 0)) { int pr = edge_pred(D, p, i, dir, zz[z]); if (pr) a.pz[0][(pr > 0) != (q > 0)]++; }
                if (z == 1 || z == 2 || z == 3 || z == 4 || z == 5) { if (dir == 0) { int pr = dc_pred(p, x, y, zz[z]); if (pr) a.pz[1][(pr > 0) != (q > 0)]++; } }
            }
        }
        std::lock_guard g(mu); for (int c = 0; c < 3; c++) for (int k = 0; k < 2; k++) for (int t = 0; t < 2; t++) A.cls[c][k][t] += a.cls[c][k][t];
        for (int k = 0; k < 3; k++) for (int t = 0; t < 2; t++) A.pz[k][t] += a.pz[k][t];
        A.n += a.n; A.zq += a.zq; A.zr += a.zr; A.e2q += a.e2q; A.e2r += a.e2r;
    });
    printf("soglie |d|: p50=%d p90=%d\n", p50, p90);
    const char* cn[3] = {"salto basso", "salto medio", "salto alto"};
    for (int c = 0; c < 3; c++) for (int k = 0; k < 2; k++) { double n = double(A.cls[c][k][0] + A.cls[c][k][1]); printf("%s, frequenza %s: segno opposto %.2f%% (%.0f coppie)\n", cn[c], k ? "dispari" : "pari", 100 * A.cls[c][k][1] / n, n); }
    printf("zeri: originale %.2f%%, dopo q-a %.2f%%; energia del residuo q-a / energia di q: %.2f\n", 100.0 * A.zq / A.n, 100.0 * A.zr / A.n, A.e2r / A.e2q);
    const char* pn[2] = {"continuita' sul bordo", "gradiente dei DC vicini"};
    for (int k = 0; k < 2; k++) printf("segno sbagliato dal predittore %s: %.2f%%\n", pn[k], 100.0 * A.pz[k][1] / (A.pz[k][0] + A.pz[k][1]));
}

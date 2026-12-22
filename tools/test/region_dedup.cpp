// R-F32: perdita di deduplica dopo inserimenti o sovrascritture di pochi byte, secondo come si fissano i confini delle regioni.
//   A  taglio continuo FastCDC su tutto il file (riferimento)
//   B  regioni di dimensione fissa agli offset assoluti, il taglio riparte a ogni confine
//   C  regioni che iniziano al primo confine di chunk dopo R byte dall'ultimo (stato di scansione mantenuto, ma catena dipendente dal punto di partenza)
//   D  regioni a confine determinato dal contenuto (un chunk chiude la regione se il suo hash ha i bit bassi a zero; minimo R/2, massimo 2R)
// Misura: byte del file nuovo che non sono in nessun chunk del file vecchio (da scrivere di nuovo) e, per D e B, quante regioni cambiano.
// Uso: region_dedup [cartella-corpus]   (senza argomento: dati pseudocasuali di 64 MiB)
#include "../../user/daemon/fastcdc.hpp"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <unordered_set>
#include <algorithm>
using namespace hfs::cdc;

static uint64_t fnv(const uint8_t* p, size_t n) { uint64_t h = 1469598103934665603ull; for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull; return h ^ n; }
static uint64_t rng = 88172645463325252ull;
static uint64_t rnd() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

struct Layout { std::vector<uint64_t> chunks; std::vector<size_t> clen; std::vector<uint64_t> regions; };   // hash dei chunk, lunghezze, hash delle regioni

static Layout lay_A(const std::vector<uint8_t>& d) {
    Layout L; for (auto c : split(d)) { L.chunks.push_back(fnv(d.data() + c.off, c.len)); L.clen.push_back(c.len); } return L;
}
static Layout lay_B(const std::vector<uint8_t>& d, size_t R) {
    Layout L;
    for (size_t o = 0; o < d.size(); o += R) {
        size_t n = std::min(R, d.size() - o);
        for (auto c : split(std::span<const uint8_t>(d.data() + o, n))) { L.chunks.push_back(fnv(d.data() + o + c.off, c.len)); L.clen.push_back(c.len); }
        L.regions.push_back(fnv(d.data() + o, n));
    }
    return L;
}
static Layout lay_C(const std::vector<uint8_t>& d, size_t R) {
    Layout L = lay_A(d); size_t pos = 0, start = 0;
    auto ch = split(d);
    for (size_t i = 0; i < ch.size(); i++) {
        pos = ch[i].off + ch[i].len;
        if (pos - start >= R || i + 1 == ch.size()) { L.regions.push_back(fnv(d.data() + start, pos - start)); start = pos; }
    }
    return L;
}
static Layout lay_D(const std::vector<uint8_t>& d, size_t R) {
    Layout L = lay_A(d); size_t start = 0; auto ch = split(d);
    uint64_t mask = (R / 4096) - 1;          // chunk medio 4 KiB: un chunk su R/4096 chiude la regione
    for (size_t i = 0; i < ch.size(); i++) {
        size_t pos = ch[i].off + ch[i].len, len = pos - start;
        bool cut = len >= R / 2 && ((L.chunks[i] >> 8) & mask) == 0;
        if (cut || len >= 2 * R || i + 1 == ch.size()) { L.regions.push_back(fnv(d.data() + start, len)); start = pos; }
    }
    return L;
}

// byte di `nuovo` coperti da chunk assenti in `vecchio`
static uint64_t new_bytes(const Layout& v, const Layout& n) {
    std::unordered_set<uint64_t> s(v.chunks.begin(), v.chunks.end()); uint64_t b = 0;
    for (size_t i = 0; i < n.chunks.size(); i++) if (!s.count(n.chunks[i])) b += n.clen[i];
    return b;
}
static size_t regions_changed(const Layout& v, const Layout& n) {
    std::unordered_set<uint64_t> s(v.regions.begin(), v.regions.end()); size_t c = 0;
    for (auto r : n.regions) if (!s.count(r)) c++;
    return c;
}

int main(int argc, char** argv) {
    std::vector<uint8_t> base;
    const size_t SZ = 64u << 20;
    if (argc > 1) {
        std::vector<std::filesystem::path> fs;
        for (auto& e : std::filesystem::recursive_directory_iterator(argv[1])) if (e.is_regular_file() && e.file_size() > 65536) fs.push_back(e.path());
        std::sort(fs.begin(), fs.end());
        for (auto& p : fs) { std::ifstream f(p, std::ios::binary); std::vector<char> b((std::istreambuf_iterator<char>(f)), {}); base.insert(base.end(), b.begin(), b.end()); if (base.size() >= SZ) break; }
        base.resize(std::min(base.size(), SZ));
    }
    while (base.size() < SZ) base.push_back(uint8_t(rnd()));
    std::printf("DATI %zu MiB (%s)\n", base.size() >> 20, argc > 1 ? "corpus" : "pseudocasuali");
    struct Mod { const char* name; size_t ins, over; };
    const Mod mods[] = {{"insert 1 B", 1, 0}, {"insert 16 B", 16, 0}, {"insert 4 KiB", 4096, 0}, {"overwrite 4 KiB", 0, 4096}};
    const size_t Rs[] = {64u << 10, 256u << 10, 512u << 10, 1u << 20, 4u << 20};
    const int N = 24;
    for (auto& m : mods) {
        std::printf("MODIFICA %s (media di %d posizioni casuali)\n", m.name, N);
        std::printf("  %-4s %8s %14s %12s %10s\n", "var", "R", "da riscrivere", "% del file", "regioni");
        // A
        for (int variant = 0; variant < 4; variant++) {
            for (size_t R : Rs) {
                if (variant == 0 && R != Rs[0]) continue;
                double bytes = 0, regs = 0, nreg = 0;
                rng = 88172645463325252ull;
                auto lay = [&](const std::vector<uint8_t>& d) { return variant == 0 ? lay_A(d) : variant == 1 ? lay_B(d, R) : variant == 2 ? lay_C(d, R) : lay_D(d, R); };
                Layout v = lay(base);
                for (int t = 0; t < N; t++) {
                    std::vector<uint8_t> d = base;
                    size_t pos = size_t(rnd() % (d.size() - 8192)) + 1024;
                    if (m.ins) { std::vector<uint8_t> x(m.ins); for (auto& b : x) b = uint8_t(rnd()); d.insert(d.begin() + long(pos), x.begin(), x.end()); }
                    else for (size_t i = 0; i < m.over; i++) d[pos + i] = uint8_t(rnd());
                    Layout n = lay(d);
                    bytes += double(new_bytes(v, n)); regs += double(regions_changed(v, n)); nreg += double(n.regions.size());
                }
                std::printf("  %-4c %8zu %14.0f %11.3f%% %5.1f/%-5.0f\n", "ABCD"[variant], variant ? R >> 10 : 0, bytes / N, 100.0 * bytes / N / double(base.size()), regs / N, nreg / N);
            }
        }
    }
    return 0;
}

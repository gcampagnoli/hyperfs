// mp3bench: ricompressione senza perdita degli MP3, prototipo in spazio utente.
//   mp3bench c <file.mp3> <uscita>      comprime (e verifica prima di scrivere)
//   mp3bench d <archivio> <uscita>      ricostruisce il file originale
//   mp3bench test <cartella> [thread]   andata e ritorno in memoria su ogni .mp3, senza scrivere
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <openssl/sha.h>
#include "model.hpp"

namespace fs = std::filesystem;
static const char MAGIC[4] = {'H', 'M', '3', 1};
constexpr uint8_t STORED = 2;                     // quarto byte quando il file è conservato com'è
constexpr size_t HEAD = 4 + 8 + 32;               // sigla, lunghezza originale, SHA-256

static Bytes read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary); if (!f) throw std::runtime_error("non leggo " + p.string());
    Bytes d((std::istreambuf_iterator<char>(f)), {}); return d;
}
static void write_file(const fs::path& p, const Bytes& d) {
    std::ofstream f(p, std::ios::binary); f.write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()));
    if (!f.flush()) throw std::runtime_error("non scrivo " + p.string());
}

struct Stats { size_t frames = 0, parsed = 0; };

static Bytes pack(const Bytes& d, Stats* st = nullptr) {
    Mp3 m = parse(d);
    if (st) { st->frames = m.frames.size(); for (auto& f : m.frames) st->parsed += f.parsed; }
    Bytes o(MAGIC, MAGIC + 4);
    for (int i = 0; i < 8; i++) o.push_back(uint8_t(uint64_t(d.size()) >> (8 * i)));
    o.resize(HEAD); SHA256(d.data(), d.size(), o.data() + 12);
    Coder k(true); code_file(k, m); k.rc.finish();
    o.insert(o.end(), k.rc.out.begin(), k.rc.out.end());
    if (o.size() >= HEAD + d.size()) {             // non rende: conservato com'è
        o.resize(HEAD); o[3] = STORED; o.insert(o.end(), d.begin(), d.end());
    }
    return o;
}
static Bytes unpack(const Bytes& a) {
    if (a.size() < HEAD || memcmp(a.data(), MAGIC, 3) || (a[3] != MAGIC[3] && a[3] != STORED)) throw std::runtime_error("non è un archivio mp3bench");
    uint64_t n = 0; for (int i = 0; i < 8; i++) n |= uint64_t(a[4 + size_t(i)]) << (8 * i);
    Bytes o;
    if (a[3] == STORED) o.assign(a.begin() + HEAD, a.end());
    else {
        Coder k(false); k.rc.start_decode(a.data() + HEAD, a.data() + a.size());
        Mp3 m; code_file(k, m); o = assemble(m);
    }
    uint8_t sha[32]; SHA256(o.data(), o.size(), sha);
    if (o.size() != n || memcmp(sha, a.data() + 12, 32)) throw std::runtime_error("ricostruzione diversa dall'originale");
    return o;
}

static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

static int test(const fs::path& dir, unsigned threads) {
    std::vector<fs::path> files;
    for (auto& e : fs::directory_iterator(dir)) if (e.is_regular_file() && e.path().extension() == ".mp3") files.push_back(e.path());
    std::sort(files.begin(), files.end());
    std::atomic<size_t> next{0}; std::mutex mu;
    size_t in = 0, out = 0, frames = 0, parsed = 0, bad = 0, ok = 0; double tc = 0, td = 0; std::vector<double> gain;
    auto work = [&] {
        for (size_t i; (i = next++) < files.size();) {
            try {
                Bytes d = read_file(files[i]); Stats st;
                double t0 = now(); Bytes a = pack(d, &st); double t1 = now(); bool same = unpack(a) == d; double t2 = now();
                std::lock_guard g(mu);
                if (!same) throw std::runtime_error("diverso");
                in += d.size(); out += a.size(); frames += st.frames; parsed += st.parsed; tc += t1 - t0; td += t2 - t1;
                if (!d.empty()) gain.push_back(100.0 * (1 - double(a.size()) / double(d.size())));
                ok++;
            } catch (const std::exception& e) {
                std::fprintf(stderr, "%s: %s\n", files[i].c_str(), e.what()); std::lock_guard g(mu); bad++;
            }
        }
    };
    double t0 = now();
    { std::vector<std::jthread> pool; for (unsigned t = 0; t < threads; t++) pool.emplace_back(work); }
    if (gain.empty()) { std::printf("nessun file riuscito, falliti=%zu\n", bad); return 1; }
    std::sort(gain.begin(), gain.end());
    std::printf("file=%zu identici=%zu falliti=%zu\n", files.size(), ok, bad);
    std::printf("frame=%zu interpretati=%zu\n", frames, parsed);
    std::printf("originali=%zu compressi=%zu risparmio=%.2f%%\n", in, out, 100.0 * (1 - double(out) / double(in)));
    std::printf("per file: min=%.2f%% mediana=%.2f%% max=%.2f%%\n", gain.front(), gain[gain.size() / 2], gain.back());
    std::printf("per processo: compressione %.2f MB/s, lettura %.2f MB/s; durata totale %.1f s con %u thread\n",
                double(in) / tc / 1e6, double(in) / td / 1e6, now() - t0, threads);
    return bad ? 1 : 0;
}

int main(int argc, char** argv) {
    try {
        std::string cmd = argc > 1 ? argv[1] : "";
        if (cmd == "c" && argc == 4) {
            Bytes d = read_file(argv[2]), a = pack(d);
            if (unpack(a) != d) throw std::runtime_error("verifica fallita, non scrivo");
            write_file(argv[3], a); std::printf("%zu -> %zu\n", d.size(), a.size()); return 0;
        }
        if (cmd == "d" && argc == 4) { write_file(argv[3], unpack(read_file(argv[2]))); return 0; }
        if (cmd == "test" && (argc == 3 || argc == 4))
            return test(argv[2], argc == 4 ? unsigned(std::max(1, std::atoi(argv[3]))) : std::max(1u, std::thread::hardware_concurrency()));
        std::fprintf(stderr, "uso: mp3bench c|d <ingresso> <uscita> | test <cartella> [thread]\n"); return 2;
    } catch (const std::exception& e) { std::fprintf(stderr, "errore: %s\n", e.what()); return 1; }
}

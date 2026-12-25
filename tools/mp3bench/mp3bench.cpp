// mp3bench: ricompressione senza perdita degli MP3, prototipo in spazio utente.
//   mp3bench train <cartella> <modello>          crea il modello esterno dai .mp3 della cartella
//   mp3bench c <file.mp3> <uscita>               comprime (e verifica prima di scrivere)
//   mp3bench d <archivio> <uscita>               ricostruisce il file originale
//   mp3bench r <archivio> <da> <byte> <uscita>   ricostruisce un intervallo, decodificando solo i suoi blocchi
//   mp3bench test <cartella>                     andata e ritorno in memoria su ogni .mp3, senza scrivere
// Opzioni: --block <KiB> (c, test: blocchi indipendenti), --model <file> (c, d, r, test), --threads <n> (test)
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
static const char MAGIC[4] = {'H', 'M', '3', 4};
static const char MODEL_MAGIC[4] = {'H', 'M', '3', 'M'};
enum : uint8_t { CODED = 0, STORED = 1 };         // un blocco che non rende è conservato com'è
// intestazione: sigla, lunghezza (8), SHA-256 del file (32), byte per blocco (4, 0 = uno solo),
// presenza del modello (1) e suo SHA-256 (32), poi per ogni blocco: lunghezza (4), metodo (1),
// primi 8 byte dello SHA-256 (8); infine i blocchi
constexpr size_t HEAD = 4 + 8 + 32 + 4 + 1, ENTRY = 4 + 1 + 8;

static Bytes read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary); if (!f) throw std::runtime_error("non leggo " + p.string());
    Bytes d((std::istreambuf_iterator<char>(f)), {}); return d;
}
static void write_file(const fs::path& p, const Bytes& d) {
    std::ofstream f(p, std::ios::binary); f.write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()));
    if (!f.flush()) throw std::runtime_error("non scrivo " + p.string());
}

// ---------------------------------------------------------------- modello esterno
// Solo le statistiche dei contesti: trasferire anche i pesi del mescolatore peggiora.
struct Model { std::vector<Counter> ctx, mctx; uint8_t id[32] = {}; };
static_assert(sizeof(Counter) == 4);
constexpr size_t TABLE = (size_t(1) << HBITS) * sizeof(Counter);
constexpr size_t TRAIN_BYTES = 2000000;           // di ogni brano si usa l'inizio

static Model load_model(const fs::path& p) {
    Bytes d = read_file(p);
    if (d.size() != 4 + 2 * TABLE || memcmp(d.data(), MODEL_MAGIC, 4)) throw std::runtime_error("non è un modello mp3bench");
    Model m; m.ctx.resize(TABLE / 4); m.mctx.resize(TABLE / 4);
    memcpy(m.ctx.data(), d.data() + 4, TABLE); memcpy(m.mctx.data(), d.data() + 4 + TABLE, TABLE);
    SHA256(d.data(), d.size(), m.id); return m;
}
static std::vector<fs::path> mp3_files(const fs::path& dir) {
    std::vector<fs::path> files;
    for (auto& e : fs::directory_iterator(dir)) if (e.is_regular_file() && e.path().extension() == ".mp3") files.push_back(e.path());
    std::sort(files.begin(), files.end()); return files;
}
static void train(const fs::path& dir, const fs::path& out) {
    auto files = mp3_files(dir); if (files.empty()) throw std::runtime_error("nessun .mp3");
    Coder k(true);
    for (auto& f : files) {
        Bytes d = read_file(f); d.resize(std::min(d.size(), TRAIN_BYTES));
        Mp3 m = parse(d); code_file(k, m); RangeCoder r{}; r.enc = true; k.rc = r;
    }
    Bytes o(4 + 2 * TABLE); memcpy(o.data(), MODEL_MAGIC, 4);
    memcpy(o.data() + 4, k.ctx.data(), TABLE); memcpy(o.data() + 4 + TABLE, k.mctx.data(), TABLE);
    write_file(out, o); std::printf("modello da %zu brani: %zu byte\n", files.size(), o.size());
}

// ---------------------------------------------------------------- archivio
struct Stats { size_t frames = 0, parsed = 0; };

static std::unique_ptr<Coder> fresh(bool enc, const Model* m) {
    auto k = std::make_unique<Coder>(enc);
    if (m) { k->ctx = m->ctx; k->mctx = m->mctx; }
    return k;
}
static void put(Bytes& o, uint64_t v, int n) { for (int i = 0; i < n; i++) o.push_back(uint8_t(v >> (8 * i))); }
static uint64_t get(const uint8_t* p, int n) { uint64_t v = 0; for (int i = 0; i < n; i++) v |= uint64_t(p[i]) << (8 * i); return v; }

static Bytes pack(const Bytes& d, uint32_t block, const Model* model, Stats* st = nullptr) {
    Bytes o(MAGIC, MAGIC + 4); put(o, d.size(), 8);
    o.resize(4 + 8 + 32); SHA256(d.data(), d.size(), o.data() + 12);
    put(o, block, 4); o.push_back(model != nullptr);
    if (model) o.insert(o.end(), model->id, model->id + 32);
    const size_t step = block ? block : std::max<size_t>(1, d.size()), n = (d.size() + step - 1) / step;
    const size_t table = o.size(); o.resize(table + n * ENTRY);
    for (size_t i = 0; i < n; i++) {
        const Bytes part(d.begin() + i * step, d.begin() + std::min(d.size(), (i + 1) * step));
        Mp3 m = parse(part);
        if (st) { st->frames += m.frames.size(); for (auto& f : m.frames) st->parsed += f.parsed; }
        auto k = fresh(true, model); code_file(*k, m); k->rc.finish();
        const bool stored = k->rc.out.size() >= part.size();
        const Bytes& body = stored ? part : k->rc.out;
        uint8_t sha[32]; SHA256(part.data(), part.size(), sha);
        Bytes e; put(e, body.size(), 4); e.push_back(stored ? STORED : CODED); e.insert(e.end(), sha, sha + 8);
        std::copy(e.begin(), e.end(), o.begin() + table + i * ENTRY);
        o.insert(o.end(), body.begin(), body.end());
    }
    return o;
}

struct Entry { size_t at, len, plain; uint8_t method; const uint8_t* sha; };
struct Index { uint64_t size; size_t step; const Model* model; std::vector<Entry> blocks; };

static Index open_archive(const Bytes& a, const Model* model) {
    if (a.size() < HEAD || memcmp(a.data(), MAGIC, 4)) throw std::runtime_error("non è un archivio mp3bench");
    Index x; x.size = get(&a[4], 8); const uint64_t block = get(&a[44], 4); size_t at = HEAD; x.model = nullptr;
    if (a[48] > 1) throw std::runtime_error("archivio guasto");
    if (a[48]) {
        if (a.size() < at + 32) throw std::runtime_error("archivio guasto");
        if (!model || memcmp(model->id, &a[at], 32)) throw std::runtime_error("serve il modello con cui è stato creato (--model)");
        x.model = model; at += 32;
    }
    if (x.size > (uint64_t(1) << 32)) throw std::runtime_error("archivio guasto");
    x.step = block ? size_t(block) : std::max<size_t>(1, size_t(x.size));
    const size_t n = (size_t(x.size) + x.step - 1) / x.step;
    if (n > (a.size() - at) / ENTRY) throw std::runtime_error("archivio guasto");
    size_t body = at + n * ENTRY;
    for (size_t i = 0; i < n; i++, at += ENTRY) {
        Entry e{body, size_t(get(&a[at], 4)), std::min(x.step, size_t(x.size) - i * x.step), a[at + 4], &a[at + 5]};
        if (e.len > a.size() - body || e.method > STORED) throw std::runtime_error("archivio guasto");
        body += e.len; x.blocks.push_back(e);
    }
    if (body != a.size()) throw std::runtime_error("archivio guasto");
    return x;
}
static Bytes read_block(const Bytes& a, const Index& x, size_t i) {
    const Entry& e = x.blocks[i]; Bytes o;
    if (e.method == STORED) o.assign(a.begin() + e.at, a.begin() + e.at + e.len);
    else {
        auto k = fresh(false, x.model); k->rc.start_decode(a.data() + e.at, a.data() + e.at + e.len);
        Mp3 m; code_file(*k, m); o = assemble(m);
    }
    uint8_t sha[32]; SHA256(o.data(), o.size(), sha);
    if (o.size() != e.plain || memcmp(sha, e.sha, 8)) throw std::runtime_error("ricostruzione diversa dall'originale");
    return o;
}
static Bytes unpack(const Bytes& a, const Model* model) {
    const Index x = open_archive(a, model); Bytes o;
    for (size_t i = 0; i < x.blocks.size(); i++) { Bytes b = read_block(a, x, i); o.insert(o.end(), b.begin(), b.end()); }
    uint8_t sha[32]; SHA256(o.data(), o.size(), sha);
    if (o.size() != x.size || memcmp(sha, a.data() + 12, 32)) throw std::runtime_error("ricostruzione diversa dall'originale");
    return o;
}
// un intervallo del file, controllato blocco per blocco
static Bytes read_range(const Bytes& a, const Model* model, uint64_t from, uint64_t len) {
    const Index x = open_archive(a, model);
    if (from > x.size || len > x.size - from) throw std::runtime_error("intervallo oltre la fine del file");
    Bytes o;
    for (size_t i = size_t(from / x.step); i < x.blocks.size() && uint64_t(i) * x.step < from + len; i++) {
        const Bytes b = read_block(a, x, i); const uint64_t start = uint64_t(i) * x.step;
        const size_t lo = from > start ? size_t(from - start) : 0, hi = size_t(std::min<uint64_t>(b.size(), from + len - start));
        o.insert(o.end(), b.begin() + lo, b.begin() + hi);
    }
    return o;
}

static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

static int test(const fs::path& dir, unsigned threads, uint32_t block, const Model* model) {
    const auto files = mp3_files(dir);
    std::atomic<size_t> next{0}; std::mutex mu;
    size_t in = 0, out = 0, frames = 0, parsed = 0, bad = 0, ok = 0; double tc = 0, td = 0, tr = 0; size_t ranges = 0; std::vector<double> gain;
    auto work = [&] {
        for (size_t i; (i = next++) < files.size();) {
            try {
                Bytes d = read_file(files[i]); Stats st;
                double t0 = now(); Bytes a = pack(d, block, model, &st); double t1 = now(); bool same = unpack(a, model) == d; double t2 = now();
                // una lettura di 4 KiB in un punto qualunque
                const size_t len = std::min<size_t>(4096, d.size()), from = d.size() > len ? (i * 2654435761u) % (d.size() - len) : 0;
                same = same && read_range(a, model, from, len) == Bytes(d.begin() + from, d.begin() + from + len); double t3 = now();
                std::lock_guard g(mu);
                if (!same) throw std::runtime_error("diverso");
                in += d.size(); out += a.size(); frames += st.frames; parsed += st.parsed; tc += t1 - t0; td += t2 - t1; tr += t3 - t2; ranges++;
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
    std::printf("lettura di 4 KiB: %.1f ms in media\n", 1000 * tr / double(ranges));
    return bad ? 1 : 0;
}

int main(int argc, char** argv) {
    try {
        std::vector<std::string> arg; std::string model_path; uint32_t block = 0;
        unsigned threads = std::max(1u, std::thread::hardware_concurrency());
        for (int i = 1; i < argc; i++) {
            const std::string s = argv[i];
            if (s == "--block" && i + 1 < argc) block = uint32_t(std::clamp(std::atol(argv[++i]), 1L, 1L << 20)) * 1024;
            else if (s == "--threads" && i + 1 < argc) threads = unsigned(std::max(1, std::atoi(argv[++i])));
            else if (s == "--model" && i + 1 < argc) model_path = argv[++i];
            else arg.push_back(s);
        }
        const std::string cmd = arg.empty() ? "" : arg[0];
        std::unique_ptr<Model> model;
        if (!model_path.empty()) model = std::make_unique<Model>(load_model(model_path));
        if (cmd == "train" && arg.size() == 3) { train(arg[1], arg[2]); return 0; }
        if (cmd == "c" && arg.size() == 3) {
            Bytes d = read_file(arg[1]), a = pack(d, block, model.get());
            if (unpack(a, model.get()) != d) throw std::runtime_error("verifica fallita, non scrivo");
            write_file(arg[2], a); std::printf("%zu -> %zu\n", d.size(), a.size()); return 0;
        }
        if (cmd == "d" && arg.size() == 3) { write_file(arg[2], unpack(read_file(arg[1]), model.get())); return 0; }
        if (cmd == "r" && arg.size() == 5) {
            write_file(arg[4], read_range(read_file(arg[1]), model.get(), std::stoull(arg[2]), std::stoull(arg[3]))); return 0;
        }
        if (cmd == "test" && arg.size() == 2) return test(arg[1], threads, block, model.get());
        std::fprintf(stderr, "uso: mp3bench train <cartella> <modello> | c|d <ingresso> <uscita> | r <archivio> <da> <byte> <uscita> | test <cartella>\n"
                             "     [--block KiB] [--model file] [--threads n]\n"); return 2;
    } catch (const std::exception& e) { std::fprintf(stderr, "errore: %s\n", e.what()); return 1; }
}

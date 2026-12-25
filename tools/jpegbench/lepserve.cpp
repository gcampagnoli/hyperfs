// Come jxlserve, con Lepton (libreria Rust lepton_jpeg attraverso shim/). Uso:
//   lepserve pack    <sorgenti "<percorso>\t<sha256>"> <cartella> <elenco> <file in parallelo> [partizioni]
//   lepserve latency <elenco> <richieste>
//   lepserve unpack  <elenco> <file in parallelo>
#include <openssl/sha.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <random>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>
using Bytes = std::vector<uint8_t>;
using Clock = std::chrono::steady_clock;
struct Item { std::string path, sha; bool jxl; };
static Bytes slurp(const std::string& p) {
    int fd = open(p.c_str(), O_RDONLY); if (fd < 0) exit(3);
    off_t n = lseek(fd, 0, SEEK_END); Bytes d(n); size_t got = 0;
    while (got < d.size()) { ssize_t r = pread(fd, d.data() + got, d.size() - got, got); if (r <= 0) exit(3); got += r; }
    close(fd); return d;
}
extern "C" { int lep_compress(const uint8_t*, size_t, uint32_t, uint8_t**, size_t*); int lep_decompress(const uint8_t*, size_t, uint8_t**, size_t*); void lep_free(uint8_t*, size_t); }
static unsigned partitions = 8;
struct Worker {
    static Bytes run(const Bytes& in, bool enc) {
        uint8_t* out = nullptr; size_t n = 0;
        if (enc ? lep_compress(in.data(), in.size(), partitions, &out, &n) : lep_decompress(in.data(), in.size(), &out, &n)) return {};
        Bytes r(out, out + n); lep_free(out, n); return r;
    }
    Bytes serve(const Item& it) {
        Bytes in = slurp(it.path); if (!it.jxl) return in;
        Bytes out = run(in, false); if (out.empty()) { fprintf(stderr, "lepton: errore di decodifica\n"); exit(4); }
        return out;
    }
};
static std::string sha(const Bytes& d) {
    uint8_t h[32]; SHA256(d.data(), d.size(), h); static const char* x = "0123456789abcdef"; std::string s;
    for (uint8_t b : h) { s += x[b >> 4]; s += x[b & 15]; } return s;
}
int main(int argc, char** argv) {
    if (argc < 4) return 2;
    if (std::string(argv[1]) == "pack") {
        std::ifstream src(argv[2]); std::vector<std::pair<std::string, std::string>> all, uniq; std::set<std::string> seen;
        for (std::string l; std::getline(src, l);) { size_t a = l.find('\t'); all.push_back({l.substr(0, a), l.substr(a + 1)}); if (seen.insert(all.back().second).second) uniq.push_back(all.back()); }
        std::string dir = argv[3]; std::vector<Item> res(uniq.size()); std::vector<size_t> size(uniq.size()), orig(uniq.size());
        std::atomic<size_t> next{0}, errors{0}; std::vector<std::thread> th; auto t0 = Clock::now(); unsigned t = std::stoul(argv[5]); if (argc > 6) partitions = std::stoul(argv[6]);
        for (unsigned k = 0; k < t; k++) th.emplace_back([&] { for (size_t i; (i = next++) < uniq.size();) {
            Bytes in = slurp(uniq[i].first), c = Worker::run(in, true); std::string p = dir + "/" + uniq[i].second + ".lep";
            bool ok = !c.empty() && c.size() < in.size();
            if (ok) { std::ofstream o(p, std::ios::binary); o.write((const char*)c.data(), c.size()); o.close(); ok = o.good() && Worker::run(slurp(p), false) == in; if (!ok) { errors++; unlink(p.c_str()); } }
            res[i] = {ok ? p : uniq[i].first, uniq[i].second, ok}; orig[i] = in.size(); size[i] = ok ? c.size() : in.size();
        } });
        for (auto& x : th) x.join();
        double s = std::chrono::duration<double>(Clock::now() - t0).count(); std::map<std::string, size_t> at; size_t S = 0, A = 0, no = 0;
        for (size_t i = 0; i < res.size(); i++) { at[res[i].sha] = i; S += orig[i]; A += size[i]; no += !res[i].jxl; }
        std::ofstream out(argv[4]); for (auto& x : all) { const Item& r = res[at[x.second]]; out << r.path << '\t' << (r.jxl ? 1 : 0) << '\t' << r.sha << '\n'; }
        rusage u; getrusage(RUSAGE_SELF, &u);
        printf("{\"distinti\":%zu,\"originali\":%zu,\"archivio\":%zu,\"non_convertiti\":%zu,\"ritorno_diverso\":%zu,\"secondi\":%.1f,\"cpu_secondi\":%.1f,\"peak_rss_mib\":%ld}\n",
               res.size(), S, A, no, errors.load(), s, u.ru_utime.tv_sec + u.ru_stime.tv_sec + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6, u.ru_maxrss / 1024);
        return 0;
    }
    std::string cmd = argv[1]; std::ifstream f(argv[2]); std::vector<Item> it;
    for (std::string l; std::getline(f, l);) { size_t a = l.find('\t'), b = l.find('\t', a + 1); it.push_back({l.substr(0, a), l.substr(b + 1), l[a + 1] == '1'}); }
    rusage ru;
    if (cmd == "latency") {
        unsigned n = std::stoul(argv[3]); Worker w; std::mt19937 g(42); std::vector<double> ms; size_t bad = 0;
        for (unsigned k = 0; k < n; k++) {
            const Item& x = it[g() % it.size()]; auto t = Clock::now(); Bytes d = w.serve(x);
            ms.push_back(std::chrono::duration<double>(Clock::now() - t).count() * 1000); if (sha(d) != x.sha) bad++;
        }
        std::sort(ms.begin(), ms.end()); auto q = [&](double p) { return ms[std::min<size_t>(ms.size() - 1, size_t(p * ms.size()))]; };
        getrusage(RUSAGE_SELF, &ru);
        printf("{\"requests\":%u,\"errors\":%zu,\"p50_ms\":%.3f,\"p95_ms\":%.3f,\"p99_ms\":%.3f,\"peak_rss_mib\":%ld}\n", n, bad, q(.5), q(.95), q(.99), ru.ru_maxrss / 1024);
    } else {
        unsigned t = std::stoul(argv[3]); std::atomic<size_t> next{0}, bytes{0}, bad{0}; std::vector<std::thread> th; auto t0 = Clock::now();
        for (unsigned k = 0; k < t; k++) th.emplace_back([&] { Worker w; for (size_t i; (i = next++) < it.size();) { Bytes d = w.serve(it[i]); if (sha(d) != it[i].sha) bad++; else bytes += d.size(); } });
        for (auto& x : th) x.join();
        double s = std::chrono::duration<double>(Clock::now() - t0).count(); getrusage(RUSAGE_SELF, &ru);
        printf("{\"files\":%zu,\"errors\":%zu,\"seconds\":%.3f,\"mib_s\":%.1f,\"cpu_seconds\":%.1f,\"peak_rss_mib\":%ld,\"threads\":%u}\n", it.size(), bad.load(), s, bytes / 1048576.0 / s,
               ru.ru_utime.tv_sec + ru.ru_stime.tv_sec + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6, ru.ru_maxrss / 1024, t);
    }
}

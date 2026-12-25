// Restituire il JPEG originale da un JPEG XL ricompresso senza perdita, con libjxl nello stesso processo,
// con le stesse richieste di `jpegbench latency` e `unpack --no-write`. Uso:
//   jxlserve latency <elenco> <richieste> <thread per file>
//   jxlserve unpack  <elenco> <file in parallelo>
// elenco: una riga per file "<payload>\t<1 se JXL>\t<sha256 originale>"
#include <jxl/decode.h>
#include <jxl/thread_parallel_runner.h>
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
struct Worker {
    JxlDecoder* d = JxlDecoderCreate(nullptr); void* run = nullptr;
    explicit Worker(int t) { if (t > 1) run = JxlThreadParallelRunnerCreate(nullptr, t); }
    ~Worker() { JxlDecoderDestroy(d); if (run) JxlThreadParallelRunnerDestroy(run); }
    Bytes serve(const Item& it) {
        Bytes in = slurp(it.path); if (!it.jxl) return in;
        JxlDecoderReset(d);
        if (run) JxlDecoderSetParallelRunner(d, JxlThreadParallelRunner, run);
        JxlDecoderSubscribeEvents(d, JXL_DEC_JPEG_RECONSTRUCTION | JXL_DEC_FULL_IMAGE);
        JxlDecoderSetInput(d, in.data(), in.size()); JxlDecoderCloseInput(d);
        Bytes out(in.size() * 3 / 2 + 4096); size_t used = 0;
        for (;;) {
            JxlDecoderStatus s = JxlDecoderProcessInput(d);
            if (s == JXL_DEC_JPEG_RECONSTRUCTION) JxlDecoderSetJPEGBuffer(d, out.data(), out.size());
            else if (s == JXL_DEC_JPEG_NEED_MORE_OUTPUT) { used = out.size() - JxlDecoderReleaseJPEGBuffer(d); out.resize(out.size() * 2); JxlDecoderSetJPEGBuffer(d, out.data() + used, out.size() - used); }
            else if (s == JXL_DEC_FULL_IMAGE || s == JXL_DEC_SUCCESS) { out.resize(out.size() - JxlDecoderReleaseJPEGBuffer(d)); return out; }
            else { fprintf(stderr, "libjxl: stato %d\n", int(s)); exit(4); }
        }
    }
};
static std::string sha(const Bytes& d) {
    uint8_t h[32]; SHA256(d.data(), d.size(), h); static const char* x = "0123456789abcdef"; std::string s;
    for (uint8_t b : h) { s += x[b >> 4]; s += x[b & 15]; } return s;
}
int main(int argc, char** argv) {
    if (argc < 4) return 2;
    std::string cmd = argv[1]; std::ifstream f(argv[2]); std::vector<Item> it;
    for (std::string l; std::getline(f, l);) { size_t a = l.find('\t'), b = l.find('\t', a + 1); it.push_back({l.substr(0, a), l.substr(b + 1), l[a + 1] == '1'}); }
    rusage ru;
    if (cmd == "latency") {
        unsigned n = std::stoul(argv[3]); Worker w(argc > 4 ? std::stoi(argv[4]) : 1); std::mt19937 g(42); std::vector<double> ms; size_t bad = 0;
        for (unsigned k = 0; k < n; k++) {
            const Item& x = it[g() % it.size()]; auto t = Clock::now(); Bytes d = w.serve(x);
            ms.push_back(std::chrono::duration<double>(Clock::now() - t).count() * 1000); if (sha(d) != x.sha) bad++;
        }
        std::sort(ms.begin(), ms.end()); auto q = [&](double p) { return ms[std::min<size_t>(ms.size() - 1, size_t(p * ms.size()))]; };
        getrusage(RUSAGE_SELF, &ru);
        printf("{\"requests\":%u,\"errors\":%zu,\"p50_ms\":%.3f,\"p95_ms\":%.3f,\"p99_ms\":%.3f,\"peak_rss_mib\":%ld}\n", n, bad, q(.5), q(.95), q(.99), ru.ru_maxrss / 1024);
    } else {
        unsigned t = std::stoul(argv[3]); std::atomic<size_t> next{0}, bytes{0}, bad{0}; std::vector<std::thread> th; auto t0 = Clock::now();
        for (unsigned k = 0; k < t; k++) th.emplace_back([&] { Worker w(1); for (size_t i; (i = next++) < it.size();) { Bytes d = w.serve(it[i]); if (sha(d) != it[i].sha) bad++; else bytes += d.size(); } });
        for (auto& x : th) x.join();
        double s = std::chrono::duration<double>(Clock::now() - t0).count(); getrusage(RUSAGE_SELF, &ru);
        printf("{\"files\":%zu,\"errors\":%zu,\"seconds\":%.3f,\"mib_s\":%.1f,\"cpu_seconds\":%.1f,\"peak_rss_mib\":%ld,\"threads\":%u}\n", it.size(), bad.load(), s, bytes / 1048576.0 / s,
               ru.ru_utime.tv_sec + ru.ru_stime.tv_sec + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6, ru.ru_maxrss / 1024, t);
    }
}

// Gara fra scritture via mmap e conversioni di foglia (archiviazione PACKED, SWAP_LEAF).
// Uso: hfs-mmaprace <cartella> <secondi> <file>
// Riscrive pagine via mmap, chiude subito il file (cosi' un impacchettatore concorrente puo' prenderlo)
// e confronta il contenuto con il modello in memoria. Esce con 1 al primo errore.
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

static void fail(const char* what) {
    std::printf("MMAPRACE_FALLITO: %s: %s\n", what, std::strerror(errno));
    std::exit(1);
}

int main(int argc, char** argv) {
    if (argc != 4) return 2;
    const std::string path = std::string(argv[1]) + "/" + argv[3];
    const size_t size = 64 * 1024 - 1020;
    std::mt19937_64 rng(std::hash<std::string>{}(argv[3]));
    std::string model(size, 'a');
    for (size_t i = 0; i < size; i++) model[i] = char('a' + (i / 97) % 26);
    int fd = ::open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0 || ::write(fd, model.data(), size) != (ssize_t)size || ::close(fd)) fail("creazione");

    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(std::atoi(argv[2]));
    std::vector<char> back(size);
    uint64_t rounds = 0;
    while (std::chrono::steady_clock::now() < end) {
        ::usleep(rng() % 4000);
        fd = ::open(path.c_str(), O_RDWR);
        if (fd < 0) fail("open");
        ::usleep(rng() % 300);	// finestra fra open e prima scrittura
        char* p = static_cast<char*>(::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
        if (p == MAP_FAILED) fail("mmap");
        for (int k = 0; k < 3; k++) {
            const size_t off = rng() % size, len = std::min<size_t>(1 + rng() % 9000, size - off);
            std::memset(p + off, int('A' + rng() % 26), len);
            std::memcpy(model.data() + off, p + off, len);
            ::usleep(rng() % 100);
        }
        if (::msync(p, size, MS_SYNC)) fail("msync (dati accettati e non salvati)");
        ::munmap(p, size);
        ::close(fd);
        fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0) fail("open in lettura");
        if (rng() % 4 == 0) ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
        if (::pread(fd, back.data(), size, 0) != (ssize_t)size) fail("read");
        ::close(fd);
        if (std::memcmp(back.data(), model.data(), size)) { errno = 0; fail("contenuto diverso dal modello (scrittura persa)"); }
        rounds++;
    }
    std::printf("MMAPRACE_OK %s giri=%llu\n", argv[3], (unsigned long long)rounds);
}

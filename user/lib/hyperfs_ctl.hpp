// Client C++23 minimo per l'interfaccia ioctl del modulo (fase F4).
#pragma once
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>
#include <system_error>
#include <vector>
#include "hyperfs_ioctl.h"

namespace hfs {

struct CtlError : std::system_error {
    CtlError(int e, const std::string& what) : std::system_error(e, std::generic_category(), what) {}
};

// Descrittore di un punto qualsiasi del volume (di solito il punto di montaggio).
class Control {
    int fd_ = -1;
    template <class T> void call(unsigned long cmd, T& arg, const char* what) const {
        if (::ioctl(fd_, cmd, &arg) < 0) throw CtlError(errno, what);
    }
public:
    explicit Control(const std::string& path) {
        fd_ = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd_ < 0) throw CtlError(errno, "open " + path);
    }
    Control(const Control&) = delete;
    Control& operator=(const Control&) = delete;
    ~Control() { if (fd_ >= 0) ::close(fd_); }

    hfs_ioc_info info() const { hfs_ioc_info i{}; call(HYPERFS_IOC_INFO, i, "INFO"); return i; }
    void telemetry(bool on) const { uint32_t v = on; call(HYPERFS_IOC_SET_TELEMETRY, v, "SET_TELEMETRY"); }

    // Legge gli eventi a partire da `since`; aggiorna `since` con il prossimo numero.
    std::vector<hfs_event> events(uint64_t& since, uint32_t max = 1024, uint64_t* dropped = nullptr) const {
        std::vector<hfs_event> v(max);
        hfs_ioc_events q{};
        q.since = since; q.buf = reinterpret_cast<uintptr_t>(v.data()); q.max = max;
        call(HYPERFS_IOC_EVENTS, q, "EVENTS");
        v.resize(q.nret);
        since = q.next;
        if (dropped) *dropped = q.dropped;
        return v;
    }
    hfs_ioc_stat stats(uint64_t ino) const { hfs_ioc_stat s{}; s.ino = ino; call(HYPERFS_IOC_GET_STATS, s, "GET_STATS"); return s; }
    void set_class(uint64_t ino, uint32_t cls) const { hfs_ioc_class c{ino, cls, 0}; call(HYPERFS_IOC_SET_CLASS, c, "SET_CLASS"); }
    void swap_leaf(uint64_t ino, uint64_t expect_gen, uint64_t staging) const {
        hfs_ioc_swap s{ino, expect_gen, staging, 0, 0}; call(HYPERFS_IOC_SWAP_LEAF, s, "SWAP_LEAF");
    }
    uint32_t promote(uint64_t ino) const { hfs_ioc_promote p{ino, 0, 0}; call(HYPERFS_IOC_PROMOTE, p, "PROMOTE"); return p.leaf_type; }
    // Archiviazione PACKED. Il file non deve essere aperto da nessuno (neanche da noi).
    hfs_ioc_pack pack(uint64_t ino, uint64_t expect_gen, const std::vector<hfs_pack_chunk>& chunks, const std::vector<uint8_t>& data) const {
        hfs_ioc_pack p{};
        p.ino = ino; p.expect_gen = expect_gen;
        p.chunks = reinterpret_cast<uintptr_t>(chunks.data()); p.nchunks = (uint32_t)chunks.size();
        p.data = reinterpret_cast<uintptr_t>(data.data()); p.data_len = data.size();
        call(HYPERFS_IOC_PACK, p, "PACK");
        return p;
    }
    void unpack(uint64_t ino, uint64_t expect_gen) const { hfs_ioc_unpack u{ino, expect_gen, 0, 0}; call(HYPERFS_IOC_UNPACK, u, "UNPACK"); }
    void drop_cached(uint64_t ino) const { hfs_ioc_ino i{ino}; call(HYPERFS_IOC_DROP_CACHED, i, "DROP_CACHED"); }

    static uint64_t ino_of(const std::string& path) {
        struct stat st;
        if (::lstat(path.c_str(), &st) < 0) throw CtlError(errno, "stat " + path);
        return st.st_ino;
    }
    // Stesso hash che il kernel mette nel campo comm_hash (FNV-1a 32 bit).
    static uint32_t comm_hash(std::string_view name) {
        uint32_t h = 2166136261u;
        for (unsigned char c : name) h = (h ^ c) * 16777619u;
        return h;
    }
};

} // namespace hfs

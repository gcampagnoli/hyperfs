#include "launch.hpp"
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <set>

namespace hfs {

void LaunchTracer::feed(const hfs_event& e) {
    if (e.type == HFS_EV_OPEN_EXEC) {
        open_[e.pid] = Session{e.ino, e.ns, {}};
        return;
    }
    if (e.type != HFS_EV_READAHEAD) return;
    auto it = open_.find(e.pid);
    if (it == open_.end() || e.ns - it->second.start > window_ns) return;
    auto& v = it->second.pages[e.ino];
    uint64_t page = e.off / 4096;
    if (std::find(v.begin(), v.end(), page) == v.end()) v.push_back(page);
}

void LaunchTracer::expire(uint64_t now_ns) {
    for (auto it = open_.begin(); it != open_.end();) {
        if (now_ns - it->second.start > window_ns) {
            auto& list = done_[it->second.exe];
            if (!it->second.pages.empty()) list.push_back(std::move(it->second));
            if (list.size() > keep) list.erase(list.begin());
            it = open_.erase(it);
        } else ++it;
    }
}

size_t LaunchTracer::launches(uint64_t exe) const {
    auto it = done_.find(exe);
    return it == done_.end() ? 0 : it->second.size();
}

std::vector<uint64_t> LaunchTracer::executables() const {
    std::vector<uint64_t> v;
    for (auto& [k, s] : done_) v.push_back(k);
    return v;
}

std::map<uint64_t, std::vector<uint64_t>> LaunchTracer::plan(uint64_t exe) const {
    std::map<uint64_t, std::vector<uint64_t>> out;
    auto it = done_.find(exe);
    if (it == done_.end()) return out;
    const auto& sessions = it->second;
    std::set<uint64_t> inos;
    for (auto& s : sessions) for (auto& [ino, p] : s.pages) inos.insert(ino);
    for (uint64_t ino : inos) {
        std::map<uint64_t, std::vector<size_t>> ranks;       // pagina -> posizioni nei vari lanci
        for (auto& s : sessions) {
            auto f = s.pages.find(ino);
            if (f == s.pages.end()) continue;
            for (size_t r = 0; r < f->second.size(); r++) ranks[f->second[r]].push_back(r);
        }
        std::vector<std::pair<double, uint64_t>> order;
        size_t need = (sessions.size() + 1) / 2;
        for (auto& [page, rs] : ranks) {
            if (rs.size() < need) continue;
            std::sort(rs.begin(), rs.end());
            double med = rs.size() % 2 ? (double)rs[rs.size() / 2] : (rs[rs.size() / 2 - 1] + rs[rs.size() / 2]) / 2.0;
            order.push_back({med, page});
        }
        std::sort(order.begin(), order.end());
        for (auto& [m, p] : order) out[ino].push_back(p);
    }
    return out;
}

std::vector<uint64_t> physical_map(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY);
    std::vector<uint64_t> v;
    if (fd < 0) return v;
    struct stat st;
    ::fstat(fd, &st);
    for (off_t b = 0; b * 4096 < st.st_size; b++) {
        int x = (int)b;
        if (::ioctl(fd, FIBMAP, &x) < 0) { v.clear(); break; }
        v.push_back((uint32_t)x);
    }
    ::close(fd);
    return v;
}

bool layout_matches(const std::string& path, const std::vector<uint64_t>& order) {
    auto m = physical_map(path);
    uint64_t prev = 0;
    for (uint64_t p : order) {
        if (p >= m.size() || m[p] == 0) return false;
        if (m[p] <= prev) return false;
        prev = m[p];
    }
    return true;
}

static bool write_all(int fd, const uint8_t* d, size_t n, off_t off) {
    while (n) {
        ssize_t r = ::pwrite(fd, d, n, off);
        if (r <= 0) return false;
        d += r; n -= r; off += r;
    }
    return true;
}

LayoutResult apply_layout(const Control& c, const std::string& mnt, const std::string& path, uint64_t ino,
                          const std::vector<uint64_t>& order) {
    return apply_layout([&](const std::string& stg) { c.swap_leaf(ino, c.stats(ino).gen, Control::ino_of(stg)); },
                        mnt, path, ino, order);
}

LayoutResult apply_layout(const std::function<void(const std::string&)>& swap, const std::string& mnt,
                          const std::string& path, uint64_t ino, const std::vector<uint64_t>& order) {
    LayoutResult res;
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) { res.why = "apertura: " + std::string(strerror(errno)); return res; }
    struct stat st;
    ::fstat(fd, &st);
    const uint64_t fsize = st.st_size;       // il file si copia una pagina alla volta: in memoria non c'e' mai tutto
    uint64_t npages = (fsize + 4095) / 4096;
    std::string dir = mnt + "/.hyperfs-staging";
    ::mkdir(dir.c_str(), 0700);
    std::string stg = dir + "/" + std::to_string(ino) + ".tmp";
    int sfd = ::open(stg.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (sfd < 0) { res.why = "appoggio: " + std::string(strerror(errno)); ::close(fd); return res; }
    std::vector<char> done(npages, 0);
    bool ok = true;
    auto put_page = [&](uint64_t p) {
        size_t n = std::min<size_t>(4096, fsize - p * 4096);
        uint8_t page[4096];
        for (size_t o = 0; o < n;) {
            ssize_t r = ::pread(fd, page + o, n - o, p * 4096 + o);
            if (r <= 0) return false;
            o += r;
        }
        if (!write_all(sfd, page, n, p * 4096)) return false;
        // scrive subito sul disco: i blocchi vengono assegnati nell'ordine in cui le pagine arrivano
        return ::sync_file_range(sfd, p * 4096, n, SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER) == 0;
    };
    for (uint64_t p : order) {
        if (p >= npages || done[p]) continue;
        done[p] = 1;
        if (!(ok = put_page(p))) break;
    }
    for (uint64_t p = 0; ok && p < npages; p++) {
        if (done[p]) continue;
        ok = put_page(p);
    }
    if (ok) ok = ::ftruncate(sfd, fsize) == 0 && ::fsync(sfd) == 0;
    ::close(sfd);
    ::close(fd);                          // prima dello scambio: il kernel lo rifiuta se il file e' aperto
    if (!ok) { res.why = "copia nell'appoggio fallita"; ::unlink(stg.c_str()); return res; }
    try {
        swap(stg);
        res.applied = true;
    } catch (const CtlError& e) {
        res.deferred = e.code().value() == EBUSY || e.code().value() == ESTALE;
        res.why = std::string("SWAP_LEAF: ") + e.code().message();
    }
    ::unlink(stg.c_str());
    return res;
}

} // namespace hfs

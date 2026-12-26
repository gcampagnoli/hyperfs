// hyperfs: mkfs / import / export / fsck / dump in un solo eseguibile.
// Invocabile anche come mkfs.hyperfs, fsck.hyperfs, hyperfs-import, hyperfs-export, hyperfs-dump.
#include "hyperfs.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <set>
#include <unordered_map>

using namespace hfs;
namespace fs = std::filesystem;

static u8 ftype_of(u32 mode) {
    switch (mode & S_IFMT) {
    case S_IFDIR: return HFS_FT_DIR; case S_IFREG: return HFS_FT_REG; case S_IFLNK: return HFS_FT_LNK;
    case S_IFIFO: return HFS_FT_FIFO; case S_IFCHR: return HFS_FT_CHR; case S_IFBLK: return HFS_FT_BLK;
    case S_IFSOCK: return HFS_FT_SOCK; default: return HFS_FT_UNKNOWN;
    }
}
static u64 ts_ns(const timespec& t) { return u64(t.tv_sec) * 1000000000ULL + u64(t.tv_nsec); }

// ------------------------------------------------------------------ mkfs
static void create_image(const std::string& path, u64 size_bytes) {
    struct stat st{};
    if (stat(path.c_str(), &st) == 0 && S_ISBLK(st.st_mode)) return;   // dispositivo: non si tocca la dimensione
    int fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0644);
    if (fd < 0) throw Error("open " + path);
    if (size_bytes && ftruncate(fd, off_t(size_bytes)) < 0) throw Error("ftruncate");
    ::close(fd);
}

static hfs_inode_item new_inode(u32 mode, u32 uid, u32 gid, u32 nlink) {
    hfs_inode_item in{};
    u64 t = now_ns();
    in.gen = 1; in.mode = mode; in.uid = uid; in.gid = gid; in.nlink = nlink;
    in.atime_ns = in.mtime_ns = in.ctime_ns = t;
    return in;
}

static int cmd_mkfs(std::vector<std::string> a) {
    std::string label; u64 size_mb = 64, io_min = 0, io_opt = 0; bool dup = false;
    auto io_size = [](const std::string& s) {     // byte, con suffisso K o M
        size_t n = 0;
        u64 v = std::stoull(s, &n);
        std::string x = s.substr(n);
        if (x == "K" || x == "k") v <<= 10;
        else if (x == "M" || x == "m") v <<= 20;
        else if (!x.empty()) throw Error("dimensione non valida: " + s);
        if (v < HFS_BLOCK_SIZE || v > (1u << 30) || (v & (v - 1))) throw Error("dimensione di I/O non valida (potenza di 2, da 4K a 1024M): " + s);
        return v;
    };
    std::vector<std::string> pos;
    for (size_t i = 0; i < a.size(); i++) {
        if (a[i] == "--dup-meta") dup = true;
        else if (a[i] == "-L" && i + 1 < a.size()) label = a[++i];
        else if (a[i] == "-s" && i + 1 < a.size()) size_mb = std::stoull(a[++i]);
        else if (a[i] == "--io-min" && i + 1 < a.size()) io_min = io_size(a[++i]);
        else if (a[i] == "--io-opt" && i + 1 < a.size()) io_opt = io_size(a[++i]);
        else pos.push_back(a[i]);
    }
    if (io_min && io_opt && io_min > io_opt) throw Error("--io-min supera --io-opt");
    if (pos.size() != 1) { fprintf(stderr, "uso: mkfs.hyperfs [--dup-meta] [-L etichetta] [-s MiB] [--io-min N] [--io-opt N] <immagine|dispositivo>\n"); return 2; }
    // sicurezza: su un dispositivo a blocchi l'utente deve passarlo esplicitamente e non deve essere montato
    create_image(pos[0], size_mb << 20);
    Image img(pos[0], true);
    VolumeOptions o; o.label = label; o.slack_blocks = 0; o.dup_meta = dup; o.io_min = io_min; o.io_opt = io_opt;
    Builder b(img, o);
    b.put_inode(HFS_ROOT_INO, new_inode(S_IFDIR | 0755, 0, 0, 2));
    b.finish();
    printf("creato volume HyperFS: %llu blocchi da 4 KiB\n", (unsigned long long)img.size_blocks());
    hfs_super_block sb;
    img.read_bytes(0, &sb, sizeof sb);
    if (sb.profile.min_io_size || sb.profile.optimal_io_size)
        printf("I/O del supporto: minimo %u byte, ottimale %u byte\n", unsigned(sb.profile.min_io_size), unsigned(sb.profile.optimal_io_size));
    if (unsigned w = unsigned(sb.profile.io_window))
        printf("finestre apprese: lettura %u blocchi, scrittura %u blocchi (0 = mai misurata)\n",
               (w & 0xff) ? 1u << ((w & 0xff) - 1) : 0u, ((w >> 8) & 0xff) ? 1u << (((w >> 8) & 0xff) - 1) : 0u);
    return 0;
}

// ------------------------------------------------------------------ import
struct Importer {
    Builder& b;
    std::map<std::pair<u64, u64>, u64> seen;          // (dev,ino) -> ino HyperFS
    std::map<u64, hfs_inode_item> inodes;
    u64 files = 0, dirs = 0, bytes = 0;

    u64 import_dir(const std::string& path, u64 ino, const struct stat& st) {
        hfs_inode_item in = new_inode(st.st_mode, st.st_uid, st.st_gid, 2);
        in.atime_ns = ts_ns(st.st_atim); in.mtime_ns = ts_ns(st.st_mtim); in.ctime_ns = ts_ns(st.st_ctim);
        DIR* d = opendir(path.c_str());
        if (!d) throw Error("opendir " + path);
        std::vector<std::string> names;
        while (auto* e = readdir(d)) {
            std::string n = e->d_name;
            if (n != "." && n != "..") names.push_back(n);
        }
        closedir(d);
        std::sort(names.begin(), names.end());
        dirs++;
        u32 sub = 0;
        for (auto& n : names) {
            std::string p = path + "/" + n;
            struct stat cs{};
            if (lstat(p.c_str(), &cs) < 0) { fprintf(stderr, "salto %s: %s\n", p.c_str(), strerror(errno)); continue; }
            if (S_ISDIR(cs.st_mode)) {
                u64 cino = b.alloc_ino();
                b.add_dirent(ino, n, cino, HFS_FT_DIR);
                import_dir(p, cino, cs);
                sub++;
            } else {
                std::pair<u64, u64> key{cs.st_dev, cs.st_ino};
                if (cs.st_nlink > 1 && !S_ISDIR(cs.st_mode)) {
                    auto it = seen.find(key);
                    if (it != seen.end()) {
                        b.add_dirent(ino, n, it->second, ftype_of(cs.st_mode));
                        inodes[it->second].nlink++;
                        continue;
                    }
                }
                u64 cino = b.alloc_ino();
                if (cs.st_nlink > 1) seen[key] = cino;
                b.add_dirent(ino, n, cino, ftype_of(cs.st_mode));
                import_leaf(p, cino, cs);
            }
        }
        in.nlink = 2 + sub;
        inodes[ino] = in;
        copy_xattrs(path, ino);
        return ino;
    }

    void copy_xattrs(const std::string& p, u64 ino) {
        ssize_t n = llistxattr(p.c_str(), nullptr, 0);
        if (n <= 0) return;
        std::string names(size_t(n), '\0');
        n = llistxattr(p.c_str(), names.data(), names.size());
        for (size_t i = 0; n > 0 && i < size_t(n);) {
            std::string nm(names.c_str() + i);
            i += nm.size() + 1;
            if (nm.rfind("user.", 0) && nm.rfind("trusted.", 0) && nm.rfind("security.", 0) && nm.rfind("system.posix_acl_", 0)) continue;
            ssize_t vn = lgetxattr(p.c_str(), nm.c_str(), nullptr, 0);
            if (vn < 0) continue;
            std::string v(size_t(vn), '\0');
            vn = lgetxattr(p.c_str(), nm.c_str(), v.data(), v.size());
            if (vn < 0) continue;
            v.resize(size_t(vn));
            try { b.add_xattr(ino, nm, v); } catch (Error& e) { fprintf(stderr, "salto xattr %s di %s: %s\n", nm.c_str(), p.c_str(), e.what()); }
        }
    }

    void import_leaf(const std::string& p, u64 ino, const struct stat& st) {
        hfs_inode_item in = new_inode(st.st_mode, st.st_uid, st.st_gid, 1);
        in.atime_ns = ts_ns(st.st_atim); in.mtime_ns = ts_ns(st.st_mtim); in.ctime_ns = ts_ns(st.st_ctim);
        in.rdev = st.st_rdev;
        files++;
        if (S_ISLNK(st.st_mode)) {
            std::string t(4096, '\0');
            ssize_t n = readlink(p.c_str(), t.data(), t.size());
            if (n < 0) throw Error("readlink " + p);
            if (size_t(n) > HFS_MAX_SYMLINK) throw Error("symlink troppo lungo (v0, max 1024): " + p);
            b.put_inline(ino, {reinterpret_cast<const u8*>(t.data()), size_t(n)});
            in.size = u64(n); in.leaf_type = HFS_LEAF_INLINE;
        } else if (S_ISREG(st.st_mode)) {
            int fd = ::open(p.c_str(), O_RDONLY | O_NOFOLLOW);
            if (fd < 0) throw Error("open " + p + ": " + strerror(errno));
            u64 size = u64(st.st_size);
            in.size = size;
            if (size && size <= HFS_MAX_INLINE) {
                Bytes buf(size); size_t got = 0;
                while (got < size) { ssize_t r = ::read(fd, buf.data() + got, size - got); if (r <= 0) break; got += size_t(r); }
                buf.resize(got); in.size = got;
                b.put_inline(ino, buf);
                in.leaf_type = HFS_LEAF_INLINE;
            } else if (size) {
                in.nbytes = b.write_file_data(ino, size, [&](u8* dst, size_t n) {
                    ssize_t r = ::read(fd, dst, n); if (r < 0) throw Error("read " + p); return size_t(r);
                });
            }
            ::close(fd);
            bytes += in.size;
        }
        inodes[ino] = in;
        copy_xattrs(p, ino);
    }
};

static int cmd_import(std::vector<std::string> a) {
    std::string label; u64 slack_mb = 16; bool dup = false;
    std::vector<std::string> pos;
    for (size_t i = 0; i < a.size(); i++) {
        if (a[i] == "--dup-meta") dup = true;
        else if (a[i] == "-L" && i + 1 < a.size()) label = a[++i];
        else if (a[i] == "--slack-mb" && i + 1 < a.size()) slack_mb = std::stoull(a[++i]);
        else pos.push_back(a[i]);
    }
    if (pos.size() != 2) { fprintf(stderr, "uso: hyperfs-import [--dup-meta] [-L etichetta] [--slack-mb N] <cartella> <immagine>\n"
                                           "  l'immagine viene creata (o sovrascritta se e' un file regolare)\n"); return 2; }
    struct stat st{};
    if (lstat(pos[0].c_str(), &st) < 0 || !S_ISDIR(st.st_mode)) throw Error(pos[0] + " non e' una cartella");
    struct stat os{};
    if (stat(pos[1].c_str(), &os) == 0 && S_ISBLK(os.st_mode))
        throw Error("import offline su dispositivo a blocchi non consentito dallo strumento (usare un file immagine)");
    { int fd = ::open(pos[1].c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644); if (fd < 0) throw Error("creazione immagine"); ::close(fd); }
    Image img(pos[1], true);
    VolumeOptions o; o.label = label; o.slack_blocks = slack_mb * 256; o.dup_meta = dup;
    Builder b(img, o);
    Importer imp{b, {}, {}, 0, 0, 0};
    imp.import_dir(pos[0], HFS_ROOT_INO, st);
    for (auto& [ino, in] : imp.inodes) b.put_inode(ino, in);
    b.finish();
    printf("importati %llu file, %llu directory, %llu byte; volume di %llu blocchi (%llu usati)\n",
           (unsigned long long)imp.files, (unsigned long long)imp.dirs, (unsigned long long)imp.bytes,
           (unsigned long long)img.size_blocks(), (unsigned long long)b.used_blocks());
    return 0;
}

// ------------------------------------------------------------------ export
struct Exporter {
    Reader& r;
    std::map<u64, std::string> done;   // ino -> percorso (hard link)
    u64 files = 0;

    void export_dir(u64 ino, const std::string& path) {
        for (auto& e : r.readdir(ino)) {
            std::string p = path + "/" + e.name;
            auto in = r.inode(e.ino);
            if (!in) throw Error("inode " + std::to_string(e.ino) + " mancante");
            u32 mode = in->mode;
            if (e.ftype == HFS_FT_DIR) {
                if (mkdir(p.c_str(), 0700) < 0) throw Error("mkdir " + p);
                export_dir(e.ino, p);
                set_xattrs(p, e.ino);
                finish(p, *in, false);
                continue;
            }
            if (auto it = done.find(e.ino); it != done.end()) {
                if (link(it->second.c_str(), p.c_str()) < 0) throw Error("link " + p);
                continue;
            }
            done[e.ino] = p;
            files++;
            switch (mode & S_IFMT) {
            case S_IFREG: {
                Bytes data = r.read_file(e.ino, *in);
                int fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
                if (fd < 0) throw Error("creat " + p);
                size_t off = 0;
                while (off < data.size()) { ssize_t w = ::write(fd, data.data() + off, data.size() - off); if (w <= 0) throw Error("write " + p); off += size_t(w); }
                ::close(fd);
                break;
            }
            case S_IFLNK: {
                Bytes t = r.read_file(e.ino, *in);
                std::string s(t.begin(), t.end());
                if (symlink(s.c_str(), p.c_str()) < 0) throw Error("symlink " + p);
                break;
            }
            case S_IFIFO: if (mkfifo(p.c_str(), 0600) < 0) throw Error("mkfifo " + p); break;
            case S_IFCHR: case S_IFBLK:
                if (mknod(p.c_str(), mode & S_IFMT, dev_t(in->rdev)) < 0) fprintf(stderr, "mknod %s: %s\n", p.c_str(), strerror(errno));
                break;
            default: fprintf(stderr, "salto %s (tipo non esportabile)\n", p.c_str()); continue;
            }
            set_xattrs(p, e.ino);
            finish(p, *in, S_ISLNK(mode));
        }
    }
    void set_xattrs(const std::string& p, u64 ino) {
        for (auto& x : r.xattrs(ino))
            if (lsetxattr(p.c_str(), x.name.c_str(), x.value.data(), x.value.size(), 0) < 0)
                fprintf(stderr, "avviso: xattr %s su %s: %s\n", x.name.c_str(), p.c_str(), strerror(errno));
    }
    static void finish(const std::string& p, const hfs_inode_item& in, bool link) {
        if (lchown(p.c_str(), in.uid, in.gid) < 0) { /* non root: ignora */ }
        if (!link) chmod(p.c_str(), in.mode & 07777);
        timespec ts[2] = {{time_t(in.atime_ns / 1000000000ULL), long(in.atime_ns % 1000000000ULL)},
                          {time_t(in.mtime_ns / 1000000000ULL), long(in.mtime_ns % 1000000000ULL)}};
        utimensat(AT_FDCWD, p.c_str(), ts, AT_SYMLINK_NOFOLLOW);
    }
};

static void select_snapshot(Reader& r, const std::string& arg) {
    for (auto& e : r.snapshots())
        if (arg == std::to_string(e.id) || arg == (const char*)e.name) { r.use_snapshot(e); return; }
    throw Error("snapshot inesistente: " + arg);
}

static int cmd_export(std::vector<std::string> a) {
    std::string snap;
    for (size_t i = 0; i + 1 < a.size(); i++)
        if (a[i] == "--snapshot") { snap = a[i + 1]; a.erase(a.begin() + i, a.begin() + i + 2); break; }
    if (a.size() != 2) { fprintf(stderr, "uso: hyperfs-export [--snapshot <id|nome>] <immagine> <cartella-vuota-da-creare>\n"); return 2; }
    Image img(a[0]);
    Reader r(img);
    if (!snap.empty()) select_snapshot(r, snap);
    if (fs::exists(a[1])) throw Error(a[1] + " esiste gia'");
    if (mkdir(a[1].c_str(), 0700) < 0) throw Error("mkdir " + a[1]);
    Exporter ex{r, {}, 0};
    ex.export_dir(HFS_ROOT_INO, a[1]);
    auto root = r.inode(HFS_ROOT_INO);
    ex.set_xattrs(a[1], HFS_ROOT_INO);
    if (root) Exporter::finish(a[1], *root, false);
    printf("esportati %llu file\n", (unsigned long long)ex.files);
    return 0;
}

// ------------------------------------------------------------------ fsck
struct Fsck {
    explicit Fsck(Reader& rr) : r(rr) {}
    Reader& r;
    u64 errors = 0, warnings = 0;
    std::map<u64, u8> blockuse;      // blocco -> 1 nodo, 2 dati (solo per rilevare sovrapposizioni)
    u64 nodes = 0, items = 0;
    bool quiet = false;              // non stampa gli errori (se ne usa solo il conteggio)
    std::string ctx;                 // "snapshot N: " mentre si controlla uno snapshot
    std::set<u64> all_blocks;        // blocchi referenziati da tutti gli alberi (vivo + snapshot)
    u64 referenced = 0;              // risultato: blocchi in uso (comprensivi dei primi riservati e della tabella degli snapshot)

    void err(const std::string& m) { errors++; if (!quiet) fprintf(stderr, "ERRORE: %s%s\n", ctx.c_str(), m.c_str()); }
    void warn(const std::string& m) { warnings++; fprintf(stderr, "avviso: %s%s\n", ctx.c_str(), m.c_str()); }

    void claim(u64 b, u8 kind, const std::string& who) {
        if (b < HFS_FIRST_DATA_BLOCK || b >= r.sb().total_blocks) { err(who + ": blocco " + std::to_string(b) + " fuori dal volume"); return; }
        auto ins = blockuse.emplace(b, kind);
        if (!ins.second && !(kind == 5 && ins.first->second == 5 && (r.sb().feat_incompat & HFS_INCOMPAT_REFLINK)))     // 5 = dati PLAIN
            err(who + ": blocco " + std::to_string(b) + " usato due volte");
    }

    void walk(u64 ref, int level, const Key* parent_first, Key& last, bool& have_last) {
        const u64 bn = HFS_BREF_BLK(ref), mirror = HFS_BREF_MIRROR(ref);
        Bytes b;
        try { b = r.read_node(ref); } catch (Error& e) { err(e.what()); return; }
        claim(bn, 1, "nodo");
        if (r.sb().feat_incompat & HFS_INCOMPAT_DUPMETA) {
            if (!mirror) err("nodo " + std::to_string(bn) + ": senza copia");
            else {
                claim(mirror, 1, "copia del nodo");
                for (u64 at : {bn, mirror}) {
                    try { if (r.read_node_copy(at, bn) != b) err("nodo " + std::to_string(bn) + ": le due copie sono diverse"); }
                    catch (Error& e) { err(std::string(e.what()) + (at == bn ? " (primario; la copia e' buona)" : " (copia)")); }
                }
            }
        } else if (mirror) err("nodo " + std::to_string(bn) + ": bref con copia senza il bit di funzionalita'");
        nodes++;
        hfs_node_header h; std::memcpy(&h, b.data(), sizeof h);
        if (h.level != level) { err("nodo " + std::to_string(bn) + ": livello " + std::to_string(h.level) + " invece di " + std::to_string(level)); return; }
        if (h.gen > r.sb().gen) err("nodo " + std::to_string(bn) + ": generazione nel futuro");
        u32 n = h.nritems;
        if (level == 0) {
            if (sizeof h + u64(n) * sizeof(hfs_leaf_item) > HFS_BLOCK_SIZE) { err("foglia " + std::to_string(bn) + ": troppi elementi"); return; }
            u32 lowest = HFS_BLOCK_SIZE;
            for (u32 i = 0; i < n; i++) {
                hfs_leaf_item it; std::memcpy(&it, b.data() + sizeof h + i * sizeof it, sizeof it);
                Key k = from_disk(it.key);
                if (i == 0 && parent_first && k != *parent_first) err("foglia " + std::to_string(bn) + ": prima chiave diversa da quella del genitore");
                if (have_last && !(last < k)) err("foglia " + std::to_string(bn) + ": chiavi non ordinate");
                last = k; have_last = true; items++;
                if (u64(it.data_off) + it.data_size > HFS_BLOCK_SIZE || it.data_off < sizeof h + u64(n) * sizeof it)
                    err("foglia " + std::to_string(bn) + ": dati dell'elemento fuori limite");
                lowest = std::min(lowest, it.data_off);
            }
            return;
        }
        if (sizeof h + u64(n) * sizeof(hfs_node_ptr) > HFS_BLOCK_SIZE || n == 0) { err("nodo " + std::to_string(bn) + ": numero puntatori errato"); return; }
        for (u32 i = 0; i < n; i++) {
            hfs_node_ptr p; std::memcpy(&p, b.data() + sizeof h + i * sizeof p, sizeof p);
            Key k = from_disk(p.key);
            if (i == 0 && parent_first && k != *parent_first) err("nodo " + std::to_string(bn) + ": prima chiave diversa da quella del genitore");
            walk(p.blocknr, level - 1, &k, last, have_last);
        }
    }

    // Controlla l'albero con la radice attuale del Reader (vivo o uno snapshot).
    void check_tree() {
        const auto& sb = r.sb();
        nodes = items = 0;
        blockuse.clear();
        Key last{}; bool have = false;
        try {
            Bytes root = r.read_node(sb.root_blocknr);
            hfs_node_header h; std::memcpy(&h, root.data(), sizeof h);
            walk(sb.root_blocknr, h.level, nullptr, last, have);
        } catch (Error& e) { err(e.what()); return; }
        printf("%salbero: %llu nodi, %llu elementi\n", ctx.c_str(), (unsigned long long)nodes, (unsigned long long)items);

        // pass 2: inode, directory, estensioni
        std::map<u64, hfs_inode_item> inodes;
        std::map<u64, std::vector<std::pair<Key, hfs_file_extent>>> extents;
        std::map<u64, u64> refs, subdirs, parents;
        std::map<u64, std::set<u64>> csums;     // ino -> offset estensioni con CSUM
        std::set<u64> xattr_owners;
        std::map<u64, hfs_chunk_item> chunks;           // foglia PACKED
        std::map<u64, hfs_segment_item> segs;
        std::map<u64, hfs_dict_item> dicts;
        std::map<u64, u64> chunk_refs;                  // riferimenti contati dagli elementi PACKED e dalle sequenze
        std::map<u64, u64> seq_cnt;                     // riferimenti alle sequenze (da file e da altre sequenze)
        struct Seq { hfs_seq_item h; std::vector<hfs_packed_ref> refs; };
        std::map<u64, Seq> seqs;                        // dedup gerarchica
        std::map<u64, std::vector<std::pair<u64, std::vector<hfs_packed_ref>>>> packed;   // ino -> (offset, riferimenti)
        std::map<u64, std::vector<std::pair<u64, std::vector<hfs_packed_ref>>>> base;     // base dei file PACKED scritti in parte
        std::map<u64, std::vector<std::pair<u64, std::vector<hfs_packed_ref>>>> staged;   // archiviazione a campate in corso
        struct DE { u64 dir, ino; u8 ftype; };
        std::vector<DE> dents;
        r.scan(Key{}, [&](const Key& k, std::span<const u8> d) {
            switch (k.type) {
            case HFS_INODE_ITEM:
                if (d.size() != sizeof(hfs_inode_item)) { err("inode " + std::to_string(k.objectid) + ": elemento di dimensione errata"); break; }
                hfs_inode_item in; std::memcpy(&in, d.data(), sizeof in); inodes[k.objectid] = in; break;
            case HFS_DIR_ENTRY_ITEM:
                try {
                    auto es = parse_dirents(k, d);
                    if (d.size() > HFS_MAX_ITEM_DATA) err("elemento di directory troppo grande");
                    for (auto& e : es) {
                        if (name_hash(e.name) != k.offset) err("hash del nome diverso dalla chiave: " + e.name);
                        dents.push_back({k.objectid, e.ino, e.ftype});
                    }
                } catch (Error& e) { err(e.what()); }
                break;
            case HFS_FILE_EXTENT_ITEM:
                if (d.empty()) { err("estensione vuota"); break; }
                hfs_file_extent fe; std::memset(&fe, 0, sizeof fe);
                if (d[0] == HFS_EXT_PACKED) {
                    hfs_packed_extent pe;
                    if (d.size() < sizeof pe) { err("estensione PACKED troncata"); break; }
                    std::memcpy(&pe, d.data(), sizeof pe);
                    if (!pe.nrefs || pe.nrefs > HFS_PACKED_MAX_REFS || d.size() != sizeof pe + u64(pe.nrefs) * sizeof(hfs_packed_ref)) { err("estensione PACKED di " + std::to_string(k.objectid) + ": lunghezza errata"); break; }
                    std::vector<hfs_packed_ref> v(pe.nrefs);
                    std::memcpy(v.data(), d.data() + sizeof pe, pe.nrefs * sizeof(hfs_packed_ref));
                    u64 sum = 0; for (auto& r : v) sum += r.len & ~HFS_SEQ_FLAG;
                    if (sum != pe.len) err("estensione PACKED di " + std::to_string(k.objectid) + ": len diversa dalla somma dei chunk");
                    for (auto& r : v) { if (r.len & HFS_SEQ_FLAG) seq_cnt[r.id]++; else chunk_refs[r.id]++; }
                    packed[k.objectid].push_back({k.offset, std::move(v)});
                    break;
                }
                if (d.size() < sizeof(hfs_file_extent)) { err("estensione troncata"); break; }
                std::memcpy(&fe, d.data(), sizeof fe);
                extents[k.objectid].push_back({k, fe});
                if (fe.kind == HFS_EXT_INLINE && d.size() != sizeof fe + fe.len) err("estensione inline di " + std::to_string(k.objectid) + ": lunghezza errata");
                break;
            case HFS_BASE_ITEM: {
                hfs_packed_extent pe;
                if (d.size() < sizeof pe) { err("elemento BASE troncato"); break; }
                std::memcpy(&pe, d.data(), sizeof pe);
                if (pe.kind != HFS_EXT_PACKED || !pe.nrefs || pe.nrefs > HFS_PACKED_MAX_REFS || d.size() != sizeof pe + u64(pe.nrefs) * sizeof(hfs_packed_ref)) { err("elemento BASE di " + std::to_string(k.objectid) + ": lunghezza errata"); break; }
                std::vector<hfs_packed_ref> v(pe.nrefs);
                std::memcpy(v.data(), d.data() + sizeof pe, pe.nrefs * sizeof(hfs_packed_ref));
                u64 sum = 0; for (auto& r : v) { sum += r.len & ~HFS_SEQ_FLAG; }
                if (sum != pe.len) err("elemento BASE di " + std::to_string(k.objectid) + ": len diversa dalla somma dei chunk");
                for (auto& r : v) { if (r.len & HFS_SEQ_FLAG) seq_cnt[r.id]++; else chunk_refs[r.id]++; }
                base[k.objectid].push_back({k.offset, std::move(v)});
                break;
            }
            case HFS_STAGE_ITEM: {
                hfs_packed_extent pe;
                if (d.size() < sizeof pe) { err("elemento STAGE troncato"); break; }
                std::memcpy(&pe, d.data(), sizeof pe);
                if (pe.kind != HFS_EXT_PACKED || !pe.nrefs || pe.nrefs > HFS_PACKED_MAX_REFS || d.size() != sizeof pe + u64(pe.nrefs) * sizeof(hfs_packed_ref)) { err("elemento STAGE di " + std::to_string(k.objectid) + ": lunghezza errata"); break; }
                std::vector<hfs_packed_ref> v(pe.nrefs);
                std::memcpy(v.data(), d.data() + sizeof pe, pe.nrefs * sizeof(hfs_packed_ref));
                u64 sum = 0; for (auto& r : v) { sum += r.len & ~HFS_SEQ_FLAG; }
                if (sum != pe.len) err("elemento STAGE di " + std::to_string(k.objectid) + ": len diversa dalla somma dei chunk");
                for (auto& r : v) { if (r.len & HFS_SEQ_FLAG) seq_cnt[r.id]++; else chunk_refs[r.id]++; }
                staged[k.objectid].push_back({k.offset, std::move(v)});
                break;
            }
            case HFS_CSUM_ITEM: csums[k.objectid].insert(k.offset); break;
            case HFS_CHUNK_ITEM:
                if (k.objectid != HFS_CHUNK_OBJ || d.size() != sizeof(hfs_chunk_item)) { err("elemento CHUNK malformato"); break; }
                hfs_chunk_item ci; std::memcpy(&ci, d.data(), sizeof ci);
                if (chunk_id(ci.hash) != k.offset) err("chunk " + std::to_string(k.offset) + ": id diverso dall'impronta");
                chunks[k.offset] = ci; break;
            case HFS_QUOTA_ITEM: {
                if (k.objectid != HFS_CHUNK_OBJ || d.size() != sizeof(hfs_quota_item) || (k.offset >> 32) > 1) { err("elemento QUOTA malformato"); break; }
                hfs_quota_item q; std::memcpy(&q, d.data(), sizeof q);
                if ((q.blk_hard && q.blk_soft > q.blk_hard) || (q.ino_hard && q.ino_soft > q.ino_hard)) err("quota " + std::to_string(k.offset & 0xffffffffu) + ": soft oltre hard");
                if (!(sb.feat_incompat & HFS_INCOMPAT_QUOTA)) err("elemento QUOTA senza il bit di funzionalita'");
                break;
            }
            case HFS_SEQ_ITEM: {
                if (k.objectid != HFS_CHUNK_OBJ || !k.offset || d.size() < sizeof(hfs_seq_item)) { err("elemento SEQ malformato"); break; }
                Seq sq; std::memcpy(&sq.h, d.data(), sizeof sq.h);
                if (sq.h.nrefs < (sq.h.enc ? 1u : 2u) || sq.h.nrefs > HFS_SEQ_MAX_REFS || d.size() != sizeof sq.h + u64(sq.h.nrefs) * sizeof(hfs_packed_ref)) { err("sequenza " + std::to_string(k.offset) + ": lunghezza errata"); break; }
                sq.refs.resize(sq.h.nrefs);
                std::memcpy(sq.refs.data(), d.data() + sizeof sq.h, sq.h.nrefs * sizeof(hfs_packed_ref));
                for (auto& r : sq.refs) { if (r.len & HFS_SEQ_FLAG) seq_cnt[r.id]++; else chunk_refs[r.id]++; }
                seqs[k.offset] = std::move(sq);
                break;
            }
            case HFS_DICT_ITEM:
                if (k.objectid != HFS_CHUNK_OBJ || d.size() != sizeof(hfs_dict_item) || !k.offset || k.offset > 0xffff) { err("elemento DICT malformato"); break; }
                hfs_dict_item di; std::memcpy(&di, d.data(), sizeof di); dicts[k.offset] = di; break;
            case HFS_SEGMENT_ITEM:
                if (k.objectid != HFS_CHUNK_OBJ || d.size() != sizeof(hfs_segment_item)) { err("elemento SEGMENT malformato"); break; }
                hfs_segment_item sg; std::memcpy(&sg, d.data(), sizeof sg); segs[k.offset] = sg; break;
            case HFS_XATTR_ITEM:
                try {
                    if (d.size() > HFS_MAX_ITEM_DATA) err("elemento xattr troppo grande");
                    std::set<std::string> seen;
                    for (auto& x : parse_xattrs(d)) {
                        if (name_hash(x.name) != k.offset) err("hash xattr diverso dalla chiave: " + x.name);
                        if (!seen.insert(x.name).second) err("xattr duplicato: " + x.name);
                    }
                    xattr_owners.insert(k.objectid);
                } catch (Error& e) { err(e.what()); }
                break;
            case HFS_STATS_ITEM:
                if (d.size() != sizeof(hfs_stats_item)) err("STATS di " + std::to_string(k.objectid) + ": lunghezza errata");
                if (k.offset != 0) err("STATS con offset non zero");
                xattr_owners.insert(k.objectid);
                break;
            default: warn("elemento di tipo sconosciuto " + std::to_string(k.type)); break;
            }
            return true;
        });
        if (!inodes.count(HFS_ROOT_INO)) { err("manca l'inode radice"); return; }
        if ((inodes[HFS_ROOT_INO].mode & S_IFMT) != S_IFDIR) err("la radice non e' una directory");

        for (u64 o : xattr_owners) if (!inodes.count(o)) err("xattr/STATS di un inode inesistente: " + std::to_string(o));
        for (auto& e : dents) {
            auto it = inodes.find(e.ino);
            if (it == inodes.end()) { err("voce in dir " + std::to_string(e.dir) + " punta all'inode inesistente " + std::to_string(e.ino)); continue; }
            if (ftype_of(it->second.mode) != e.ftype) err("tipo della voce diverso dall'inode " + std::to_string(e.ino));
            if (!inodes.count(e.dir) || (inodes[e.dir].mode & S_IFMT) != S_IFDIR) err("voce dentro un inode che non e' directory: " + std::to_string(e.dir));
            refs[e.ino]++;
            if (e.ftype == HFS_FT_DIR) { subdirs[e.dir]++; if (parents.count(e.ino)) err("directory " + std::to_string(e.ino) + " con due genitori"); parents[e.ino] = e.dir; }
        }
        for (auto& [ino, in] : inodes) {
            std::string w = "inode " + std::to_string(ino);
            bool dir = (in.mode & S_IFMT) == S_IFDIR;
            if (ino != HFS_ROOT_INO && !refs.count(ino)) {
                if (in.nlink == 0) { warn(w + ": inode con nlink 0 non ancora eliminato (il kernel lo recupera al montaggio)"); }
                else err(w + ": orfano");
            }
            u64 want = dir ? 2 + subdirs[ino] : refs[ino];
            if (!refs.count(ino) && ino != HFS_ROOT_INO && in.nlink == 0) want = 0;
            if (ino == HFS_ROOT_INO && !dir) want = 0;
            if (in.nlink != want) err(w + ": nlink " + std::to_string(in.nlink) + " invece di " + std::to_string(want));
            if (dir) {
                if (extents.count(ino)) err(w + ": directory con estensioni");
                continue;
            }
            auto ex = extents[ino];
            u64 end = 0, nbytes = 0;
            {   // archiviazione a campate: stato lecito solo in un file PLAIN, con elementi densi da 0 che non coprono tutto il file
                bool st = staged.count(ino) > 0, flag = (in.flags & HFS_INO_PACKSTAGE) != 0;
                if (in.flags & ~(HFS_INO_PACKSTAGE | HFS_INO_PREALLOC | HFS_INO_OVERLAY)) err(w + ": flag sconosciuti " + std::to_string(in.flags));
                if (st && !flag) err(w + ": elementi STAGE senza il flag sull'inode");
                if (!st && flag) err(w + ": flag di archiviazione a campate senza elementi STAGE");
                if (st) {
                    if (in.leaf_type != HFS_LEAF_PLAIN) err(w + ": elementi STAGE in un file non PLAIN");
                    u64 pos = 0;
                    for (auto& [off, refs] : staged[ino]) {
                        if (off != pos) err(w + ": elementi STAGE non contigui (offset " + std::to_string(off) + " invece di " + std::to_string(pos) + ")");
                        for (auto& r : refs) {
                            pos += r.len & ~HFS_SEQ_FLAG;
                            if (r.len & HFS_SEQ_FLAG) {
                                auto q = seqs.find(r.id);
                                if (q == seqs.end() || !q->second.h.enc || q->second.h.len != (r.len & ~HFS_SEQ_FLAG)) err(w + ": STAGE: nodo con codec errato " + std::to_string(r.id));
                                continue;
                            }
                            auto c = chunks.find(r.id);
                            if (c == chunks.end()) { err(w + ": STAGE: riferimento a un chunk inesistente " + std::to_string(r.id)); continue; }
                            if (c->second.raw_len != r.len) err(w + ": STAGE: lunghezza del riferimento diversa da quella del chunk " + std::to_string(r.id));
                        }
                    }
                    if (pos >= in.size) err(w + ": archiviazione a campate completa ma non conclusa (" + std::to_string(pos) + " di " + std::to_string(in.size) + " byte)");
                }
            }
            if (in.leaf_type == HFS_LEAF_PACKED) {
                if (!ex.empty()) err(w + ": foglia PACKED con estensioni non PACKED");
                if (csums.count(ino)) err(w + ": foglia PACKED con elementi CSUM");
                if (!(sb.feat_incompat & HFS_INCOMPAT_PACKED)) err(w + ": foglia PACKED ma il volume non dichiara la feature");
                u64 pos = 0, comp = 0;
                for (auto& [off, refs] : packed[ino]) {
                    if (off != pos) err(w + ": elementi PACKED non contigui (offset " + std::to_string(off) + " invece di " + std::to_string(pos) + ")");
                    for (auto& r : refs) {
                        pos += r.len & ~HFS_SEQ_FLAG;
                        if (r.len & HFS_SEQ_FLAG) {
                            auto s = seqs.find(r.id);
                            if (s == seqs.end()) { err(w + ": riferimento a una sequenza inesistente " + std::to_string(r.id)); continue; }
                            if (s->second.h.len != (r.len & ~HFS_SEQ_FLAG)) err(w + ": lunghezza del riferimento diversa da quella della sequenza " + std::to_string(r.id));
                            continue;
                        }
                        auto c = chunks.find(r.id);
                        if (c == chunks.end()) { err(w + ": riferimento a un chunk inesistente " + std::to_string(r.id)); continue; }
                        if (c->second.raw_len != r.len) err(w + ": lunghezza del riferimento diversa da quella del chunk " + std::to_string(r.id));
                        comp += c->second.comp_len;
                    }
                }
                if (pos != in.size && in.nlink != 0) err(w + ": i chunk coprono " + std::to_string(pos) + " byte invece di " + std::to_string(in.size));
                u64 want_nb = (comp + 511) / 512 * 512;
                // nbytes di un file PACKED e' informativo: fotografa lo spazio memorizzato al momento dell'archiviazione; la
                // ricompressione di un chunk condiviso non aggiorna tutti i file che lo usano. Si controlla solo che sia plausibile.
                if (in.nbytes > 2 * (in.size + 511) / 512 * 512 + 4096) err(w + ": nbytes " + std::to_string(in.nbytes) + " implausibile");

                continue;
            }
            if (packed.count(ino)) err(w + ": elementi PACKED in un inode non PACKED");
            {   // base sotto le estensioni: elementi densi da 0, non oltre la fine del file
                bool has = base.count(ino) > 0, flag = (in.flags & HFS_INO_OVERLAY) != 0;
                if (has && !flag) err(w + ": elementi BASE senza il flag sull'inode");
                if (flag && !has && in.nlink) err(w + ": flag di base senza elementi BASE");
                if (flag && !(sb.feat_incompat & HFS_INCOMPAT_OVERLAY)) err(w + ": base ma il volume non dichiara la feature");
                if (flag && in.leaf_type != HFS_LEAF_PLAIN) err(w + ": base in un file non PLAIN");
                u64 pos = 0;
                if (has) for (auto& [off, refs] : base[ino]) {
                    if (off != pos) err(w + ": elementi BASE non contigui (offset " + std::to_string(off) + " invece di " + std::to_string(pos) + ")");
                    for (auto& r : refs) {
                        pos += r.len & ~HFS_SEQ_FLAG;
                        if (r.len & HFS_SEQ_FLAG) {
                            auto q = seqs.find(r.id);
                            if (q == seqs.end() || q->second.h.len != (r.len & ~HFS_SEQ_FLAG)) err(w + ": BASE: sequenza errata " + std::to_string(r.id));
                            continue;
                        }
                        auto c = chunks.find(r.id);
                        if (c == chunks.end()) err(w + ": BASE: riferimento a un chunk inesistente " + std::to_string(r.id));
                        else if (c->second.raw_len != r.len) err(w + ": BASE: lunghezza del riferimento diversa da quella del chunk " + std::to_string(r.id));
                    }
                }
                if (pos > in.size) err(w + ": la base va oltre la fine del file");
            }
            for (auto& [k, fe] : ex) {
                if (k.offset < end) err(w + ": estensioni sovrapposte");
                if (k.offset % HFS_BLOCK_SIZE) err(w + ": estensione non allineata");
                end = k.offset + fe.len;
                if (fe.kind == HFS_EXT_INLINE && end > in.size) err(w + ": estensione inline oltre la dimensione del file");
                if (fe.kind == HFS_EXT_PREALLOC) {      // puo' stare oltre la fine del file (KEEP_SIZE); niente CSUM
                    if (fe.nblocks == 0 || fe.nblocks > HFS_MAX_EXTENT_BLOCKS || fe.nblocks * HFS_BLOCK_SIZE != fe.len) { err(w + ": estensione PREALLOC incoerente"); continue; }
                    if (!(sb.feat_incompat & HFS_INCOMPAT_PREALLOC) || !(in.flags & HFS_INO_PREALLOC)) err(w + ": estensione PREALLOC senza feature o flag");
                    for (u64 i = 0; i < fe.nblocks; i++) claim(fe.phys_block + i, 2, w);
                    nbytes += fe.nblocks * HFS_BLOCK_SIZE;
                }
                if (fe.kind == HFS_EXT_PLAIN) {
                    if (fe.nblocks == 0 || fe.nblocks > HFS_MAX_EXTENT_BLOCKS || fe.nblocks * HFS_BLOCK_SIZE != fe.len) { err(w + ": estensione PLAIN incoerente"); continue; }
                    if (k.offset + (fe.nblocks - 1) * HFS_BLOCK_SIZE >= in.size) err(w + ": blocchi mappati oltre la fine del file");
                    if (!csums[ino].count(k.offset)) { err(w + ": estensione senza CSUM"); continue; }
                    auto cs = r.get(Key{ino, HFS_CSUM_ITEM, k.offset});
                    if (!cs || cs->size() != fe.nblocks * 4) { err(w + ": CSUM di dimensione errata"); continue; }
                    Bytes blk(HFS_BLOCK_SIZE);
                    for (u64 i = 0; i < fe.nblocks; i++) {
                        claim(fe.phys_block + i, 5, w);
                        if (fe.phys_block + i >= sb.total_blocks) continue;
                        r.image().read_block(fe.phys_block + i, blk.data());
                        u32 want_c; std::memcpy(&want_c, cs->data() + i * 4, 4);
                        if (want_c != crc32c(~0u, blk)) err(w + ": checksum dati errato al blocco " + std::to_string(fe.phys_block + i));
                    }
                    nbytes += fe.nblocks * HFS_BLOCK_SIZE;
                }
            }
            if (in.flags & HFS_INO_OVERLAY) {      // con la base nbytes e' informativo, come nei file PACKED
                if (in.nbytes > nbytes + 2 * (in.size + 511) / 512 * 512 + 4096) err(w + ": nbytes " + std::to_string(in.nbytes) + " implausibile");
            } else if (in.nbytes != nbytes) err(w + ": nbytes " + std::to_string(in.nbytes) + " invece di " + std::to_string(nbytes));
            if ((in.mode & S_IFMT) == S_IFLNK && (ex.size() != 1 || in.size != ex[0].second.len)) err(w + ": symlink malformato");
        }
        for (auto& [ino, cs] : csums) for (auto off : cs) {
            bool ok = false;
            for (auto& [k, fe] : extents[ino]) if (k.offset == off && fe.kind == HFS_EXT_PLAIN) ok = true;
            if (!ok) err("CSUM orfano per inode " + std::to_string(ino));
        }
        // foglia PACKED: chunk, segmenti, riferimenti
        for (auto& [ino, v] : packed) if (!inodes.count(ino)) err("elementi PACKED di un inode inesistente: " + std::to_string(ino));
        for (auto& [ino, v] : staged) if (!inodes.count(ino)) err("elementi STAGE di un inode inesistente: " + std::to_string(ino));
        for (auto& [ino, v] : base) if (!inodes.count(ino)) err("elementi BASE di un inode inesistente: " + std::to_string(ino));
        {
            std::map<u64, u64> seg_live, dict_refs;
            std::map<u64, std::vector<std::pair<u32, u32>>> seg_chunks;
            for (auto& [id, di] : dicts) {
                std::string w = "dizionario " + std::to_string(id);
                for (u64 i = 0; i < di.nblocks; i++) claim(di.start + i, 4, w);
                try {
                    const Bytes& b = r.read_dict(u32(id));
                    uint32_t zid; std::memcpy(&zid, b.data() + (di.size == HFS_MODEL_SIZE ? 0 : 4), 4);     // modello: la sigla
                    if (zid != di.zdict_id) err(w + ": DictID diverso dall'intestazione zstd");
                } catch (Error& e) { err(w + ": " + e.what()); }
            }
            if (!seqs.empty() && !(sb.feat_incompat & HFS_INCOMPAT_SEQ)) err("sequenze condivise ma il volume non dichiara la feature");
            for (auto& [id, sq] : seqs) {
                std::string w = "sequenza " + std::to_string(id);
                u64 want = seq_cnt.count(id) ? seq_cnt[id] : 0, sum = 0; u32 depth = 0;
                if (sq.h.refs != want) err(w + ": refs " + std::to_string(sq.h.refs) + " invece di " + std::to_string(want));
                if (!want) err(w + ": nessun riferimento (dovrebbe essere stata eliminata)");
                for (auto& r : sq.refs) {
                    sum += r.len & ~HFS_SEQ_FLAG;
                    if (r.len & HFS_SEQ_FLAG) {
                        auto c = seqs.find(r.id);
                        if (c == seqs.end()) { err(w + ": figlio sequenza inesistente " + std::to_string(r.id)); continue; }
                        if (c->second.h.len != (r.len & ~HFS_SEQ_FLAG)) err(w + ": lunghezza del figlio " + std::to_string(r.id) + " diversa");
                        if (c->second.h.depth >= sq.h.depth) err(w + ": profondita' non decrescente verso il figlio " + std::to_string(r.id));
                        depth = std::max<u32>(depth, c->second.h.depth);
                    } else {
                        auto c = chunks.find(r.id);
                        if (c == chunks.end()) { err(w + ": figlio chunk inesistente " + std::to_string(r.id)); continue; }
                        if (c->second.raw_len != r.len) err(w + ": lunghezza del figlio chunk " + std::to_string(r.id) + " diversa");
                    }
                }
                if (sq.h.enc == HFS_ENC_MP3) {
                    if (!(sb.feat_incompat & HFS_INCOMPAT_CODEC) || !(sb.codecs & (1u << HFS_ENC_MP3))) err(w + ": codec non dichiarato nel superblocco");
                    if (sq.h.eol || sum > HFS_ENC_MAX_DECODED || depth || !sq.h.len || sq.h.len > HFS_ENC_MAX) err(w + ": nodo MP3 non valido");
                    if (sq.h.width) {
                        auto m = dicts.find(sq.h.width);
                        if (m == dicts.end() || m->second.size != HFS_MODEL_SIZE) err(w + ": modello " + std::to_string(sq.h.width) + " inesistente");
                        dict_refs[sq.h.width]++;
                    }
                    sum = sq.h.len;          // lo verifica la ricostruzione del contenuto
                } else if (sq.h.enc) {
                    if (!(sb.feat_incompat & HFS_INCOMPAT_CODEC)) err(w + ": nodo con codec ma il volume non dichiara la feature");
                    if (sq.h.enc == HFS_ENC_HEX && !(sb.codecs & (1u << HFS_ENC_HEX) && sb.feat_incompat & HFS_INCOMPAT_CODEC_EXT)) err(w + ": codec non dichiarato nel superblocco");
                    if ((sq.h.enc == HFS_ENC_HEX ? !hfs_hex_valid(sq.h.width, sq.h.eol) : sq.h.enc != HFS_ENC_BASE64 || !hfs_b64_valid(sq.h.width, sq.h.eol)) || sum > HFS_ENC_MAX_DECODED || depth) err(w + ": nodo con codec non valido");
                    else sum = sq.h.enc == HFS_ENC_HEX ? hfs_hex_len(sum, sq.h.width, sq.h.eol) : hfs_b64_len(sum, sq.h.width, sq.h.eol);
                }
                if (sum != sq.h.len) err(w + ": len " + std::to_string(sq.h.len) + " diversa dalla somma dei figli " + std::to_string(sum));
                if (sq.h.depth != depth + 1 || sq.h.depth > HFS_SEQ_MAX_DEPTH) err(w + ": profondita' " + std::to_string(sq.h.depth) + " invece di " + std::to_string(depth + 1));
            }
            for (auto& [id, ci] : chunks) {
                std::string w = "chunk " + std::to_string(id);
                u64 want = chunk_refs.count(id) ? chunk_refs[id] : 0;
                if (ci.refs != want) err(w + ": refs " + std::to_string(ci.refs) + " invece di " + std::to_string(want));
                if (!want) err(w + ": nessun riferimento (dovrebbe essere stato eliminato)");
                if (ci.dict_id) { if (!dicts.count(ci.dict_id) || dicts[ci.dict_id].size == HFS_MODEL_SIZE) err(w + ": dizionario " + std::to_string(ci.dict_id) + " inesistente"); dict_refs[ci.dict_id]++; }
                auto sg = segs.find(ci.seg_start);
                if (sg == segs.end()) { err(w + ": segmento " + std::to_string(ci.seg_start) + " inesistente"); continue; }
                if (u64(ci.seg_off) + ci.comp_len > u64(sg->second.nblocks) * HFS_BLOCK_SIZE) err(w + ": esce dal segmento");
                if (u64(ci.seg_off) + ci.comp_len > sg->second.used) err(w + ": oltre i byte usati del segmento");
                seg_live[ci.seg_start]++;
                seg_chunks[ci.seg_start].push_back({u32(ci.seg_off), u32(ci.comp_len)});
                try { r.read_chunk(id); } catch (Error& e) { err(w + ": " + e.what()); }
            }
            for (auto& [id, di] : dicts)
                if (di.refs != dict_refs[id]) err("dizionario " + std::to_string(id) + ": refs " + std::to_string(di.refs) + " invece di " + std::to_string(dict_refs[id]));
            for (auto& [start, sg] : segs) {
                std::string w = "segmento " + std::to_string(start);
                if (!sg.nblocks || sg.nblocks > HFS_SEG_MAX_BLOCKS) err(w + ": nblocks " + std::to_string(sg.nblocks) + " non valido");
                for (u64 i = 0; i < sg.nblocks; i++) claim(start + i, 3, w);
                if (sg.live != seg_live[start]) err(w + ": live " + std::to_string(sg.live) + " invece di " + std::to_string(seg_live[start]));
                if (!sg.live) err(w + ": vuoto (dovrebbe essere stato liberato)");
                auto& v = seg_chunks[start]; std::sort(v.begin(), v.end());
                for (size_t i = 1; i < v.size(); i++) if (v[i].first < v[i-1].first + v[i-1].second) err(w + ": chunk sovrapposti");
            }
            u64 files = 0; for (auto& [ino, in] : inodes) if (in.leaf_type == HFS_LEAF_PACKED) files++;
            if (files || !chunks.empty()) printf("PACKED: %llu file, %zu chunk, %zu segmenti, %zu dizionari\n", (unsigned long long)files, chunks.size(), segs.size(), dicts.size());
            if (!seqs.empty()) printf("sequenze condivise: %zu\n", seqs.size());
        }
        // raggiungibilita' delle directory
        for (auto& [ino, in] : inodes) {
            if ((in.mode & S_IFMT) != S_IFDIR) continue;
            // cartella cancellata e non ancora eliminata: non ha genitore per costruzione, ma deve essere vuota
            if (in.nlink == 0 && !parents.count(ino)) {
                for (auto& d : dents) if (d.dir == ino) { err("directory " + std::to_string(ino) + " cancellata ma non vuota"); break; }
                continue;
            }
            u64 cur = ino; int depth = 0;
            while (cur != HFS_ROOT_INO && depth++ < 100000) { auto p = parents.find(cur); if (p == parents.end()) { err("directory " + std::to_string(ino) + " non raggiungibile dalla radice"); break; } cur = p->second; }
            if (depth >= 100000) err("ciclo nelle directory");
        }
        printf("%sinode: %zu, voci di directory: %zu\n", ctx.c_str(), inodes.size(), dents.size());
    }

    void run() {
        const auto& sb = r.sb();
        if (sb.used_blocks > sb.total_blocks) err("used_blocks > total_blocks");
        if (sb.total_blocks > r.image().size_blocks()) err("il volume dichiara piu' blocchi del supporto");
        std::vector<hfs_snap_entry> snaps;
        try { snaps = r.snapshots(); } catch (Error& e) { err(e.what()); }
        if (!snaps.empty() && !(sb.feat_incompat & HFS_INCOMPAT_SNAPSHOT)) err("snapshot senza il bit di feature");
        check_tree();
        for (auto& [b, k] : blockuse) all_blocks.insert(b);
        hfs_super_block live = sb;
        u64 live_root = sb.root_blocknr, live_gen = sb.root_gen;
        for (auto& e : snaps) {
            ctx = "snapshot " + std::to_string(e.id) + " (" + (const char*)e.name + "): ";
            r.use_snapshot(e);
            if (e.root_gen > live.gen) err("generazione nel futuro");
            check_tree();
            for (auto& [b, k] : blockuse) all_blocks.insert(b);
        }
        hfs_snap_entry back{}; back.root_blocknr = live_root; back.root_gen = live_gen;
        r.use_snapshot(back);
        ctx.clear();
        if (live.snap_table) {
            for (u64 tb : {HFS_BREF_BLK(live.snap_table), HFS_BREF_MIRROR(live.snap_table)}) {
                if (!tb) continue;
                if (all_blocks.count(tb)) err("la tabella degli snapshot occupa un blocco dell'albero");
                all_blocks.insert(tb);
            }
            if (HFS_BREF_MIRROR(live.snap_table)) {
                Bytes x(HFS_BLOCK_SIZE), y(HFS_BLOCK_SIZE);
                r.image().read_block(HFS_BREF_BLK(live.snap_table), x.data()); r.image().read_block(HFS_BREF_MIRROR(live.snap_table), y.data());
                if (x != y) err("le due copie della tabella degli snapshot sono diverse");
            }
        }
        referenced = all_blocks.size() + HFS_FIRST_DATA_BLOCK;
        if (referenced != live.used_blocks) err("blocchi referenziati " + std::to_string(referenced) + " diversi da used_blocks " + std::to_string(live.used_blocks));
        if (!snaps.empty()) printf("snapshot: %zu, blocchi referenziati dall'insieme degli alberi: %llu\n", snaps.size(), (unsigned long long)referenced);
    }

};

static int cmd_fsck(std::vector<std::string> a) {
    if (a.size() != 1) { fprintf(stderr, "uso: fsck.hyperfs <immagine|dispositivo>\n"); return 2; }
    Image img(a[0]);
    Reader r(img);
    Fsck f(r);
    f.run();
    printf("%s: %llu errori, %llu avvisi\n", f.errors ? "FALLITO" : "pulito", (unsigned long long)f.errors, (unsigned long long)f.warnings);
    return f.errors ? 4 : 0;
}

// ------------------------------------------------------------------ rollback (offline)
// Riporta il volume allo stato di uno snapshot: basta puntare il superblocco alla sua radice (lo stato su disco e' intatto,
// COW); gli snapshot restano. Prima si controlla tutto in memoria con la nuova radice; se non e' pulito non si scrive nulla.
static int cmd_rollback(std::vector<std::string> a) {
    if (a.size() != 2) { fprintf(stderr, "uso: hyperfs-rollback <immagine|dispositivo> <id|nome>   (il volume NON deve essere montato)\n"); return 2; }
    Image img(a[0], true);
    Reader r(img);
    hfs_super_block cur = r.sb();
    hfs_snap_entry pick{}; bool found = false;
    for (auto& e : r.snapshots()) if (a[1] == std::to_string(e.id) || a[1] == (const char*)e.name) { pick = e; found = true; }
    if (!found) throw Error("snapshot inesistente: " + a[1]);
    r.use_snapshot(pick);
    Fsck f(r);
    f.quiet = true;
    f.run();           // con la radice dello snapshot: stesso insieme di alberi, ma used_blocks va ricalcolato
    u64 refs = f.referenced;
    if (f.errors > (cur.used_blocks == refs ? 0u : 1u)) { fprintf(stderr, "il volume non e' pulito con quella radice: nessuna modifica\n"); return 4; }
    cur.root_blocknr = pick.root_blocknr;
    cur.gen += 1;
    cur.root_gen = cur.gen;
    cur.used_blocks = refs;
    u8 blk[HFS_BLOCK_SIZE] = {};
    std::memcpy(blk, &cur, sizeof cur);
    u32 cs = crc32c(~0u, {blk + 4, HFS_BLOCK_SIZE - 4});
    std::memcpy(blk, &cs, 4);
    img.write_block(cur.gen & 1, blk);
    img.sync();
    printf("volume riportato allo snapshot %u '%s' (radice %llu); nuova generazione %llu\n", pick.id, (const char*)pick.name,
           (unsigned long long)HFS_BREF_BLK(pick.root_blocknr), (unsigned long long)cur.gen);
    return 0;
}

// ------------------------------------------------------------------ dump
static int cmd_dump(std::vector<std::string> a) {
    bool items = false; std::vector<std::string> pos;
    for (auto& s : a) { if (s == "--items") items = true; else pos.push_back(s); }
    if (pos.size() != 1) { fprintf(stderr, "uso: hyperfs-dump [--items] <immagine|dispositivo>\n"); return 2; }
    Image img(pos[0]);
    Reader r(img);
    const auto& s = r.sb();
    char uuid[40];
    snprintf(uuid, sizeof uuid, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             s.uuid[0], s.uuid[1], s.uuid[2], s.uuid[3], s.uuid[4], s.uuid[5], s.uuid[6], s.uuid[7],
             s.uuid[8], s.uuid[9], s.uuid[10], s.uuid[11], s.uuid[12], s.uuid[13], s.uuid[14], s.uuid[15]);
    printf("HyperFS versione %u, blocco %u, uuid %s, etichetta '%.32s'\n", s.version, s.block_size, uuid, (const char*)s.label);
    printf("generazione %llu, radice blocco %llu, blocchi totali %llu, usati %llu, prossimo ino %llu\n",
           (unsigned long long)s.gen, (unsigned long long)HFS_BREF_BLK(s.root_blocknr), (unsigned long long)s.total_blocks,
           (unsigned long long)s.used_blocks, (unsigned long long)s.next_ino);
    if (s.feat_incompat & HFS_INCOMPAT_DUPMETA) printf("metadati doppi: ogni nodo del B-tree ha una copia (radice: copia nel blocco %llu)\n", (unsigned long long)HFS_BREF_MIRROR(s.root_blocknr));
    try {
        for (auto& e : r.snapshots())
            printf("snapshot %u '%s': radice %llu, generazione %llu\n", e.id, (const char*)e.name, (unsigned long long)HFS_BREF_BLK(e.root_blocknr), (unsigned long long)e.root_gen);
    } catch (Error& e) { printf("tabella degli snapshot non valida: %s\n", e.what()); }
    if (!items) return 0;
    r.scan(Key{}, [&](const Key& k, std::span<const u8> d) {
        printf("(%llu, %u, %llu) len=%zu", (unsigned long long)k.objectid, k.type, (unsigned long long)k.offset, d.size());
        if (k.type == HFS_DIR_ENTRY_ITEM && d.size() >= sizeof(hfs_dir_entry)) {
            for (auto& e : parse_dirents(k, d)) printf("  DIR_ENTRY -> ino %llu '%s'", (unsigned long long)e.ino, e.name.c_str());
        } else if (k.type == HFS_INODE_ITEM && d.size() == sizeof(hfs_inode_item)) {
            hfs_inode_item in; std::memcpy(&in, d.data(), sizeof in);
            printf("  INODE mode=%o size=%llu nlink=%u", in.mode, (unsigned long long)in.size, in.nlink);
        } else if (k.type == HFS_XATTR_ITEM && d.size() >= sizeof(hfs_xattr_entry)) {
            for (auto& x : parse_xattrs(d)) printf("  XATTR %s (%zu byte)", x.name.c_str(), x.value.size());
        } else if (k.type == HFS_CHUNK_ITEM && d.size() == sizeof(hfs_chunk_item)) {
            hfs_chunk_item c; std::memcpy(&c, d.data(), sizeof c);
            printf("  CHUNK raw=%u comp=%u codec=%u dict=%u refs=%u seg=%llu+%u", c.raw_len, c.comp_len, c.codec, c.dict_id, c.refs, (unsigned long long)c.seg_start, c.seg_off);
        } else if (k.type == HFS_DICT_ITEM && d.size() == sizeof(hfs_dict_item)) {
            hfs_dict_item x; std::memcpy(&x, d.data(), sizeof x);
            printf("  DICT size=%u refs=%u zdict=%u blocchi=%u+%llu etichetta='%.24s'", x.size, x.refs, x.zdict_id, x.nblocks, (unsigned long long)x.start, (const char*)x.label);
        } else if (k.type == HFS_SEGMENT_ITEM && d.size() == sizeof(hfs_segment_item)) {
            hfs_segment_item g; std::memcpy(&g, d.data(), sizeof g);
            printf("  SEGMENT nblocks=%u live=%u used=%u", g.nblocks, g.live, g.used);
        } else if (k.type == HFS_QUOTA_ITEM && d.size() == sizeof(hfs_quota_item)) {
            hfs_quota_item q; std::memcpy(&q, d.data(), sizeof q);
            printf("  QUOTA %s %u blocchi %llu/%llu inode %llu/%llu", (k.offset >> 32) ? "gruppo" : "utente", (unsigned)k.offset, (unsigned long long)q.blk_soft, (unsigned long long)q.blk_hard, (unsigned long long)q.ino_soft, (unsigned long long)q.ino_hard);
        } else if (k.type == HFS_SEQ_ITEM && d.size() >= sizeof(hfs_seq_item)) {
            hfs_seq_item h; std::memcpy(&h, d.data(), sizeof h);
            printf("  SEQ refs=%u figli=%u len=%llu profondita'=%u", h.refs, h.nrefs, (unsigned long long)h.len, h.depth);
            if (h.enc) printf(" codec=%u riga=%u fine_riga=%u", h.enc, h.width, h.eol);
        } else if (k.type == HFS_STAGE_ITEM && d.size() >= 16) {
            hfs_packed_extent pe; std::memcpy(&pe, d.data(), sizeof pe);
            printf("  STAGE (archiviazione a campate) len=%llu chunk=%u", (unsigned long long)pe.len, pe.nrefs);
        } else if (k.type == HFS_FILE_EXTENT_ITEM && d.size() >= 16 && d[0] == HFS_EXT_PACKED) {
            hfs_packed_extent pe; std::memcpy(&pe, d.data(), sizeof pe);
            printf("  EXTENT packed len=%llu chunk=%u", (unsigned long long)pe.len, pe.nrefs);
        } else if (k.type == HFS_FILE_EXTENT_ITEM && d.size() >= sizeof(hfs_file_extent)) {
            hfs_file_extent fe; std::memcpy(&fe, d.data(), sizeof fe);
            printf("  EXTENT %s len=%llu phys=%llu nblk=%llu", fe.kind == HFS_EXT_INLINE ? "inline" : "plain",
                   (unsigned long long)fe.len, (unsigned long long)fe.phys_block, (unsigned long long)fe.nblocks);
        }
        printf("\n");
        return true;
    });
    return 0;
}

int main(int argc, char** argv) {
    try {
        std::string prog = fs::path(argv[0]).filename().string();
        std::vector<std::string> args(argv + 1, argv + argc);
        std::string cmd;
        if (prog == "mkfs.hyperfs") cmd = "mkfs";
        else if (prog == "fsck.hyperfs") cmd = "fsck";
        else if (prog == "hyperfs-import") cmd = "import";
        else if (prog == "hyperfs-export") cmd = "export";
        else if (prog == "hyperfs-dump") cmd = "dump";
        else if (prog == "hyperfs-rollback") cmd = "rollback";
        else {
            if (args.empty()) { fprintf(stderr, "uso: hyperfs {mkfs|import|export|fsck|dump} ...\n"); return 2; }
            cmd = args[0]; args.erase(args.begin());
        }
        if (cmd == "mkfs") return cmd_mkfs(args);
        if (cmd == "import") return cmd_import(args);
        if (cmd == "export") return cmd_export(args);
        if (cmd == "fsck") return cmd_fsck(args);
        if (cmd == "rollback") return cmd_rollback(args);
        if (cmd == "dump") return cmd_dump(args);
        fprintf(stderr, "comando sconosciuto: %s\n", cmd.c_str());
        return 2;
    } catch (const std::exception& e) {
        fprintf(stderr, "errore: %s\n", e.what());
        return 1;
    }
}

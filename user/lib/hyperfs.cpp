#include "hyperfs.hpp"
#include <memory>
#include "hfs_mp3.h"
#include <cstdio>
#include <sys/sysmacros.h>
#include <zstd.h>
#include <blake3.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace hfs {

// ---------------------------------------------------------------- crc32c / hash
static const std::array<u32, 256>& crc_table() {
    static const auto t = [] {
        std::array<u32, 256> a{};
        for (u32 i = 0; i < 256; i++) {
            u32 c = i;
            for (int j = 0; j < 8; j++) c = (c >> 1) ^ (0x82F63B78u & (0u - (c & 1)));
            a[i] = c;
        }
        return a;
    }();
    return t;
}

u32 crc32c(u32 seed, std::span<const u8> data) {
    const auto& t = crc_table();
    u32 c = seed;
    for (u8 b : data) c = t[(c ^ b) & 0xff] ^ (c >> 8);
    return c;
}

u64 name_hash(std::string_view name) {   // FNV-1a 64 bit, ridotto a 62 bit (cookie di readdir = loff_t)
    u64 h = 0xcbf29ce484222325ULL;
    for (unsigned char c : name) { h ^= c; h *= 0x100000001b3ULL; }
    return h & HFS_NAME_HASH_MASK;
}

u64 now_ns() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return u64(ts.tv_sec) * 1000000000ULL + u64(ts.tv_nsec);
}

static std::string errstr(const std::string& what) { return what + ": " + std::strerror(errno); }

// ---------------------------------------------------------------- Image
Image::Image(const std::string& path, bool writable) {
    fd_ = ::open(path.c_str(), writable ? O_RDWR : O_RDONLY);
    if (fd_ < 0) throw Error(errstr("open " + path));
    struct stat st{};
    if (fstat(fd_, &st) < 0) throw Error(errstr("fstat"));
    if (S_ISBLK(st.st_mode)) {
        u64 bytes = 0;
        if (ioctl(fd_, BLKGETSIZE64, &bytes) < 0) throw Error(errstr("BLKGETSIZE64"));
        size_blocks_ = bytes / HFS_BLOCK_SIZE;
    } else {
        size_blocks_ = u64(st.st_size) / HFS_BLOCK_SIZE;
    }
}
hfs_device_profile Image::device_profile() const {
    hfs_device_profile p{};
    struct stat st{};
    if (fstat(fd_, &st) < 0 || !S_ISBLK(st.st_mode)) return p;
    unsigned int v = 0;
    unsigned short rot = 0;
    if (ioctl(fd_, BLKIOMIN, &v) == 0) p.min_io_size = v;
    if (ioctl(fd_, BLKIOOPT, &v) == 0) p.optimal_io_size = v;
    if (ioctl(fd_, BLKPBSZGET, &v) == 0) p.physical_block_size = v;
    if (ioctl(fd_, BLKROTATIONAL, &rot) == 0) p.rotational = rot;
    // la granularita' di discard non ha un ioctl: si legge da sysfs (le partizioni usano la coda del disco)
    std::string dev = "/sys/dev/block/" + std::to_string(major(st.st_rdev)) + ":" + std::to_string(minor(st.st_rdev));
    for (const char* q : {"/queue/discard_granularity", "/../queue/discard_granularity"}) {
        if (FILE* f = fopen((dev + q).c_str(), "r")) {
            unsigned long long g = 0;
            if (fscanf(f, "%llu", &g) == 1) p.discard_granularity = u32(g);
            fclose(f);
            break;
        }
    }
    return p;
}
Image::~Image() { if (fd_ >= 0) ::close(fd_); }

void Image::read_bytes(u64 off, void* buf, size_t len) const {
    auto* p = static_cast<u8*>(buf);
    while (len) {
        ssize_t r = ::pread(fd_, p, len, off_t(off));
        if (r < 0) { if (errno == EINTR) continue; throw Error(errstr("pread")); }
        if (r == 0) throw Error("lettura oltre la fine dell'immagine");
        p += r; off += u64(r); len -= size_t(r);
    }
}
void Image::write_bytes(u64 off, const void* buf, size_t len) {
    auto* p = static_cast<const u8*>(buf);
    while (len) {
        ssize_t r = ::pwrite(fd_, p, len, off_t(off));
        if (r < 0) { if (errno == EINTR) continue; throw Error(errstr("pwrite")); }
        p += r; off += u64(r); len -= size_t(r);
    }
}
void Image::read_block(u64 b, void* buf) const { read_bytes(b * HFS_BLOCK_SIZE, buf, HFS_BLOCK_SIZE); }
void Image::write_block(u64 b, const void* buf) { write_bytes(b * HFS_BLOCK_SIZE, buf, HFS_BLOCK_SIZE); }
void Image::sync() { if (::fsync(fd_) < 0) throw Error(errstr("fsync")); }
void Image::truncate_blocks(u64 n) {
    struct stat st{};
    if (fstat(fd_, &st) < 0) throw Error(errstr("fstat"));
    if (S_ISBLK(st.st_mode)) {
        if (n > size_blocks_) throw Error("il dispositivo e' troppo piccolo");
        return;
    }
    if (ftruncate(fd_, off_t(n * HFS_BLOCK_SIZE)) < 0) throw Error(errstr("ftruncate"));
    size_blocks_ = n;
}

// ---------------------------------------------------------------- Reader
static bool sb_valid(const hfs_super_block& s, const u8* raw) {
    if (s.magic != HFS_SB_MAGIC) return false;
    if (s.csum != crc32c(~0u, {raw + 4, HFS_BLOCK_SIZE - 4})) return false;
    return s.version == HFS_FORMAT_VERSION && s.block_size == HFS_BLOCK_SIZE;
}

Reader::Reader(Image& img) : img_(img) {
    bool found = false;
    for (u64 i = 0; i < HFS_SB_COPIES && i < img.size_blocks(); i++) {
        u8 raw[HFS_BLOCK_SIZE];
        img.read_block(i, raw);
        hfs_super_block s;
        std::memcpy(&s, raw, sizeof s);
        if (!sb_valid(s, raw)) continue;
        if (!found || s.gen > sb_.gen) { sb_ = s; found = true; }
    }
    if (!found) throw Error("nessun superblocco HyperFS valido");
    if (sb_.feat_incompat & ~HFS_INCOMPAT_SUPP) throw Error("feature incompat sconosciute");
}

std::vector<hfs_snap_entry> Reader::snapshots() const {
    std::vector<hfs_snap_entry> v;
    if (!sb_.snap_table) { if (sb_.snap_count) throw Error("snap_count senza tabella"); return v; }
    const u64 tb = HFS_BREF_BLK(sb_.snap_table), tm = HFS_BREF_MIRROR(sb_.snap_table);
    if (tb < HFS_FIRST_DATA_BLOCK || tb >= sb_.total_blocks || tm >= sb_.total_blocks) throw Error("tabella degli snapshot fuori dal volume");
    Bytes b(HFS_BLOCK_SIZE);
    img_.read_block(tb, b.data());
    if (tm) {                                   // primario rovinato: si legge la copia
        hfs_snap_table p; std::memcpy(&p, b.data(), sizeof p);
        if (p.magic != HFS_SNAP_MAGIC || p.csum != crc32c(~0u, {b.data() + 4, HFS_BLOCK_SIZE - 4})) img_.read_block(tm, b.data());
    }
    hfs_snap_table t;
    std::memcpy(&t, b.data(), sizeof t);
    if (t.magic != HFS_SNAP_MAGIC) throw Error("tabella degli snapshot: magic errato");
    if (t.csum != crc32c(~0u, {b.data() + 4, HFS_BLOCK_SIZE - 4})) throw Error("tabella degli snapshot: checksum errato");
    if (t.count > HFS_SNAP_MAX || t.count != sb_.snap_count) throw Error("tabella degli snapshot: numero di voci errato");
    for (u32 i = 0; i < t.count; i++) {
        if (HFS_BREF_BLK(t.e[i].root_blocknr) < HFS_FIRST_DATA_BLOCK || HFS_BREF_BLK(t.e[i].root_blocknr) >= sb_.total_blocks || t.e[i].name[HFS_SNAP_NAME - 1] || !t.e[i].id || t.e[i].id >= t.next_id)
            throw Error("tabella degli snapshot: voce " + std::to_string(i) + " non valida");
        for (u32 j = 0; j < i; j++) if (t.e[j].id == t.e[i].id) throw Error("tabella degli snapshot: id duplicato");
        v.push_back(t.e[i]);
    }
    return v;
}

Bytes Reader::read_node(u64 bref) const {
    const u64 primary = HFS_BREF_BLK(bref), mirror = HFS_BREF_MIRROR(bref);
    if (!mirror) return read_node_copy(primary, primary);
    try { return read_node_copy(primary, primary); }
    catch (const Error&) { return read_node_copy(mirror, primary); }
}

Bytes Reader::read_node_copy(u64 blocknr, u64 primary) const {
    if (blocknr < HFS_FIRST_DATA_BLOCK || blocknr >= sb_.total_blocks)
        throw Error("puntatore a nodo fuori dal volume: " + std::to_string(blocknr));
    Bytes b(HFS_BLOCK_SIZE);
    img_.read_block(blocknr, b.data());
    hfs_node_header h;
    std::memcpy(&h, b.data(), sizeof h);
    if (h.magic != HFS_NODE_MAGIC) throw Error("nodo " + std::to_string(blocknr) + ": magic errato");
    if (h.csum != crc32c(~0u, {b.data() + 4, HFS_BLOCK_SIZE - 4}))
        throw Error("nodo " + std::to_string(blocknr) + ": checksum errato");
    if (h.blocknr != primary) throw Error("nodo " + std::to_string(blocknr) + ": blocknr errato");
    return b;
}

static hfs_node_header hdr_of(const Bytes& b) { hfs_node_header h; std::memcpy(&h, b.data(), sizeof h); return h; }
static hfs_node_ptr ptr_at(const Bytes& b, u32 i) {
    hfs_node_ptr p; std::memcpy(&p, b.data() + sizeof(hfs_node_header) + i * sizeof p, sizeof p); return p;
}
static hfs_leaf_item item_at(const Bytes& b, u32 i) {
    hfs_leaf_item it; std::memcpy(&it, b.data() + sizeof(hfs_node_header) + i * sizeof it, sizeof it); return it;
}

void Reader::scan_node(u64 blocknr, int expect_level, const Key& lo,
                       const std::function<bool(const Key&, std::span<const u8>)>& cb, bool& go) const {
    Bytes b = read_node(blocknr);
    auto h = hdr_of(b);
    if (h.level != expect_level) throw Error("livello inatteso nel nodo " + std::to_string(blocknr));
    u32 n = h.nritems;
    if (h.level == 0) {
        if (sizeof(h) + u64(n) * sizeof(hfs_leaf_item) > HFS_BLOCK_SIZE) throw Error("foglia corrotta");
        for (u32 i = 0; i < n && go; i++) {
            auto it = item_at(b, i);
            Key k = from_disk(it.key);
            if (k < lo) continue;
            if (u64(it.data_off) + it.data_size > HFS_BLOCK_SIZE) throw Error("elemento fuori dalla foglia");
            if (!cb(k, {b.data() + it.data_off, it.data_size})) go = false;
        }
        return;
    }
    if (sizeof(h) + u64(n) * sizeof(hfs_node_ptr) > HFS_BLOCK_SIZE) throw Error("nodo corrotto");
    for (u32 i = 0; i < n && go; i++) {
        // il figlio i copre [key_i, key_{i+1}): se key_{i+1} <= lo non contiene nulla di utile
        if (i + 1 < n && from_disk(ptr_at(b, i + 1).key) <= lo) continue;
        auto p = ptr_at(b, i);
        scan_node(p.blocknr, h.level - 1, lo, cb, go);
    }
}

void Reader::scan(const Key& lo, const std::function<bool(const Key&, std::span<const u8>)>& cb) const {
    Bytes root = read_node(sb_.root_blocknr);
    bool go = true;
    scan_node(sb_.root_blocknr, hdr_of(root).level, lo, cb, go);
}

void Reader::scan_range(u64 objectid, u8 type, u64 min_off,
                        const std::function<bool(const Key&, std::span<const u8>)>& cb) const {
    scan(Key{objectid, type, min_off}, [&](const Key& k, std::span<const u8> d) {
        if (k.objectid != objectid || k.type != type) return false;
        return cb(k, d);
    });
}

std::optional<Bytes> Reader::get(const Key& key) const {
    std::optional<Bytes> out;
    scan(key, [&](const Key& k, std::span<const u8> d) {
        if (k == key) out = Bytes(d.begin(), d.end());
        return false;
    });
    return out;
}

std::optional<hfs_inode_item> Reader::inode(u64 ino) const {
    auto d = get(Key{ino, HFS_INODE_ITEM, 0});
    if (!d) return std::nullopt;
    if (d->size() != sizeof(hfs_inode_item)) throw Error("inode " + std::to_string(ino) + ": dimensione elemento errata");
    hfs_inode_item in; std::memcpy(&in, d->data(), sizeof in);
    return in;
}

std::vector<Reader::DirEnt> parse_dirents(const Key& k, std::span<const u8> d) {
    std::vector<Reader::DirEnt> out;
    size_t pos = 0;
    while (pos < d.size()) {
        if (d.size() - pos < sizeof(hfs_dir_entry)) throw Error("voce di directory troncata");
        hfs_dir_entry de; std::memcpy(&de, d.data() + pos, sizeof de);
        if (de.name_len == 0 || pos + sizeof de + de.name_len > d.size()) throw Error("voce di directory: lunghezza nome errata");
        out.push_back({de.ino, de.ftype, std::string(reinterpret_cast<const char*>(d.data() + pos + sizeof de), de.name_len), k.offset});
        pos += sizeof de + de.name_len;
    }
    if (out.empty()) throw Error("elemento di directory vuoto");
    return out;
}

std::vector<Reader::DirEnt> Reader::readdir(u64 dir) const {
    std::vector<DirEnt> out;
    scan_range(dir, HFS_DIR_ENTRY_ITEM, 0, [&](const Key& k, std::span<const u8> d) {
        for (auto& e : parse_dirents(k, d)) out.push_back(std::move(e));
        return true;
    });
    return out;
}

std::optional<Reader::DirEnt> Reader::lookup(u64 dir, std::string_view name) const {
    Key k{dir, HFS_DIR_ENTRY_ITEM, name_hash(name)};
    auto d = get(k);
    if (!d) return std::nullopt;
    for (auto& e : parse_dirents(k, *d)) if (e.name == name) return e;
    return std::nullopt;
}

std::vector<Reader::Xattr> parse_xattrs(std::span<const u8> d) {
    std::vector<Reader::Xattr> out;
    size_t pos = 0;
    while (pos < d.size()) {
        if (d.size() - pos < sizeof(hfs_xattr_entry)) throw Error("xattr troncato");
        hfs_xattr_entry e; std::memcpy(&e, d.data() + pos, sizeof e);
        if (e.name_len == 0 || pos + sizeof e + e.name_len + e.value_len > d.size()) throw Error("xattr: lunghezze errate");
        const char* p = reinterpret_cast<const char*>(d.data() + pos + sizeof e);
        out.push_back({std::string(p, e.name_len), std::string(p + e.name_len, e.value_len)});
        pos += sizeof e + e.name_len + e.value_len;
    }
    if (out.empty()) throw Error("elemento xattr vuoto");
    return out;
}

std::vector<Reader::Xattr> Reader::xattrs(u64 ino) const {
    std::vector<Xattr> out;
    scan_range(ino, HFS_XATTR_ITEM, 0, [&](const Key&, std::span<const u8> d) {
        for (auto& x : parse_xattrs(d)) out.push_back(std::move(x));
        return true;
    });
    return out;
}

Bytes Reader::read_file(u64 ino, const hfs_inode_item& in, bool verify) const {
    Bytes out(in.size, 0);
    auto item = [&](const Key& k, std::span<const u8> d) {
        if (d.empty()) throw Error("estensione vuota");
        hfs_file_extent fe{};
        if (d[0] == HFS_EXT_PACKED) fe.kind = HFS_EXT_PACKED;
        else {
            if (d.size() < sizeof(hfs_file_extent)) throw Error("estensione troncata");
            std::memcpy(&fe, d.data(), sizeof fe);
        }
        if (fe.kind == HFS_EXT_INLINE) {
            if (k.offset + fe.len > in.size) throw Error("estensione oltre la fine del file");
            if (d.size() != sizeof fe + fe.len) throw Error("estensione inline: lunghezza errata");
            std::memcpy(out.data() + k.offset, d.data() + sizeof fe, fe.len);
        } else if (fe.kind == HFS_EXT_PLAIN) {
            if (fe.phys_block + fe.nblocks > sb_.total_blocks || fe.nblocks * HFS_BLOCK_SIZE != fe.len ||
                k.offset >= in.size)
                throw Error("estensione PLAIN incoerente");
            std::optional<Bytes> cs;
            if (verify) {
                cs = get(Key{ino, HFS_CSUM_ITEM, k.offset});
                if (!cs || cs->size() != fe.nblocks * 4) throw Error("CSUM mancante per l'estensione");
            }
            Bytes blk(HFS_BLOCK_SIZE);
            for (u64 i = 0; i < fe.nblocks; i++) {
                img_.read_block(fe.phys_block + i, blk.data());
                if (verify) {
                    u32 want; std::memcpy(&want, cs->data() + i * 4, 4);
                    if (want != crc32c(~0u, blk))
                        throw Error("checksum dati errato: ino " + std::to_string(ino) + " blocco " +
                                    std::to_string(fe.phys_block + i));
                }
                u64 pos = k.offset + i * HFS_BLOCK_SIZE;
                if (pos >= in.size) break;
                std::memcpy(out.data() + pos, blk.data(), std::min<u64>(HFS_BLOCK_SIZE, in.size - pos));
            }
        } else if (fe.kind == HFS_EXT_PREALLOC) {
            if (fe.phys_block + fe.nblocks > sb_.total_blocks || fe.nblocks * HFS_BLOCK_SIZE != fe.len)
                throw Error("estensione PREALLOC incoerente");   // si legge come zeri
        } else if (fe.kind == HFS_EXT_PACKED) {
            hfs_packed_extent pe; std::memcpy(&pe, d.data(), sizeof pe);
            if (d.size() < sizeof pe || d.size() != sizeof pe + u64(pe.nrefs) * sizeof(hfs_packed_ref)) throw Error("estensione PACKED: lunghezza errata");
            u64 pos = k.offset;
            std::function<void(const hfs_packed_ref&, unsigned)> put = [&](const hfs_packed_ref& r, unsigned depth) {
                u32 len = r.len & ~HFS_SEQ_FLAG;
                if (pos + len > in.size) throw Error("chunk oltre la fine del file");
                if (r.len & HFS_SEQ_FLAG) {
                    if (depth > HFS_SEQ_MAX_DEPTH) throw Error("sequenze annidate oltre il limite");
                    auto sd = get(Key{HFS_CHUNK_OBJ, HFS_SEQ_ITEM, r.id});
                    if (!sd || sd->size() < sizeof(hfs_seq_item)) throw Error("sequenza " + std::to_string(r.id) + " mancante");
                    hfs_seq_item h; std::memcpy(&h, sd->data(), sizeof h);
                    if (h.nrefs < (h.enc ? 1u : 2u) || sd->size() != sizeof h + u64(h.nrefs) * sizeof(hfs_packed_ref) || h.len != len) throw Error("sequenza " + std::to_string(r.id) + " incoerente");
                    u64 start = pos;
                    if (h.enc) {                        // contenuto decodificato dei figli, poi ricodifica
                        if (h.enc != HFS_ENC_MP3 && (h.enc == HFS_ENC_HEX ? !hfs_hex_valid(h.width, h.eol) : h.enc != HFS_ENC_BASE64 || !hfs_b64_valid(h.width, h.eol))) throw Error("sequenza " + std::to_string(r.id) + ": codec sconosciuto");
                        Bytes dec;
                        for (u32 j = 0; j < h.nrefs; j++) {
                            hfs_packed_ref c; std::memcpy(&c, sd->data() + sizeof h + j * sizeof c, sizeof c);
                            Bytes raw = read_chunk(c.id);
                            if (raw.size() != c.len || dec.size() + raw.size() > HFS_ENC_MAX_DECODED) throw Error("sequenza " + std::to_string(r.id) + ": figlio errato");
                            dec.insert(dec.end(), raw.begin(), raw.end());
                        }
                        if (h.enc == HFS_ENC_MP3) {
                            const Bytes* model = h.width ? &read_dict(h.width) : nullptr;
                            if (h.eol || (model && model->size() != HM3_MODEL_SIZE)) throw Error("sequenza " + std::to_string(r.id) + ": modello errato");
                            auto ws = std::make_unique<hm3_ws>();
                            if (hm3_decode(ws.get(), model ? model->data() : nullptr, dec.data(), (u32)dec.size(), out.data() + pos, len))
                                throw Error("sequenza " + std::to_string(r.id) + ": blocco MP3 non ricostruibile");
                            pos += len;
                            return;
                        }
                        if ((h.enc == HFS_ENC_HEX ? hfs_hex_len(dec.size(), h.width, h.eol) : hfs_b64_len(dec.size(), h.width, h.eol)) != len) throw Error("sequenza " + std::to_string(r.id) + ": lunghezza codificata errata");
                        if (h.enc == HFS_ENC_HEX) hfs_hex_encode(dec.data(), dec.size(), h.width, h.eol, out.data() + pos);
                        else hfs_b64_encode(dec.data(), dec.size(), h.width, h.eol, out.data() + pos);
                        pos += len;
                        return;
                    }
                    for (u32 j = 0; j < h.nrefs; j++) {
                        hfs_packed_ref c; std::memcpy(&c, sd->data() + sizeof h + j * sizeof c, sizeof c);
                        put(c, depth + 1);
                    }
                    if (pos != start + len) throw Error("sequenza " + std::to_string(r.id) + ": lunghezza dei figli errata");
                    return;
                }
                Bytes raw = read_chunk(r.id);
                if (raw.size() != len) throw Error("chunk: lunghezza diversa dal riferimento");
                std::memcpy(out.data() + pos, raw.data(), len);
                pos += len;
            };
            for (u32 i = 0; i < pe.nrefs; i++) {
                hfs_packed_ref r; std::memcpy(&r, d.data() + sizeof pe + i * sizeof r, sizeof r);
                put(r, 1);
            }
        } else throw Error("tipo di estensione sconosciuto");
        return true;
    };
    if (in.flags & HFS_INO_OVERLAY) scan_range(ino, HFS_BASE_ITEM, 0, item);     // prima la base, poi le estensioni sopra
    scan_range(ino, HFS_FILE_EXTENT_ITEM, 0, item);
    return out;
}

std::array<u8, 32> blake3_32(std::span<const u8> data) {
    blake3_hasher h; blake3_hasher_init(&h);
    blake3_hasher_update(&h, data.data(), data.size());
    std::array<u8, 32> o; blake3_hasher_finalize(&h, o.data(), 32);
    return o;
}

Bytes Reader::read_chunk_stored(const hfs_chunk_item& ci) const {
    if (!ci.comp_len || ci.comp_len > HFS_MAX_CHUNK || ci.seg_off >= HFS_SEG_MAX_BLOCKS * HFS_BLOCK_SIZE) throw Error("chunk: posizione non valida");
    u64 byte0 = ci.seg_start * HFS_BLOCK_SIZE + ci.seg_off;
    if (ci.seg_start < HFS_FIRST_DATA_BLOCK || (byte0 + ci.comp_len + HFS_BLOCK_SIZE - 1) / HFS_BLOCK_SIZE > sb_.total_blocks) throw Error("chunk: fuori dal volume");
    Bytes st(ci.comp_len);
    img_.read_bytes(byte0, st.data(), st.size());
    if (crc32c(~0u, st) != ci.crc) throw Error("chunk: crc32c dei byte memorizzati errato (segmento " + std::to_string(ci.seg_start) + ")");
    return st;
}

const Bytes& Reader::read_dict(u32 id, hfs_dict_item* out) const {
    auto it = get(Key{HFS_CHUNK_OBJ, HFS_DICT_ITEM, id});
    if (!it || it->size() != sizeof(hfs_dict_item)) throw Error("dizionario " + std::to_string(id) + " mancante o malformato");
    hfs_dict_item di; std::memcpy(&di, it->data(), sizeof di);
    if (out) *out = di;
    auto c = dicts_.find(id);
    if (c != dicts_.end()) return c->second;
    if (!di.size || (di.size > HFS_MAX_DICT && di.size != HFS_MODEL_SIZE) || di.nblocks != (di.size + HFS_BLOCK_SIZE - 1) / HFS_BLOCK_SIZE ||
        di.start < HFS_FIRST_DATA_BLOCK || di.start + di.nblocks > sb_.total_blocks)
        throw Error("dizionario " + std::to_string(id) + ": posizione non valida");
    Bytes b(di.size);
    img_.read_bytes(di.start * HFS_BLOCK_SIZE, b.data(), b.size());
    if (crc32c(~0u, b) != di.crc) throw Error("dizionario " + std::to_string(id) + ": crc32c errato");
    uint32_t magic; std::memcpy(&magic, b.data(), 4);
    if (magic != (di.size == HFS_MODEL_SIZE ? HFS_MODEL_MAGIC : HFS_DICT_MAGIC)) throw Error("dizionario " + std::to_string(id) + ": magic errato");
    return dicts_.emplace(id, std::move(b)).first->second;
}

Bytes Reader::read_chunk(u64 id, hfs_chunk_item* out) const {
    auto it = get(Key{HFS_CHUNK_OBJ, HFS_CHUNK_ITEM, id});
    if (!it || it->size() != sizeof(hfs_chunk_item)) throw Error("chunk " + std::to_string(id) + " mancante o malformato");
    hfs_chunk_item ci; std::memcpy(&ci, it->data(), sizeof ci);
    if (out) *out = ci;
    if (!ci.raw_len || ci.raw_len > HFS_MAX_CHUNK || chunk_id(ci.hash) != id) throw Error("chunk " + std::to_string(id) + ": intestazione incoerente");
    Bytes st = read_chunk_stored(ci), raw(ci.raw_len);
    if (ci.codec == HFS_CODEC_RAW) {
        if (ci.dict_id) throw Error("chunk RAW con dizionario");
        if (st.size() != raw.size()) throw Error("chunk RAW: lunghezze diverse");
        raw = st;
    } else if (ci.codec == HFS_CODEC_ZSTD) {
        size_t n;
        if (ci.dict_id) {
            const Bytes& d = read_dict(ci.dict_id);
            ZSTD_DCtx* dc = ZSTD_createDCtx();
            n = ZSTD_decompress_usingDict(dc, raw.data(), raw.size(), st.data(), st.size(), d.data(), d.size());
            ZSTD_freeDCtx(dc);
        } else n = ZSTD_decompress(raw.data(), raw.size(), st.data(), st.size());
        if (ZSTD_isError(n) || n != raw.size()) throw Error("chunk " + std::to_string(id) + ": decompressione zstd fallita");
    } else throw Error("chunk: codifica sconosciuta");
    auto h = blake3_32(raw);
    if (std::memcmp(h.data(), ci.hash, 32)) throw Error("chunk " + std::to_string(id) + ": impronta BLAKE3 diversa dal contenuto");
    return raw;
}

// ---------------------------------------------------------------- Builder
Builder::Builder(Image& img, VolumeOptions opt) : img_(img), opt_(std::move(opt)) {
    FILE* f = fopen("/dev/urandom", "rb");
    if (!f || fread(uuid_, 1, 16, f) != 16) { if (f) fclose(f); throw Error("impossibile leggere /dev/urandom"); }
    fclose(f);
    uuid_[6] = (uuid_[6] & 0x0f) | 0x40; uuid_[8] = (uuid_[8] & 0x3f) | 0x80;
}

void Builder::put(const Key& k, Bytes data) {
    if (!items_.emplace(k, std::move(data)).second) throw Error("chiave duplicata");
}

u64 Builder::alloc_blocks(u64 n) { u64 b = next_block_; next_block_ += n; return b; }

void Builder::put_inode(u64 ino, const hfs_inode_item& in) {
    Bytes d(sizeof in); std::memcpy(d.data(), &in, sizeof in);
    auto k = Key{ino, HFS_INODE_ITEM, 0};
    items_[k] = std::move(d);
}

void Builder::add_dirent(u64 dir, std::string_view name, u64 ino, u8 ftype) {
    if (name.empty() || name.size() > HFS_MAX_NAME) throw Error("nome non valido: " + std::string(name));
    hfs_dir_entry de{}; de.ino = ino; de.ftype = ftype; de.name_len = u32(name.size());
    Bytes d(sizeof de + name.size());
    std::memcpy(d.data(), &de, sizeof de);
    std::memcpy(d.data() + sizeof de, name.data(), name.size());
    Key k{dir, HFS_DIR_ENTRY_ITEM, name_hash(name)};
    auto it = items_.find(k);
    if (it == items_.end()) { items_.emplace(k, std::move(d)); return; }
    if (it->second.size() + d.size() > HFS_MAX_ITEM_DATA) throw Error("troppe collisioni di hash in " + std::string(name));
    it->second.insert(it->second.end(), d.begin(), d.end());   // collisione: voce impacchettata
}

void Builder::add_xattr(u64 ino, std::string_view name, std::string_view value) {
    if (name.empty() || name.size() > 255) throw Error("nome xattr non valido");
    if (!name.rfind("system.posix_acl_", 0)) has_acl_ = true;
    hfs_xattr_entry e{}; e.name_len = u32(name.size()); e.value_len = u32(value.size());
    Bytes d(sizeof e + name.size() + value.size());
    std::memcpy(d.data(), &e, sizeof e);
    std::memcpy(d.data() + sizeof e, name.data(), name.size());
    if (!value.empty()) std::memcpy(d.data() + sizeof e + name.size(), value.data(), value.size());
    Key k{ino, HFS_XATTR_ITEM, name_hash(name)};
    auto it = items_.find(k);
    if (it == items_.end()) {
        if (d.size() > HFS_MAX_ITEM_DATA) throw Error("xattr troppo grande (v0: ~1 KiB): " + std::string(name));
        items_.emplace(k, std::move(d)); return;
    }
    if (it->second.size() + d.size() > HFS_MAX_ITEM_DATA) throw Error("troppe collisioni xattr");
    it->second.insert(it->second.end(), d.begin(), d.end());
}

void Builder::put_inline(u64 ino, std::span<const u8> data) {
    hfs_file_extent fe{}; fe.kind = HFS_EXT_INLINE; fe.len = data.size();
    Bytes d(sizeof fe + data.size());
    std::memcpy(d.data(), &fe, sizeof fe);
    if (!data.empty()) std::memcpy(d.data() + sizeof fe, data.data(), data.size());
    put(Key{ino, HFS_FILE_EXTENT_ITEM, 0}, std::move(d));
}

u64 Builder::write_file_data(u64 ino, u64 size, const std::function<size_t(u8*, size_t)>& read) {
    u64 done = 0, nbytes = 0;
    Bytes buf(u64(HFS_MAX_EXTENT_BLOCKS) * HFS_BLOCK_SIZE);
    while (done < size) {
        size_t want = size_t(std::min<u64>(buf.size(), size - done)), got = 0;
        while (got < want) {
            size_t r = read(buf.data() + got, want - got);
            if (r == 0) break;
            got += r;
        }
        if (got == 0) break;   // il file si e' accorciato durante la lettura
        // zero-fill dell'ultimo blocco
        u64 nblk = (got + HFS_BLOCK_SIZE - 1) / HFS_BLOCK_SIZE;
        std::fill(buf.begin() + long(got), buf.begin() + long(nblk * HFS_BLOCK_SIZE), u8(0));
        Bytes cs(nblk * 4);
        for (u64 i = 0; i < nblk; i++) {
            u32 c = crc32c(~0u, {buf.data() + i * HFS_BLOCK_SIZE, HFS_BLOCK_SIZE});
            std::memcpy(cs.data() + i * 4, &c, 4);
        }
        u64 phys = alloc_blocks(nblk);
        img_.write_bytes(phys * HFS_BLOCK_SIZE, buf.data(), nblk * HFS_BLOCK_SIZE);
        hfs_file_extent fe{}; fe.kind = HFS_EXT_PLAIN; fe.len = nblk * HFS_BLOCK_SIZE; fe.phys_block = phys; fe.nblocks = nblk;
        Bytes d(sizeof fe); std::memcpy(d.data(), &fe, sizeof fe);
        put(Key{ino, HFS_FILE_EXTENT_ITEM, done}, std::move(d));
        put(Key{ino, HFS_CSUM_ITEM, done}, std::move(cs));
        done += got; nbytes += nblk * HFS_BLOCK_SIZE;
        if (got < want) break;
    }
    return nbytes;
}

namespace {
struct NodeOut { Key first; u64 blocknr; };
}

void Builder::finish() {
    const u64 gen = opt_.gen;
    std::vector<NodeOut> level;

    // metadati doppi: le copie vanno in coda al volume, lontane dai primari. Serve sapere subito quanti nodi saranno.
    u64 mirror_base = 0, mirror_next = 0, total_dup = 0;
    if (opt_.dup_meta) {
        u64 leaves = 0, used = 0, cnt = 0;
        for (auto& [k, d] : items_) {
            u64 need = d.size() + sizeof(hfs_leaf_item);
            if (cnt && used + need > HFS_LEAF_MAX_PAYLOAD) { leaves++; used = 0; cnt = 0; }
            used += need; cnt++;
        }
        if (cnt) leaves++;
        u64 total_nodes = leaves, lv = leaves;
        while (lv > 1) { lv = (lv + HFS_NODE_MAX_PTRS - 1) / HFS_NODE_MAX_PTRS; total_nodes += lv; }
        total_dup = std::max<u64>(img_.size_blocks(), next_block_ + 2 * total_nodes + opt_.slack_blocks);
        if (img_.size_blocks() < total_dup) img_.truncate_blocks(total_dup);
        total_dup = img_.size_blocks();
        if (total_dup > 0xffffffffull) throw Error("con i metadati doppi il volume ha al massimo 2^32 blocchi");
        mirror_base = mirror_next = total_dup - total_nodes;
    }
    auto bref = [&](u64 blocknr) {
        if (!opt_.dup_meta) return blocknr;
        return HFS_BREF(blocknr, mirror_next - 1);       // la copia dell'ultimo nodo scritto
    };

    auto write_node = [&](Bytes& blk, u64 blocknr, u32 n, u8 lvl) {
        hfs_node_header h{};
        h.magic = HFS_NODE_MAGIC; h.blocknr = blocknr; h.gen = gen; h.nritems = n; h.level = lvl;
        std::memcpy(blk.data(), &h, sizeof h);
        u32 c = crc32c(~0u, {blk.data() + 4, HFS_BLOCK_SIZE - 4});
        std::memcpy(blk.data(), &c, 4);
        img_.write_block(blocknr, blk.data());
        if (opt_.dup_meta) { img_.write_block(mirror_next++, blk.data()); mirrors_++; }
    };

    // foglie
    {
        Bytes blk(HFS_BLOCK_SIZE, 0);
        u32 n = 0, tail = HFS_BLOCK_SIZE;
        Key first{};
        auto flush = [&] {
            if (!n) return;
            u64 bn = alloc_blocks(1);
            write_node(blk, bn, n, 0);
            level.push_back({first, bref(bn)});
            std::fill(blk.begin(), blk.end(), u8(0));
            n = 0; tail = HFS_BLOCK_SIZE;
        };
        for (auto& [k, d] : items_) {
            u64 hdrend = sizeof(hfs_node_header) + u64(n + 1) * sizeof(hfs_leaf_item);
            if (d.size() + sizeof(hfs_leaf_item) > HFS_LEAF_MAX_PAYLOAD) throw Error("elemento troppo grande per una foglia");
            if (hdrend + (HFS_BLOCK_SIZE - tail) + d.size() > HFS_BLOCK_SIZE) { flush(); }
            if (!n) first = k;
            tail -= u32(d.size());
            if (!d.empty()) std::memcpy(blk.data() + tail, d.data(), d.size());
            hfs_leaf_item it{}; it.key = to_disk(k); it.data_off = tail; it.data_size = u32(d.size());
            std::memcpy(blk.data() + sizeof(hfs_node_header) + n * sizeof it, &it, sizeof it);
            n++;
        }
        flush();
    }
    if (level.empty()) throw Error("volume vuoto");

    u8 lvl = 0;
    while (level.size() > 1) {
        lvl++;
        std::vector<NodeOut> up;
        for (size_t i = 0; i < level.size(); i += HFS_NODE_MAX_PTRS) {
            size_t cnt = std::min<size_t>(HFS_NODE_MAX_PTRS, level.size() - i);
            Bytes blk(HFS_BLOCK_SIZE, 0);
            for (size_t j = 0; j < cnt; j++) {
                hfs_node_ptr p{}; p.key = to_disk(level[i + j].first); p.blocknr = level[i + j].blocknr; p.gen = gen;
                std::memcpy(blk.data() + sizeof(hfs_node_header) + j * sizeof p, &p, sizeof p);
            }
            u64 bn = alloc_blocks(1);
            write_node(blk, bn, u32(cnt), lvl);
            up.push_back({level[i].first, bref(bn)});
        }
        level = std::move(up);
    }

    // dimensione del volume
    u64 total = std::max<u64>(img_.size_blocks(), next_block_ + mirrors_ + opt_.slack_blocks);
    if (!opt_.dup_meta && img_.size_blocks() < next_block_ + opt_.slack_blocks) img_.truncate_blocks(total);
    if (opt_.dup_meta && next_block_ > mirror_base) throw Error("volume troppo piccolo per le copie dei metadati");
    if (total < next_block_) throw Error("volume troppo piccolo per i dati");
    total = img_.size_blocks();

    hfs_super_block sb{};
    sb.magic = HFS_SB_MAGIC; sb.version = HFS_FORMAT_VERSION; sb.block_size = HFS_BLOCK_SIZE;
    sb.total_blocks = total; sb.used_blocks = next_block_ + mirrors_; sb.gen = gen;
    if (opt_.dup_meta) sb.feat_incompat |= HFS_INCOMPAT_DUPMETA;
    if (has_acl_) sb.feat_incompat |= HFS_INCOMPAT_ACL;
    sb.root_blocknr = level[0].blocknr; sb.root_gen = gen; sb.next_ino = next_ino_; sb.ctime_ns = now_ns();
    sb.profile = img_.device_profile();
    if (opt_.io_min) sb.profile.min_io_size = u32(opt_.io_min);
    if (opt_.io_opt) sb.profile.optimal_io_size = u32(opt_.io_opt);
    // valori incoerenti (non potenze di 2, sotto il blocco, ottimale sotto il minimo): si registrano come non noti
    auto usable = [](u32 v) { return v >= HFS_BLOCK_SIZE && !(v & (v - 1)); };
    if (!usable(sb.profile.min_io_size)) sb.profile.min_io_size = 0;
    if (!usable(sb.profile.optimal_io_size) || sb.profile.optimal_io_size < sb.profile.min_io_size) sb.profile.optimal_io_size = 0;
    std::memcpy(sb.uuid, uuid_, 16);
    std::memcpy(sb.label, opt_.label.data(), std::min<size_t>(opt_.label.size(), sizeof sb.label - 1));
    Bytes raw(HFS_BLOCK_SIZE, 0);
    std::memcpy(raw.data(), &sb, sizeof sb);
    u32 c = crc32c(~0u, {raw.data() + 4, HFS_BLOCK_SIZE - 4});
    std::memcpy(raw.data(), &c, 4);
    img_.sync();                              // dati e nodi prima dei superblocchi
    for (u64 i = 0; i < HFS_SB_COPIES; i++) img_.write_block(i, raw.data());
    img_.sync();
}

} // namespace hfs

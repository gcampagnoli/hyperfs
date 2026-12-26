// libhyperfs: formato HyperFS (F1). Condivisa fra mkfs, fsck, dump, import, export.
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

extern "C" {
#include "hyperfs_format.h"
}

namespace hfs {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using Bytes = std::vector<u8>;

struct Error : std::runtime_error { using std::runtime_error::runtime_error; };

static_assert(sizeof(hfs_key) == 24);
static_assert(sizeof(hfs_node_header) == 32);
static_assert(sizeof(hfs_leaf_item) == 32);
static_assert(sizeof(hfs_node_ptr) == 40);
static_assert(sizeof(hfs_super_block) <= HFS_BLOCK_SIZE);

u32 crc32c(u32 seed, std::span<const u8> data);   // come crc32c() del kernel, senza xor finale
u64 name_hash(std::string_view name);
struct Key;

struct Key {
    u64 objectid = 0;
    u8 type = 0;
    u64 offset = 0;
    auto operator<=>(const Key&) const = default;
};
inline hfs_key to_disk(const Key& k) { hfs_key d{}; d.objectid = k.objectid; d.offset = k.offset; d.type = k.type; return d; }
inline Key from_disk(const hfs_key& d) { return Key{d.objectid, d.type, d.offset}; }

struct Superblock { hfs_super_block d{}; };

// ---------------------------------------------------------------- lettura
class Image {
public:
    // Apre un file immagine o un dispositivo a blocchi.
    explicit Image(const std::string& path, bool writable = false);
    ~Image();
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;

    u64 size_blocks() const { return size_blocks_; }
    // dimensioni di I/O dichiarate dal dispositivo; tutto a zero per un file immagine
    hfs_device_profile device_profile() const;
    void read_block(u64 blocknr, void* buf) const;
    void write_block(u64 blocknr, const void* buf);
    void read_bytes(u64 off, void* buf, size_t len) const;
    void write_bytes(u64 off, const void* buf, size_t len);
    void sync();
    void truncate_blocks(u64 nblocks);
    int fd() const { return fd_; }
private:
    int fd_ = -1;
    u64 size_blocks_ = 0;
};

class Reader {
public:
    explicit Reader(Image& img);
    const hfs_super_block& sb() const { return sb_; }
    Image& image() { return img_; }

    // Snapshot: tabella (vuota se non ce ne sono; Error se invalida) e scelta di uno di essi come radice (solo in memoria).
    std::vector<hfs_snap_entry> snapshots() const;
    void use_snapshot(const hfs_snap_entry& e) { sb_.root_blocknr = e.root_blocknr; sb_.root_gen = e.root_gen; }
    void set_used_blocks(u64 n) { sb_.used_blocks = n; }

    // Legge e verifica un nodo (checksum, magic, blocknr) da un bref: se il primario e' rovinato usa la copia.
    // Lancia Error se nessuna copia e' valida.
    Bytes read_node(u64 bref) const;
    // Una copia precisa (blocco fisico `at`) del nodo il cui primario e' `primary`.
    Bytes read_node_copy(u64 at, u64 primary) const;
    std::optional<Bytes> get(const Key& k) const;
    // Visita gli elementi con chiave >= lo in ordine; si ferma se cb restituisce false.
    void scan(const Key& lo, const std::function<bool(const Key&, std::span<const u8>)>& cb) const;
    // Visita tutti gli elementi di (objectid,type).
    void scan_range(u64 objectid, u8 type, u64 min_off,
                    const std::function<bool(const Key&, std::span<const u8>)>& cb) const;

    struct Inode { hfs_inode_item d; };
    std::optional<hfs_inode_item> inode(u64 ino) const;
    struct Xattr { std::string name; std::string value; };
    std::vector<Xattr> xattrs(u64 ino) const;
    struct DirEnt { u64 ino; u8 ftype; std::string name; u64 cookie; };
    std::vector<DirEnt> readdir(u64 dir_ino) const;
    std::optional<DirEnt> lookup(u64 dir_ino, std::string_view name) const;
    // Contenuto completo di un file regolare o di un symlink (con buchi a zero).
    Bytes read_file(u64 ino, const hfs_inode_item& in, bool verify_csum = true) const;
    // Chunk della foglia PACKED: contenuto decompresso, con verifica di crc32c, lunghezza e impronta BLAKE3.
    // Lancia Error se manca o e' corrotto. Se ci != nullptr riceve l'elemento.
    Bytes read_chunk(u64 id, hfs_chunk_item* ci = nullptr) const;
    // Byte memorizzati (compressi) di un chunk, con verifica del crc32c.
    Bytes read_chunk_stored(const hfs_chunk_item& ci) const;
    // Dizionario zstd persistito (verifica magic, dimensione e crc32c); in cache.
    const Bytes& read_dict(u32 id, hfs_dict_item* di = nullptr) const;

private:
    void scan_node(u64 blocknr, int expect_level, const Key& lo,
                   const std::function<bool(const Key&, std::span<const u8>)>& cb, bool& go) const;
    Image& img_;
    hfs_super_block sb_{};
    mutable std::map<u32, Bytes> dicts_;
};

// ---------------------------------------------------------------- scrittura offline
struct VolumeOptions {
    std::string label;
    u64 slack_blocks = 4096;    // blocchi liberi lasciati in coda (16 MiB)
    bool dup_meta = false;      // due copie di ogni nodo (bit DUPMETA)
    u64 gen = 1;
    u64 io_min = 0, io_opt = 0; // byte; 0 = si rileva dal dispositivo (su immagine: non noto)
};

// Costruisce un volume da zero (B+tree impacchettato in un colpo solo).
class Builder {
public:
    Builder(Image& img, VolumeOptions opt);
    u64 alloc_ino() { return next_ino_++; }
    void put_inode(u64 ino, const hfs_inode_item& in);
    void add_dirent(u64 dir, std::string_view name, u64 ino, u8 ftype);
    // Scrive i dati di un file regolare (estensioni + CSUM) e restituisce nbytes su disco.
    // 'read' riempie il buffer e restituisce i byte letti (0 = fine).
    u64 write_file_data(u64 ino, u64 size, const std::function<size_t(u8*, size_t)>& read);
    void put_inline(u64 ino, std::span<const u8> data);
    void add_xattr(u64 ino, std::string_view name, std::string_view value);
    // Chiude il volume: scrive i nodi e i due superblocchi.
    void finish();
    u64 used_blocks() const { return next_block_ + mirrors_; }
private:
    void put(const Key& k, Bytes data);
    u64 alloc_blocks(u64 n);
    Image& img_;
    VolumeOptions opt_;
    std::map<Key, Bytes> items_;
    u64 next_block_ = HFS_FIRST_DATA_BLOCK;
    u64 mirrors_ = 0;
    u64 next_ino_ = HFS_ROOT_INO + 1;
    bool has_acl_ = false;
    u8 uuid_[16]{};
};

// Voci di un elemento DIR_ENTRY (possono essere piu' di una se i nomi collidono).
std::vector<Reader::DirEnt> parse_dirents(const Key& k, std::span<const u8> d);

std::vector<Reader::Xattr> parse_xattrs(std::span<const u8> d);

u64 now_ns();

// Impronta BLAKE3 a 32 byte.
std::array<u8, 32> blake3_32(std::span<const u8> data);
inline u64 chunk_id(const u8* hash) { u64 v; std::memcpy(&v, hash, 8); return v; }

} // namespace hfs

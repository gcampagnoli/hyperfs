// Prepara l'archiviazione di un file per la foglia PACKED: FastCDC + BLAKE3 + zstd per chunk.
// Il kernel verifica tutto contro il contenuto del file: qui si fa solo il lavoro di calcolo.
#pragma once
#include <blake3.h>
#include <zdict.h>
#include <zstd.h>
#include <algorithm>
#include <functional>
#include <sys/stat.h>
#include <map>
#include <memory>
#include <string>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <fcntl.h>
#include <span>
#include <unistd.h>
#include <unordered_set>
#include <vector>
#include "base64.hpp"
#include "fastcdc.hpp"
#include "hyperfs_ctl.hpp"
extern "C" {
#include "hyperfs_format.h"
}

namespace hfs {

struct PackPlan {
    std::vector<hfs_pack_chunk> chunks;
    std::vector<uint8_t> data;       // byte compressi, in ordine, solo per la prima occorrenza di ogni chunk nel file
    uint64_t file_bytes = 0, data_bytes = 0;
};

// Dizionari del volume pronti per comprimere (immutabili: l'id non cambia mai contenuto).
struct DictSet {
    struct E { uint16_t id; ZSTD_CDict* cd; };
    std::vector<E> v;
    DictSet() = default;
    DictSet(const DictSet&) = delete;
    DictSet& operator=(const DictSet&) = delete;
    ~DictSet() { for (auto& e : v) ZSTD_freeCDict(e.cd); }
    void add(uint16_t id, const std::vector<uint8_t>& bytes, int level = 3) { v.push_back({id, ZSTD_createCDict(bytes.data(), bytes.size(), level)}); }
    static std::unique_ptr<DictSet> load(const Control& c, int level = 3) {
        auto d = std::make_unique<DictSet>();
        for (auto& i : c.dict_list()) if (i.zdict_id != HFS_MODEL_MAGIC) d->add((uint16_t)i.id, c.dict_read(i.id), level);
        return d;
    }
};

// Comprime un chunk con il miglior dizionario (o senza). Restituisce id usato in `used` (0 = nessuno).
inline std::vector<uint8_t> zstd_best(std::span<const uint8_t> piece, int level, const DictSet* ds, uint16_t* used) {
    std::vector<uint8_t> best(ZSTD_compressBound(piece.size())), t;
    size_t n = ZSTD_compress(best.data(), best.size(), piece.data(), piece.size(), level);
    if (ZSTD_isError(n)) n = best.size() + 1;
    best.resize(std::min(n, best.size()));
    *used = 0;
    if (ds && !ds->v.empty()) {
        ZSTD_CCtx* cc = ZSTD_createCCtx();
        t.resize(ZSTD_compressBound(piece.size()));
        for (auto& e : ds->v) {
            if (!e.cd) continue;
            size_t m = ZSTD_compress_usingCDict(cc, t.data(), t.size(), piece.data(), piece.size(), e.cd);
            if (!ZSTD_isError(m) && m < best.size() * 0.97) { best.assign(t.begin(), t.begin() + m); *used = e.id; }  // serve almeno il 3% per preferirlo
        }
        ZSTD_freeCCtx(cc);
    }
    if (n > t.size() && best.size() == 0) best.clear();
    return best;
}

// Addestra un dizionario con campioni a misura di chunk (taglio FastCDC) presi dai contenuti dati.
inline std::vector<uint8_t> train_dict(const std::vector<std::vector<uint8_t>>& files, size_t cap = 32768, size_t max_bytes = 16u << 20) {
    std::vector<uint8_t> samples; std::vector<size_t> sizes;
    uint64_t total = 0; for (auto& f : files) total += f.size();
    size_t stride = total > max_bytes ? (size_t)(total / max_bytes) + 1 : 1, k = 0;
    for (auto& f : files)
        for (auto c : cdc::split(f)) {
            if (k++ % stride) continue;
            samples.insert(samples.end(), f.begin() + c.off, f.begin() + c.off + c.len);
            sizes.push_back(c.len);
        }
    if (sizes.size() < 8) throw std::runtime_error("troppo pochi campioni per addestrare un dizionario");
    std::vector<uint8_t> d(cap);
    size_t n = ZDICT_trainFromBuffer(d.data(), d.size(), samples.data(), sizes.data(), (unsigned)sizes.size());
    if (ZDICT_isError(n)) throw std::runtime_error(std::string("addestramento fallito: ") + ZDICT_getErrorName(n));
    d.resize(n);
    return d;
}

// Guadagno percentuale (sui byte compressi, chunk FastCDC, livello 3) di un dizionario sui contenuti dati.
inline double dict_gain_pct(const std::vector<uint8_t>& dict, const std::vector<std::vector<uint8_t>>& files, int level = 3) {
    ZSTD_CDict* cd = ZSTD_createCDict(dict.data(), dict.size(), level);
    ZSTD_CCtx* cc = ZSTD_createCCtx();
    uint64_t plain = 0, with = 0;
    std::vector<uint8_t> t;
    for (auto& f : files)
        for (auto c : cdc::split(f)) {
            t.resize(ZSTD_compressBound(c.len));
            size_t a = ZSTD_compress(t.data(), t.size(), f.data() + c.off, c.len, level);
            size_t b = cd ? ZSTD_compress_usingCDict(cc, t.data(), t.size(), f.data() + c.off, c.len, cd) : a;
            if (ZSTD_isError(a)) a = c.len;
            if (ZSTD_isError(b)) b = a;
            plain += std::min<size_t>(a, c.len);
            with += std::min<size_t>(std::min(a, b), c.len);     // il pacchetto sceglie sempre il migliore dei due
        }
    ZSTD_freeCCtx(cc);
    ZSTD_freeCDict(cd);
    return plain ? 100.0 * (1.0 - (double)with / (double)plain) : 0.0;
}

// Tratto base64 del contenuto tagliato in gruppi di righe intere (contenuto decodificato <= HFS_ENC_MAX_DECODED per gruppo).
struct EncGroup { uint64_t off, len; std::vector<uint8_t> dec; uint16_t width; uint8_t eol, enc = HFS_ENC_BASE64; };

// Tratti esadecimali (cifre minuscole, righe di larghezza costante chiuse da LF o CRLF), tagliati in gruppi di righe
// intere. Codec a parte nel modulo (hyperfs-codec-2). Solo cio' che si ricostruisce identico.
inline std::vector<EncGroup> hex_groups(std::span<const uint8_t> in) {
    auto val = [](uint8_t c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    auto line = [&](size_t p, size_t& len, size_t& eol) {
        size_t i = p;
        while (i < in.size() && val(in[i]) >= 0) i++;
        len = i - p;
        eol = i < in.size() && in[i] == '\n' ? 1 : i + 1 < in.size() && in[i] == '\r' && in[i + 1] == '\n' ? 2 : 0;
        if (len % 2) eol = 0;
    };
    std::vector<EncGroup> out;
    for (size_t p = 0; p < in.size();) {
        size_t width, eol;
        line(p, width, eol);
        if (eol && hfs_hex_valid((unsigned)width, (unsigned)eol)) {
            size_t end = p;
            std::vector<uint8_t> dec;
            for (size_t len, e; end < in.size();) {
                line(end, len, e);
                if (e != eol || !len || len > width) break;
                for (size_t i = 0; i < len; i += 2) dec.push_back(uint8_t(val(in[end + i]) << 4 | val(in[end + i + 1])));
                end += len + e;
                if (len < width) break;
            }
            if (dec.size() >= 1024) {
                size_t per = width / 2, step = 56 * 1024 / per * per;   // codificato resta sotto HFS_ENC_MAX
                uint64_t at = p;
                for (size_t d = 0; d < dec.size(); d += step) {
                    size_t n = std::min(step, dec.size() - d);
                    out.push_back({at, hfs_hex_len((unsigned)n, (unsigned)width, (unsigned)eol),
                                   {dec.begin() + d, dec.begin() + d + n}, (uint16_t)width, (uint8_t)eol, HFS_ENC_HEX});
                    at += out.back().len;
                }
            }
            p = end;
            continue;
        }
        while (p < in.size() && in[p] != '\n') p++;
        p++;
    }
    return out;
}

inline std::vector<EncGroup> base64_groups(std::span<const uint8_t> content) {
    struct Ctx { std::span<const uint8_t> in; std::vector<EncGroup> out; } x{content, {}};
    fmt::b64::split(content.data(), content.size(), [](void* v, const hfs_fmt_part* p) {
        auto& x = *static_cast<Ctx*>(v);
        uint32_t width = p->recipe[0], eol = p->recipe[1];
        if (!hfs_b64_valid(width, eol)) return;
        size_t line = width / 4 * 3, step = HFS_ENC_MAX_DECODED / line * line;    // gruppi di righe piene
        uint64_t at = p->off;
        for (size_t d = 0; d < p->data_len; d += step) {
            size_t n = std::min(step, p->data_len - d);
            uint32_t elen = hfs_b64_len(n, width, eol);
            std::vector<uint8_t> enc(elen);
            hfs_b64_encode(p->data + d, n, width, eol, enc.data());
            // solo cio' che si ricostruisce identico (es. bit di riempimento non nulli restano byte del file)
            if (elen <= HFS_ENC_MAX && at + elen <= x.in.size() && !std::memcmp(enc.data(), x.in.data() + at, elen))
                x.out.push_back({at, elen, {p->data + d, p->data + d + n}, (uint16_t)width, (uint8_t)eol});
            at += elen;
        }
    }, &x);
    return std::move(x.out);
}

inline PackPlan make_pack_plan(std::span<const uint8_t> content, int level = 3, double min_gain = 0.05, const DictSet* ds = nullptr,
                               bool raw_only = false, bool base64 = false, bool hex = false) {
    PackPlan p;
    p.file_bytes = content.size();
    std::unordered_set<uint64_t> seen;
    auto add = [&](std::span<const uint8_t> piece, const EncGroup* g, bool first) {
        hfs_pack_chunk pc{};
        blake3_hasher h; blake3_hasher_init(&h);
        blake3_hasher_update(&h, piece.data(), piece.size());
        blake3_hasher_finalize(&h, pc.hash, 32);
        pc.raw_len = (uint32_t)piece.size();
        if (g) { pc.enc = g->enc; pc.enc_first = first; pc.enc_eol = g->eol; pc.enc_width = g->width; }
        uint64_t id; std::memcpy(&id, pc.hash, 8);
        if (seen.insert(id).second) {
            uint16_t used = 0;
            auto z = raw_only ? std::vector<uint8_t>() : zstd_best(piece, level, ds, &used);     // incomprimibile: si salta il tentativo
            size_t n = z.size();
            if (n && n <= (size_t)(piece.size() * (1.0 - min_gain))) {
                pc.codec = HFS_CODEC_ZSTD; pc.comp_len = (uint32_t)n; pc.dict_id = used;
                p.data.insert(p.data.end(), z.begin(), z.end());
            } else {
                pc.codec = HFS_CODEC_RAW; pc.comp_len = (uint32_t)piece.size();
                p.data.insert(p.data.end(), piece.begin(), piece.end());
            }
            p.data_bytes += pc.comp_len;
        }
        p.chunks.push_back(pc);
    };
    auto plain = [&](uint64_t from, uint64_t to) {
        auto part = content.subspan(from, to - from);
        for (auto c : cdc::split(part)) add(part.subspan(c.off, c.len), nullptr, false);
    };
    uint64_t done = 0;
    // l'esadecimale sta anche nell'alfabeto base64: si cerca prima, e il base64 prende solo cio' che resta
    std::vector<EncGroup> groups = hex ? hex_groups(content) : std::vector<EncGroup>();
    if (base64) {
        const size_t nhex = groups.size();
        for (auto& g : base64_groups(content)) {
            bool clash = false;
            for (size_t i = 0; i < nhex; i++)
                clash |= g.off < groups[i].off + groups[i].len && groups[i].off < g.off + g.len;
            if (!clash) groups.push_back(std::move(g));
        }
        std::sort(groups.begin(), groups.end(), [](const EncGroup& a, const EncGroup& b) { return a.off < b.off; });
    }
    {
        for (auto& g : groups) {
            if (g.off > done) plain(done, g.off);
            std::span<const uint8_t> dec(g.dec);
            bool first = true;
            for (auto c : cdc::split(dec)) add(dec.subspan(c.off, c.len), &g, first), first = false;
            done = g.off + g.len;
        }
    }
    if (done < content.size()) plain(done, content.size());
    return p;
}

// Stima rapida: il contenuto e' gia' compresso (o casuale)? Comprime a livello 1 quattro campioni da 16 KiB.
inline bool looks_incompressible(std::span<const uint8_t> d) {
    constexpr size_t S = 16384;
    if (d.size() < 2 * S) return false;
    size_t total = 0, comp = 0;
    for (size_t at : {size_t(0), d.size() / 3, 2 * d.size() / 3, d.size() - S}) {
        std::vector<uint8_t> z(ZSTD_compressBound(S));
        size_t n = ZSTD_compress(z.data(), z.size(), d.data() + at, S, 1);
        total += S; comp += ZSTD_isError(n) ? S : n;
    }
    return comp >= total * 0.95;
}

// Legge [off, off+len) senza tenere il file aperto (il kernel rifiuta l'archiviazione di un file aperto).
inline std::vector<uint8_t> read_range(const std::string& path, uint64_t off, uint64_t len) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) throw CtlError(errno, "open " + path);
    std::vector<uint8_t> v(len);
    uint64_t got = 0;
    while (got < len) {
        ssize_t n = ::pread(fd, v.data() + got, len - got, (off_t)(off + got));
        if (n < 0) { int e = errno; ::close(fd); throw CtlError(e, "read " + path); }
        if (n == 0) break;
        got += (uint64_t)n;
    }
    ::close(fd);
    v.resize(got);
    return v;
}

inline uint64_t file_size(const std::string& path) {
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) throw CtlError(errno, "stat " + path);
    return (uint64_t)st.st_size;
}

// Campione del contenuto (quattro pezzi da 16 KiB sparsi nel file) per decidere se e' incomprimibile senza leggerlo tutto.
inline std::vector<uint8_t> sample_content(const std::string& path, uint64_t size) {
    constexpr uint64_t S = 16384;
    if (size < 2 * S) return {};
    std::vector<uint8_t> out;
    for (uint64_t at : {uint64_t(0), size / 3, 2 * size / 3, size - S}) {
        auto b = read_range(path, at, S);
        out.insert(out.end(), b.begin(), b.end());
    }
    return out;
}

// Impronta di un file a chunk, senza comprimere: id (primi 8 byte di BLAKE3) e lunghezza di ogni chunk, con gli stessi
// confini che avrebbe pack_file con la stessa campata (confini forzati ai bordi delle campate): due file uguali danno
// gli stessi id, e gli id coincidono con quelli che il kernel memorizza.
struct ChunkDigest { std::vector<uint64_t> ids; std::vector<uint32_t> lens; uint64_t size = 0; };

inline ChunkDigest chunk_digest(const std::string& path, uint64_t span, const std::function<void()>& tick = {}) {
    ChunkDigest d;
    uint64_t size = file_size(path);
    span = std::clamp<uint64_t>(span, 1u << 20, 64u << 20);
    for (uint64_t off = 0; off < size;) {
        if (tick) tick();
        auto content = read_range(path, off, std::min(span, size - off));
        if (content.empty()) break;
        for (auto c : cdc::split(content)) {
            auto piece = std::span<const uint8_t>(content).subspan(c.off, c.len);
            uint8_t h[32];
            blake3_hasher hh; blake3_hasher_init(&hh);
            blake3_hasher_update(&hh, piece.data(), piece.size());
            blake3_hasher_finalize(&hh, h, 32);
            uint64_t id; std::memcpy(&id, h, 8);
            d.ids.push_back(id); d.lens.push_back((uint32_t)c.len);
        }
        d.size += content.size(); off += content.size();
    }
    return d;
}

struct PackFileResult { uint64_t file_bytes = 0, stored_bytes = 0; size_t chunks = 0; uint32_t new_chunks = 0, dedup_chunks = 0; unsigned spans = 0; };

// Archivia un file di qualsiasi dimensione, a campate di `span` byte (al piu' 64 MiB, il limite del kernel per chiamata): in
// memoria c'e' una campata alla volta. Il file non deve essere aperto. Se una campata fallisce la parte gia' archiviata
// viene scartata. `first_gen` e' la generazione da controllare (0 = leggila dopo la prima lettura, che aggiorna l'atime).
inline PackFileResult pack_file(const Control& c, const std::string& path, uint64_t ino, const DictSet* ds, uint64_t span = 16u << 20,
                                int level = 3, double min_gain = 0.05, const std::function<void()>& tick = {}, bool raw_only = false,
                                bool base64 = false, bool hex = false) {
    PackFileResult R;
    uint64_t size = file_size(path);
    span = std::clamp<uint64_t>(span, 1u << 20, 64u << 20);
    if (!size) throw CtlError(EINVAL, "file vuoto");
    bool staged = false;
    try {
        for (uint64_t off = 0; off < size;) {
            if (tick) tick();
            uint64_t len = std::min(span, size - off);
            auto content = read_range(path, off, len);
            if (content.size() != len) throw CtlError(EAGAIN, "il file e' cambiato durante la lettura");
            auto plan = make_pack_plan(content, level, min_gain, ds, raw_only, base64, hex);
            bool last = off + len == size;
            uint64_t gen = off == 0 ? c.stats(ino).gen : 0;       // la lettura aggiorna l'atime: la generazione si legge dopo
            auto r = off == 0 && last ? c.pack(ino, gen, plan.chunks, plan.data) : c.pack_span(ino, gen, off, !last, plan.chunks, plan.data);
            staged = !last;
            R.file_bytes += len; R.stored_bytes += r.stored_bytes; R.chunks += plan.chunks.size();
            R.new_chunks += r.new_chunks; R.dedup_chunks += r.dedup_chunks; R.spans++;
            off += len;
        }
    } catch (...) {
        if (staged) { try { c.pack_abort(ino); } catch (...) {} }
        throw;
    }
    return R;
}

inline std::vector<uint8_t> read_whole_file(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) throw CtlError(errno, "open " + path);
    std::vector<uint8_t> v;
    uint8_t buf[1 << 16];
    for (;;) {
        ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0) { int e = errno; ::close(fd); throw CtlError(e, "read " + path); }
        if (n == 0) break;
        v.insert(v.end(), buf, buf + n);
    }
    ::close(fd);
    return v;
}

} // namespace hfs

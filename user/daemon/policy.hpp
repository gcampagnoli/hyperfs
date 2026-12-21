// Classificazione dei file e politica di archiviazione/ripristino con isteresi.
#pragma once
#include <cstdint>
#include <algorithm>
#include <vector>
#include <numeric>
#include <span>
#include <string>

namespace hfs {

// Sqlite = database (formato riconosciuto o accesso troppo frequente); Compressed = contenuto gia' compresso/incomprimibile;
// Hot = file che il comportamento ha mostrato troppo attivo (ripristinato ripetutamente): non si archivia piu'.
enum class Kind : uint8_t { Other = 0, Mail, Sqlite, Elf, Compressed, Hot };

inline const char* kind_name(Kind k) {
    switch (k) { case Kind::Mail: return "posta"; case Kind::Sqlite: return "sqlite"; case Kind::Elf: return "elf"; case Kind::Compressed: return "compresso"; case Kind::Hot: return "attivo"; default: return "altro"; }
}

// Classificazione: database (intestazione SQLite, estensioni note), formati gia' compressi, ELF, Maildir (RFC 5322).
// Politica: si archivia tutto tranne database e contenuti incomprimibili (anche gli eseguibili).
inline Kind classify(const std::string& path, std::span<const uint8_t> head) {
    auto starts = [&](const char* s) {
        size_t n = __builtin_strlen(s);
        return head.size() >= n && __builtin_memcmp(head.data(), s, n) == 0;
    };
    auto ends = [&](const char* s) {
        size_t n = __builtin_strlen(s);
        return path.size() >= n && path.compare(path.size() - n, n, s) == 0;
    };
    if (starts("SQLite format 3")) return Kind::Sqlite;
    if (ends("-wal") || ends("-shm") || ends("-journal")) return Kind::Sqlite;   // ausiliari di un database
    // altri database (per estensione)
    for (const char* e : {".db", ".sqlite", ".sqlite3", ".mdb", ".lmdb", ".ldb", ".ibd", ".myd", ".myi", ".frm", ".dbf", ".kch", ".rdb", ".aof"})
        if (ends(e)) return Kind::Sqlite;
    // formati gia' compressi: la compressione non guadagna
    auto b = [&](size_t i) { return i < head.size() ? head[i] : 0; };
    if ((b(0) == 0xff && b(1) == 0xd8 && b(2) == 0xff) || starts("\x89PNG") || starts("GIF8") || starts("PK\x03\x04") || (b(0) == 0x1f && b(1) == 0x8b) ||
        starts("\xfd" "7zXZ") || starts("BZh") || starts("\x28\xb5\x2f\xfd") || starts("7z\xbc\xaf") || starts("Rar!") || starts("OggS") ||
        starts("ID3") || (b(0) == 0xff && (b(1) & 0xe0) == 0xe0 && (b(1) & 0x06) != 0) || starts("\x1a\x45\xdf\xa3") ||
        (head.size() >= 12 && __builtin_memcmp(head.data() + 4, "ftyp", 4) == 0) || (b(0) == 0 && b(1) == 0 && b(2) == 1 && (b(3) == 0xba || b(3) == 0xb3)) ||
        starts("fLaC") || (starts("RIFF") && head.size() >= 12 && __builtin_memcmp(head.data() + 8, "WEBP", 4) == 0))
        return Kind::Compressed;
    if (head.size() >= 4 && head[0] == 0x7f && head[1] == 'E' && head[2] == 'L' && head[3] == 'F') return Kind::Elf;
    bool maildir = path.find("/cur/") != std::string::npos || path.find("/new/") != std::string::npos ||
                   path.find("/tmp/") != std::string::npos;
    if (maildir && (starts("Return-Path:") || starts("Received:") || starts("From ") || starts("Delivered-To:") ||
                    starts("Message-ID:") || starts("Message-Id:") || starts("X-") || starts("MIME-Version:") ||
                    starts("Date:") || starts("Subject:") || starts("To:") || starts("From:")))
        return Kind::Mail;
    return Kind::Other;
}

struct PolicyCfg {
    uint32_t idle_periods = 168;       // periodi senza accessi prima di archiviare
    uint32_t restore_hits = 3;         // accessi nella finestra che riportano il file in uso
    uint32_t window = 24;              // ampiezza della finestra di ripristino (periodi)
    uint32_t cooldown_factor = 2;      // dopo un ripristino: nessuna archiviazione per factor * idle_periods
    uint64_t min_size = 1024;          // file piu' piccoli non si archiviano (il kernel tiene inline quelli fino a 1021 byte)
    bool dedup_compressed = false;     // i contenuti incomprimibili sono candidati (la dedup decide se conviene)
    uint32_t hot_restores = 2;         // dopo tanti ripristini il file e' considerato attivo (come un database): non si archivia piu'
};

struct FileState {
    Kind kind = Kind::Other;
    uint64_t size = 0;
    bool archived = false;
    uint32_t idle = 0;                 // periodi consecutivi senza accessi
    uint32_t cooldown = 0;
    std::vector<uint32_t> hits;        // accessi per periodo, ultimi `window`; vuoto se non ce ne sono (un deque peserebbe ~0,5 KiB a file)
    uint32_t cur_hits = 0;             // accessi nel periodo in corso
    bool cur_wrote = false;
    uint32_t restores = 0;             // ripristini subiti
};

enum class Decision { None, Archive, Restore };

// Chiude un periodo. Isteresi: si archivia dopo `idle_periods` periodi di inattivita' continua; si ripristina solo con
// almeno `restore_hits` accessi nella finestra (o una scrittura); dopo un ripristino parte un periodo di tregua.
inline Decision end_period(FileState& s, const PolicyCfg& c) {
    if (!s.hits.empty() || s.cur_hits) s.hits.push_back(s.cur_hits);
    while (s.hits.size() > c.window) s.hits.erase(s.hits.begin());
    if (std::all_of(s.hits.begin(), s.hits.end(), [](uint32_t h) { return !h; })) std::vector<uint32_t>().swap(s.hits);
    bool wrote = s.cur_wrote;
    s.idle = s.cur_hits ? 0 : s.idle + 1;
    s.cur_hits = 0;
    s.cur_wrote = false;
    if (s.archived) {
        uint32_t sum = std::accumulate(s.hits.begin(), s.hits.end(), 0u);
        if (wrote || sum >= c.restore_hits) {
            s.archived = false;
            s.cooldown = c.cooldown_factor * c.idle_periods;
            s.idle = 0;
            if (++s.restores >= c.hot_restores) s.kind = Kind::Hot;
            return Decision::Restore;
        }
        return Decision::None;
    }
    if (s.cooldown) s.cooldown--;
    bool eligible = (s.kind == Kind::Mail || s.kind == Kind::Other || s.kind == Kind::Elf || (c.dedup_compressed && s.kind == Kind::Compressed)) && s.size >= c.min_size;
    if (eligible && !s.cooldown && s.idle >= c.idle_periods) {
        s.archived = true;
        return Decision::Archive;
    }
    return Decision::None;
}

} // namespace hfs

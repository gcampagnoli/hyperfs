// Classificazione dei file e politica di archiviazione/ripristino con isteresi.
#pragma once
#include <cstdint>
#include <deque>
#include <numeric>
#include <span>
#include <string>

namespace hfs {

enum class Kind : uint8_t { Other = 0, Mail, Sqlite, Elf };

inline const char* kind_name(Kind k) {
    switch (k) { case Kind::Mail: return "posta"; case Kind::Sqlite: return "sqlite"; case Kind::Elf: return "elf"; default: return "altro"; }
}

// Classificazione alla nascita: intestazione SQLite, ELF, Maildir (o intestazioni RFC 5322 tipiche).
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
    uint64_t min_size = 4096;          // file piu' piccoli non si archiviano
};

struct FileState {
    Kind kind = Kind::Other;
    uint64_t size = 0;
    bool archived = false;
    uint32_t idle = 0;                 // periodi consecutivi senza accessi
    uint32_t cooldown = 0;
    std::deque<uint32_t> hits;         // accessi per periodo, ultimi `window`
    uint32_t cur_hits = 0;             // accessi nel periodo in corso
    bool cur_wrote = false;
};

enum class Decision { None, Archive, Restore };

// Chiude un periodo. Isteresi: si archivia dopo `idle_periods` periodi di inattivita' continua; si ripristina solo con
// almeno `restore_hits` accessi nella finestra (o una scrittura); dopo un ripristino parte un periodo di tregua.
inline Decision end_period(FileState& s, const PolicyCfg& c) {
    s.hits.push_back(s.cur_hits);
    while (s.hits.size() > c.window) s.hits.pop_front();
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
            return Decision::Restore;
        }
        return Decision::None;
    }
    if (s.cooldown) s.cooldown--;
    bool eligible = (s.kind == Kind::Mail || s.kind == Kind::Other) && s.size >= c.min_size;
    if (eligible && !s.cooldown && s.idle >= c.idle_periods) {
        s.archived = true;
        return Decision::Archive;
    }
    return Decision::None;
}

} // namespace hfs

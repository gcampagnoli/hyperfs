// Tabella dei file seguiti dal demone. Finche' sta nel tetto vive tutta in memoria. Oltre, va su disco divisa in fette
// (a blocchi di inode vicini, per leggere il disco in ordine) e se ne tiene in memoria UNA alla volta: ogni file viene comunque valutato a ogni periodo, quindi la
// politica non cambia; cambia solo dove sta lo stato. Gli eventi di uso si accumulano a parte (solo i file attivi nel
// periodo) e si applicano quando la loro fetta viene caricata.
#pragma once
#include <malloc.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cerrno>
#include "chunkstore.hpp"
#include "policy.hpp"

namespace hfs {

struct Tracked {
    FileState st;
    std::string path;
    Recipe recipe;                 // solo in simulazione di archiviazione (si perde se la voce va su disco)
    bool has_recipe = false;
    uint64_t incompressible_size = 0;   // dimensione alla quale il campione e' risultato incomprimibile
    bool no_pack = false;          // il kernel ha rifiutato per sempre l'archiviazione (dimensione, tipo)
    uint8_t dd_verdict = 0;        // ultimo verdetto registrato sulla dedup degli incomprimibili (per non ripetere il log)
    int32_t mail_group = -1;       // gruppo dell'ipergrafo (posta), per il riordino fisico
    uint64_t class_sig = 0;        // firma del file quando se n'e' letta l'intestazione per classificarlo (0 = da leggere)
};

class FileTable {
public:
    // Stima del costo in memoria di una voce, percorso escluso (nodo della mappa, struttura, allocatore).
    static constexpr uint64_t ENTRY_BYTES = sizeof(Tracked) + 80;

    std::function<void(uint64_t, Tracked&)> init;        // voce nuova: dimensione e classe
    std::function<void(Tracked&)> drop;                  // voce eliminata o scaricata: rilascia la ricetta

    // max_bytes: quota della tabella (0 = nessuna); base: cartella in cui creare quella delle fette (mai sul volume seguito).
    void configure(uint64_t max_bytes, const std::string& base, unsigned block_bits = 9) {
        max_ = max_bytes; base_ = base;
        if (parts_ == 1) bits_ = block_bits;
    }
    ~FileTable() { if (parts_ > 1) { for (unsigned k = 0; k < parts_; k++) { ::unlink(part(k).c_str()); ::unlink(seen_path(k).c_str()); ::unlink((part(k) + ".tmp").c_str()); } ::rmdir(dir_.c_str()); } }

    bool sharded() const { return parts_ > 1; }
    unsigned shards() const { return parts_; }
    uint64_t size() const { return parts_ > 1 ? count_ : mem_.size(); }
    size_t loaded() const { return mem_.size(); }
    uint64_t peak_loaded() const { return peak_loaded_; }

    // ---- scoperta dei file: begin_scan, seen per ogni file regolare, end_scan.
    void begin_scan() {
        scanning_ = true; seen_.clear();
        if (parts_ > 1) for (unsigned k = 0; k < parts_; k++) ::unlink(seen_path(k).c_str());
    }
    void seen(uint64_t ino, const std::string& path) {
        if (parts_ > 1) { append(seen_path(shard_of(ino)), std::to_string(ino) + " " + esc(path)); return; }
        seen_.insert(ino);
        auto& t = mem_[ino];
        if (t.path.empty()) { t.path = path; if (init) init(ino, t); }
        else if (t.path != path) { struct stat sb; if (::lstat(t.path.c_str(), &sb) || (uint64_t)sb.st_ino != ino) t.path = path; }    // rinominato
        if (max_ && estimate() > max_) spill();
    }
    // prune: elimina le voci non viste (file cancellati).
    void end_scan(bool prune = true) {
        scanning_ = false;
        if (parts_ == 1) {
            if (prune) for (auto it = mem_.begin(); it != mem_.end();) { if (seen_.count(it->first)) ++it; else { if (drop) drop(it->second); it = mem_.erase(it); } }
            std::unordered_set<uint64_t>().swap(seen_);
            return;
        }
        release();
        // prima di caricare: quante voci ci saranno? se le fette sarebbero troppo grandi si ridistribuisce subito, a righe
        uint64_t lines = 0, bytes = 0;
        for (unsigned k = 0; k < parts_; k++) { std::ifstream f(seen_path(k)); std::string l; while (std::getline(f, l)) { ++lines; bytes += l.size(); } }
        const unsigned want = parts_for(lines * ENTRY_BYTES + bytes);
        if (want > parts_) reshard(want);
        count_ = 0; path_bytes_ = 0;
        for (unsigned k = 0; k < parts_; k++) {
            load(k);
            std::unordered_set<uint64_t> live;
            std::ifstream f(seen_path(k));
            std::string line;
            while (std::getline(f, line)) {
                size_t sp = line.find(' ');
                uint64_t ino = std::stoull(line.substr(0, sp));
                live.insert(ino);
                auto& t = mem_[ino];
                const std::string p = unesc(line.substr(sp + 1));
                if (t.path.empty()) { t.path = p; if (init) init(ino, t); }
                else if (t.path != p) { struct stat sb; if (::lstat(t.path.c_str(), &sb) || (uint64_t)sb.st_ino != ino) t.path = p; }
            }
            if (prune) for (auto it = mem_.begin(); it != mem_.end();) { if (live.count(it->first)) ++it; else { if (drop) drop(it->second); it = mem_.erase(it); } }
            count_ += mem_.size();
            for (auto& [i, t] : mem_) path_bytes_ += t.path.size();
            apply_pending();
            store(k);
            ::unlink(seen_path(k).c_str());
        }
    }

    // ---- uso di un file. Falso: in memoria e sconosciuto (il chiamante puo' rifare la scansione).
    bool touch(uint64_t ino, bool wrote, uint64_t end_off, uint32_t hits = 1) {
        if (parts_ == 1) {
            auto it = mem_.find(ino);
            if (it == mem_.end()) return false;
            use(it->second, hits, wrote, end_off);
            return true;
        }
        auto& p = pending_[ino];
        p.hits += hits; p.wrote |= wrote; p.end = std::max(p.end, end_off);
        return true;
    }
    void clear_pending() { pending_.clear(); }

    // Tutte le voci, una fetta alla volta. Le modifiche si salvano. fn non deve richiamare la tabella.
    template <class F> void for_each(F&& fn) {
        if (parts_ == 1) { for (auto& [ino, t] : mem_) fn(ino, t); return; }
        for (unsigned k = 0; k < parts_; k++) {
            load(k); apply_pending();
            for (auto& [ino, t] : mem_) fn(ino, t);
            store(k);
        }
        release();
    }
    // Una voce sola; falso se non c'e'.
    template <class F> bool with(uint64_t ino, F&& fn) {
        const unsigned k = shard_of(ino);
        if (parts_ > 1) { load(k); apply_pending(); }
        auto it = mem_.find(ino);
        const bool found = it != mem_.end();
        if (found) fn(it->second);
        if (parts_ > 1) { store(k); release(); }
        return found;
    }
    std::string path_of(uint64_t ino) {                 // sola lettura: la fetta non si riscrive
        if (parts_ > 1) load(shard_of(ino));
        auto it = mem_.find(ino);
        std::string p = it == mem_.end() ? std::string() : it->second.path;
        if (parts_ > 1) release();
        return p;
    }

    // Inserisce una voce (ripresa dello stato salvato).
    void put(uint64_t ino, Tracked t) {
        if (parts_ > 1) { append(part(shard_of(ino)), line_of(ino, t)); count_++; path_bytes_ += t.path.size(); return; }
        mem_[ino] = std::move(t);
        if (max_ && estimate() > max_) spill();
    }

    // Formato di una voce, anche per --state.
    static std::string line_of(uint64_t ino, const Tracked& t) {
        std::ostringstream o;
        o << ino << ' ' << (int)t.st.kind << ' ' << t.st.archived << ' ' << t.st.idle << ' ' << t.st.cooldown << ' ' << t.st.size << ' '
          << t.st.cur_hits << ' ' << t.st.cur_wrote << ' ' << t.st.restores << ' ' << t.incompressible_size << ' ' << t.no_pack << ' ' << (int)t.dd_verdict << ' '
          << t.mail_group << ' ' << t.class_sig << ' ' << t.st.hits.size();
        for (uint32_t h : t.st.hits) o << ' ' << h;
        o << ' ' << esc(t.path);
        return o.str();
    }
    static bool parse(const std::string& line, uint64_t& ino, Tracked& t) {
        std::istringstream is(line);
        int kind, verdict; bool arch; size_t nh = 0;
        if (!(is >> ino >> kind >> arch >> t.st.idle >> t.st.cooldown >> t.st.size >> t.st.cur_hits >> t.st.cur_wrote >> t.st.restores >> t.incompressible_size >> t.no_pack >> verdict >> t.mail_group >> t.class_sig >> nh) || nh > 100000) return false;
        t.st.kind = (Kind)kind; t.st.archived = arch; t.dd_verdict = (uint8_t)verdict;
        t.st.hits.resize(nh);
        for (auto& h : t.st.hits) if (!(is >> h)) return false;
        std::string p;
        if (!std::getline(is >> std::ws, p)) return false;
        t.path = unesc(p);
        return true;
    }

private:
    struct Pending { uint32_t hits = 0; bool wrote = false; uint64_t end = 0; };
    std::unordered_map<uint64_t, Tracked> mem_;          // tutta la tabella, o la fetta caricata
    std::unordered_map<uint64_t, Pending> pending_;
    std::unordered_set<uint64_t> seen_;
    std::string base_, dir_;
    uint64_t max_ = 0, count_ = 0, path_bytes_ = 0, peak_loaded_ = 0, checked_ = 0, avg_path_ = 64;
    unsigned parts_ = 1, bits_ = 9;
    unsigned shard_of(uint64_t ino, unsigned n) const { return (unsigned)((ino >> bits_) % n); }
    unsigned shard_of(uint64_t ino) const { return shard_of(ino, parts_); }
    bool scanning_ = false;

    static std::string esc(const std::string& s) {
        std::string o; for (char c : s) if (c == '\\') o += "\\\\"; else if (c == '\n') o += "\\n"; else o += c;
        return o;
    }
    static std::string unesc(const std::string& s) {
        std::string o; for (size_t i = 0; i < s.size(); i++) if (s[i] == '\\' && i + 1 < s.size()) o += s[++i] == 'n' ? '\n' : s[i]; else o += s[i];
        return o;
    }
    static void use(Tracked& t, uint32_t hits, bool wrote, uint64_t end) {
        t.st.cur_hits += hits;
        if (wrote) { t.st.cur_wrote = true; t.st.size = std::max<uint64_t>(t.st.size, end); }
    }
    std::string part(unsigned k) const { return dir_ + "/fetta." + std::to_string(k); }
    std::string seen_path(unsigned k) const { return dir_ + "/visti." + std::to_string(k); }
    uint64_t estimate() {
        if (mem_.size() >= checked_ * 2 || mem_.size() < checked_ / 2 || !checked_) {      // la lunghezza media dei percorsi si ricampiona di rado
            uint64_t n = 0, s = 0;
            for (auto& [i, t] : mem_) { s += t.path.size(); if (++n == 1000) break; }
            if (n) avg_path_ = s / n;
            checked_ = std::max<uint64_t>(mem_.size(), 1);
        }
        return mem_.size() * (ENTRY_BYTES + avg_path_);
    }
    unsigned parts_for(uint64_t bytes) const {      // ogni fetta sta in meta' della quota: c'e' margine per crescere
        return max_ ? (unsigned)std::min<uint64_t>(4096, std::max<uint64_t>(parts_, (bytes + max_ / 2 - 1) / std::max<uint64_t>(max_ / 2, 1))) : 1;
    }
    static void append(const std::string& file, const std::string& line) {
        FILE* f = fopen(file.c_str(), "a");
        if (!f || fprintf(f, "%s\n", line.c_str()) < 0 || fclose(f)) throw std::runtime_error("scrittura dello stato a fette fallita: " + file);
    }
    void release() {
        for (auto& [i, t] : mem_) if (drop) drop(t);
        std::unordered_map<uint64_t, Tracked>().swap(mem_);
        malloc_trim(0);
    }
    void load(unsigned k) {
        release();
        std::ifstream f(part(k));
        std::string line;
        while (std::getline(f, line)) { uint64_t ino; Tracked t; if (parse(line, ino, t)) mem_[ino] = std::move(t); }
        peak_loaded_ = std::max<uint64_t>(peak_loaded_, mem_.size());
    }
    void store(unsigned k) {
        const std::string tmp = part(k) + ".tmp";
        { std::ofstream f(tmp, std::ios::trunc);
          for (auto& [i, t] : mem_) f << line_of(i, t) << '\n';
          if (!f.flush()) throw std::runtime_error("scrittura dello stato a fette fallita: " + tmp); }
        if (::rename(tmp.c_str(), part(k).c_str())) throw std::runtime_error("rinomina dello stato a fette fallita");
        peak_loaded_ = std::max<uint64_t>(peak_loaded_, mem_.size());
    }
    void apply_pending() {
        if (pending_.empty()) return;
        for (auto& [ino, t] : mem_) {
            auto it = pending_.find(ino);
            if (it != pending_.end()) { use(t, it->second.hits, it->second.wrote, it->second.end); pending_.erase(it); }
        }
    }
    // Passa dalla tabella in memoria alle fette (anche nel mezzo di una scansione).
    void spill() {
        uint64_t bytes = estimate();
        std::string tmpl = base_ + "/hyperfsd-stato.XXXXXX";       // nome non prevedibile, permessi 0700
        if (!::mkdtemp(tmpl.data())) throw std::runtime_error("impossibile creare la cartella delle fette in " + base_);
        dir_ = tmpl;
        unsigned n = std::max(2u, parts_for(bytes * 2));
        parts_ = n; count_ = 0; path_bytes_ = 0;
        std::vector<std::ofstream> out(n);
        for (unsigned k = 0; k < n; k++) out[k].open(part(k), std::ios::trunc);
        for (auto& [ino, t] : mem_) {
            out[shard_of(ino, n)] << line_of(ino, t) << '\n';
            count_++; path_bytes_ += t.path.size();
        }
        for (auto& f : out) if (!f.flush()) throw std::runtime_error("scrittura dello stato a fette fallita");
        if (scanning_) for (uint64_t ino : seen_) { auto it = mem_.find(ino); if (it != mem_.end()) append(seen_path(shard_of(ino, n)), std::to_string(ino) + " " + esc(it->second.path)); }
        std::unordered_set<uint64_t>().swap(seen_);
        release();
    }
    void reshard(unsigned n) {
        for (const char* what : {"fetta.", "visti."}) {
            std::vector<std::ofstream> out(n);
            for (unsigned k = 0; k < n; k++) out[k].open(dir_ + "/nuova." + std::to_string(k), std::ios::trunc);
            for (unsigned k = 0; k < parts_; k++) {
                const std::string old = dir_ + "/" + what + std::to_string(k);
                { std::ifstream f(old); std::string line; while (std::getline(f, line)) out[shard_of(std::stoull(line), n)] << line << '\n'; }
                ::unlink(old.c_str());
            }
            for (unsigned k = 0; k < n; k++) {
                out[k].close();
                if (!out[k] || ::rename((dir_ + "/nuova." + std::to_string(k)).c_str(), (dir_ + "/" + what + std::to_string(k)).c_str()))
                    throw std::runtime_error("ridistribuzione delle fette fallita");
            }
        }
        parts_ = n;
    }
};

}  // namespace hfs

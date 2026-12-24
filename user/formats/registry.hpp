// Classificatore del contenuto: codec integrati (base64) piu' plugin caricati da una cartella.
#pragma once
#include <dlfcn.h>
#include <algorithm>
#include <filesystem>
#include <map>
#include <string>
#include <vector>
#include "base64.hpp"

namespace hfs::fmt {

struct Stat { uint64_t files = 0, bytes = 0; };
using Totals = std::map<std::string, Stat>;

class Registry {
public:
    Registry() { plugins_.push_back(&b64::PLUGIN); }
    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;
    ~Registry() { for (void* h : handles_) dlclose(h); }

    // Carica ogni *.so della cartella; ritorna le righe di diagnosi (un plugin rifiutato non ferma gli altri).
    std::vector<std::string> load(const std::string& dir) {
        std::vector<std::string> notes, names;
        std::error_code ec;
        for (auto& e : std::filesystem::directory_iterator(dir, ec))
            if (e.path().extension() == ".so") names.push_back(e.path().string());
        if (ec) notes.push_back("plugin: cartella illeggibile: " + dir);
        std::sort(names.begin(), names.end());
        for (auto& n : names) {
            void* h = dlopen(n.c_str(), RTLD_NOW | RTLD_LOCAL);
            auto get = h ? (const hfs_fmt_plugin* (*)())dlsym(h, "hfs_format_plugin") : nullptr;
            const hfs_fmt_plugin* p = get ? get() : nullptr;
            if (!p || p->abi != HFS_FMT_ABI || !p->name || !p->probe || (p->split && !p->join)) {
                notes.push_back("plugin rifiutato: " + n);
                if (h) dlclose(h);
                continue;
            }
            handles_.push_back(h);
            plugins_.push_back(p);
            notes.push_back(std::string("plugin caricato: ") + p->name);
        }
        return notes;
    }

    // Formato dall'intestazione: vince la confidenza piu' alta.
    std::string identify(const uint8_t* d, size_t n) const {
        int best = 0;
        std::string type = "sconosciuto";
        for (auto* p : plugins_) {
            const char* t = nullptr;
            int s = p->probe(d, std::min<size_t>(n, 4096), &t);
            if (s > best && t) best = s, type = t;
        }
        if (type == "sconosciuto" && n) {
            size_t m = std::min<size_t>(n, 4096), text = 0;
            for (size_t i = 0; i < m; i++) text += d[i] >= 32 || d[i] == '\n' || d[i] == '\r' || d[i] == '\t';
            if (text * 100 >= m * 95) type = "testo";
        }
        return type;
    }

    // Classifica un contenuto e, ricorsivamente (al massimo 'depth' livelli), i tratti codificati che contiene.
    // Un tratto conta solo se la ricostruzione restituisce gli stessi byte. 'parts' raccoglie i tipi interni.
    void classify(const uint8_t* d, size_t n, Totals& files, Totals& parts, int depth = 2) const {
        auto& f = files[identify(d, n)];
        f.files++, f.bytes += n;
        walk(d, n, parts, depth);
    }

    // Tratti verificati di un contenuto (per chi vuole i byte, non solo i totali).
    template <class F> void verified_parts(const uint8_t* d, size_t n, F&& use) const {
        for (auto* p : plugins_) {
            if (!p->split) continue;
            struct Ctx { const hfs_fmt_plugin* p; const uint8_t* d; size_t n; uint64_t next; std::remove_reference_t<F>* use; std::vector<uint8_t> buf; } c{p, d, n, 0, &use, {}};
            p->split(d, n, [](void* v, const hfs_fmt_part* x) {
                auto& c = *static_cast<Ctx*>(v);
                if (x->off < c.next || x->off > c.n || x->len > c.n - x->off || !x->len) return;
                c.buf.resize(x->len);
                if (c.p->join(x->data, x->data_len, x->recipe, c.buf.data(), c.buf.size()) != x->len || memcmp(c.buf.data(), c.d + x->off, x->len)) return;
                c.next = x->off + x->len;
                (*c.use)(*x);
            }, &c);
        }
    }

private:
    void walk(const uint8_t* d, size_t n, Totals& parts, int depth) const {
        if (depth <= 0) return;
        verified_parts(d, n, [&](const hfs_fmt_part& x) {
            auto& s = parts[identify(x.data, x.data_len)];
            s.files++, s.bytes += x.data_len;
            walk(x.data, x.data_len, parts, depth - 1);
        });
    }
    std::vector<const hfs_fmt_plugin*> plugins_;
    std::vector<void*> handles_;
};

}  // namespace hfs::fmt

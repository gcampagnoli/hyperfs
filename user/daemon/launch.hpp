// Aree di lancio: dalle tracce di READAHEAD (pagine lette dal disco) registrate subito dopo l'esecuzione di un programma,
// ricava l'ordine mediano di lettura di ogni file toccato e, se richiesto, ridispone il file sul disco in quell'ordine
// (file di appoggio + SWAP_LEAF: il kernel verifica byte per byte).
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>
#include "hyperfs_ctl.hpp"

namespace hfs {

class LaunchTracer {
public:
    uint64_t window_ns = 3'000'000'000ULL;   // tempo dopo OPEN_EXEC in cui le letture da disco contano come lancio
    size_t keep = 8;                         // lanci conservati per programma

    void feed(const hfs_event& e);
    // Chiude le sessioni scadute (ora = ns monotonici dell'ultimo evento visto).
    void expire(uint64_t now_ns);

    size_t launches(uint64_t exe_ino) const;
    // Per ogni file toccato dai lanci di `exe_ino`: pagine nell'ordine mediano (solo quelle viste in almeno meta' dei lanci).
    std::map<uint64_t, std::vector<uint64_t>> plan(uint64_t exe_ino) const;
    std::vector<uint64_t> executables() const;

private:
    struct Session {
        uint64_t exe, start;
        std::map<uint64_t, std::vector<uint64_t>> pages;   // ino -> pagine in ordine di primo accesso
    };
    std::map<uint32_t, Session> open_;                     // per pid
    std::map<uint64_t, std::vector<Session>> done_;        // per programma
};

struct LayoutResult {
    bool applied = false;
    bool deferred = false;   // file in uso o cambiato mentre si preparava la copia: non e' un errore, si riprova
    std::string why;
};

// Ridispone `path` (inode `ino`) con le pagine di `order` per prime, in quell'ordine, e le altre dopo, in ordine.
LayoutResult apply_layout(const Control& c, const std::string& mnt, const std::string& path, uint64_t ino,
                          const std::vector<uint64_t>& order);

// Come sopra, con lo scambio passato a parte (`swap` riceve la copia d'appoggio e lancia CtlError se il kernel rifiuta).
LayoutResult apply_layout(const std::function<void(const std::string& staging)>& swap, const std::string& mnt,
                          const std::string& path, uint64_t ino, const std::vector<uint64_t>& order);

// Blocchi fisici del file (FIBMAP), 0 = buco.
std::vector<uint64_t> physical_map(const std::string& path);
// Vero se le pagine di `order` sono gia' su blocchi fisici crescenti.
bool layout_matches(const std::string& path, const std::vector<uint64_t>& order);

} // namespace hfs

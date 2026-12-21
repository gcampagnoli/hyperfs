// Addestramento automatico dei dizionari per partizione: nessun accesso al kernel, solo calcolo.
// Il demone sceglie i file, questo codice li divide in gruppi, addestra un dizionario per gruppo e tiene
// solo quelli che su campioni NON usati per l'addestramento comprimono meglio della soglia.
#pragma once
#include <algorithm>
#include <functional>
#include <string>
#include <vector>
#include "packer.hpp"
#include "resources.hpp"

namespace hfs {

struct TrainCfg {
    unsigned partitions = 4;
    size_t cap = 32768;                    // dimensione massima di un dizionario
    uint64_t budget = 64ull << 20;         // byte letti in tutto per l'addestramento e la verifica
    uint64_t min_part_bytes = 128 << 10;   // sotto questa quantita' una partizione non merita un dizionario
    double min_gain = 3.0;                 // guadagno minimo (%) sui campioni di verifica
    unsigned holdout = 5;                  // un file ogni `holdout` serve alla verifica, non all'addestramento
    unsigned min_files = 6;                // sotto questo numero non si puo' verificare: si salta
};

struct Trained { std::string label; std::vector<uint8_t> dict; double gain = 0; size_t files = 0; uint64_t bytes = 0; int node = -1; };

// Partizionamento NUMA di secondo livello: ogni dizionario (che serve un insieme omogeneo di file) ha un nodo d'origine.
// Greedy sul peso (byte di file serviti): il dizionario piu' pesante al nodo meno carico, cosi' i dati dei file di un
// genere restano su un nodo e i nodi si bilanciano. `load` porta il peso gia' presente (dizionari precedenti).
inline void assign_nodes(std::vector<Trained>& t, unsigned nodes, std::vector<uint64_t>* load = nullptr) {
    if (nodes < 2) return;
    std::vector<uint64_t> own(nodes, 0);
    auto& L = load ? *load : own;
    if (L.size() < nodes) L.resize(nodes, 0);
    std::vector<size_t> ord(t.size());
    for (size_t i = 0; i < ord.size(); i++) ord[i] = i;
    std::stable_sort(ord.begin(), ord.end(), [&](size_t a, size_t b) { return t[a].bytes > t[b].bytes; });
    for (size_t i : ord) {
        unsigned n = (unsigned)(std::min_element(L.begin(), L.begin() + nodes) - L.begin());
        t[i].node = (int)n; L[n] += std::max<uint64_t>(t[i].bytes, 1);
    }
}

// items: file candidati (path, dimensione, genere); read: lettura del contenuto; tick: cortesia verso le applicazioni.
inline std::vector<Trained> train_partitions(const std::vector<res::PartItem>& items, const TrainCfg& cfg, const std::string& base,
                                             const std::function<std::vector<uint8_t>(const std::string&)>& read,
                                             const std::function<void()>& tick, std::vector<std::string>& notes) {
    std::vector<Trained> out;
    auto groups = res::partition(items, std::max(cfg.partitions, 1u));
    uint64_t per = cfg.budget / std::max<size_t>(groups.size(), 1);
    for (size_t g = 0; g < groups.size(); g++) {
        auto& idx = groups[g];
        std::string lab = groups.size() > 1 ? base + "-p" + std::to_string(g + 1) : base;
        std::sort(idx.begin(), idx.end(), [&](size_t a, size_t b) { return items[a].path < items[b].path; });
        uint64_t tot = 0;
        for (auto i : idx) tot += items[i].size;
        if (tot < cfg.min_part_bytes || idx.size() < cfg.min_files) {
            notes.push_back(lab + ": saltata (" + std::to_string(idx.size()) + " file, " + std::to_string(tot) + " byte: troppo pochi)");
            continue;
        }
        size_t stride = tot > per ? (size_t)(tot / per) + 1 : 1;       // si campiona a passo regolare dentro il budget
        std::vector<std::vector<uint8_t>> train, held;
        uint64_t used = 0;
        for (size_t k = 0; k < idx.size(); k += stride) {
            tick();
            std::vector<uint8_t> c;
            try { c = read(items[idx[k]].path); } catch (const std::exception&) { continue; }
            if (c.empty()) continue;
            used += c.size();
            ((k / stride) % cfg.holdout == cfg.holdout - 1 ? held : train).push_back(std::move(c));
        }
        if (train.size() < 4 || held.empty()) { notes.push_back(lab + ": saltata (campioni insufficienti)"); continue; }
        try {
            tick();
            auto d = train_dict(train, cfg.cap);
            tick();
            double gain = dict_gain_pct(d, held);
            if (gain < cfg.min_gain) {
                char b[160]; snprintf(b, sizeof b, "%s: scartato, guadagno %.1f%% sotto la soglia %.1f%%", lab.c_str(), gain, cfg.min_gain);
                notes.push_back(b);
                continue;
            }
            out.push_back({lab, std::move(d), gain, train.size() + held.size(), used});
        } catch (const std::exception& e) { notes.push_back(lab + ": addestramento fallito: " + e.what()); }
    }
    return out;
}

}  // namespace hfs

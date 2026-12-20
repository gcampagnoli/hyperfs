// Gruppi di file simili tramite ipergrafo + dizionari zstd con campioni separati per addestramento e valutazione.
// Il partizionatore e' Mt-KaHyPar (libreria sci-libs/mt-kahypar, preset DETERMINISTIC, obiettivo km1, seme fisso);
// se la libreria manca in compilazione, fallisce o l'ipergrafo e' troppo piccolo si ricade su un partizionatore
// interno (greedy + raffinamento), che resta disponibile anche come confronto (`partition_builtin`).
#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace hfs {

struct Hypergraph {
    int n = 0;                              // vertici = file
    std::vector<std::vector<int>> edges;    // un iperarco per ogni caratteristica condivisa da >= 2 file
};

// Insieme delle `k` caratteristiche (impronte di sequenze di 8 byte) piu' piccole del contenuto.
std::vector<uint64_t> sketch(std::span<const uint8_t> d, size_t k = 64);
Hypergraph build_hypergraph(const std::vector<std::vector<uint64_t>>& sketches);
// Suddivide in `parts` gruppi, ciascuno al massimo ceil(n/parts*(1+eps)); restituisce il gruppo di ogni vertice.
// `used` (se non nullo) riceve il nome del partizionatore usato.
std::vector<int> partition(const Hypergraph& g, int parts, double eps = 0.25, const char** used = nullptr);
std::vector<int> partition_builtin(const Hypergraph& g, int parts, double eps = 0.25);
// Numero di thread di Mt-KaHyPar (da impostare prima del primo uso; predefinito 4).
void set_partition_threads(unsigned n);
// Mt-KaHyPar; lancia std::runtime_error se non disponibile o se la libreria segnala un errore.
std::vector<int> partition_mtkahypar(const Hypergraph& g, int parts, double eps = 0.25);
// Metrica (connettivita' - 1) sommata sugli iperarchi: piu' basso = gruppi piu' coesi.
uint64_t cut_cost(const Hypergraph& g, const std::vector<int>& part, int parts);

struct DictReport {
    int group = 0;
    size_t files = 0, train = 0, eval = 0;
    uint64_t eval_plain = 0, eval_dict = 0;    // byte compressi dei campioni di VALUTAZIONE, senza e con dizionario
    size_t dict_size = 0;
    bool accepted = false;                     // vero se il guadagno sul campione di valutazione supera la soglia
    double gain() const { return eval_plain ? 1.0 - double(eval_dict) / double(eval_plain) : 0.0; }
};

// Addestra sui file di posto pari del gruppo e valuta su quelli di posto dispari.
DictReport train_and_eval(int group, const std::vector<std::vector<uint8_t>>& files, size_t dict_cap = 16384,
                          double min_gain = 0.05);

} // namespace hfs

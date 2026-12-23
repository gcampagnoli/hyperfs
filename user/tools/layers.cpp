// Prototipo OFFLINE del livello di ottimizzazione (R-F36..R-F38, R-F41): non tocca il volume ne' il modulo.
//   1. MinHash/LSH: preselezione dei gruppi simili.
//   2. K-means sferico a mini-lotti: gruppi statistici iniziali.
//   3. Zstd iterativo: ogni chunk va al dizionario che lo comprime meglio, si riaddestra, finche' si risparmia.
//   4. Mt-KaHyPar: regioni fisiche, cosi' un file tocca meno segmenti anche con chunk condivisi.
// La misura e' sui chunk dei file di VERIFICA (uno ogni 5) che non compaiono nell'addestramento.
// uso: hyperfs-layers <cartella> [MiB letti al massimo]
// compilazione: g++ -std=c++23 -O2 -DHFS_HAVE_MTKAHYPAR -Iuser/daemon -Iuser/lib user/tools/layers.cpp \
//               user/daemon/groups.cpp -lzstd -lmtkahypar -o hyperfs-layers
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <unordered_set>
#include "cluster.hpp"
#include "groups.hpp"

namespace fs = std::filesystem;
using namespace hfs::clu;

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "uso: hyperfs-layers <cartella> [MiB]\n"); return 2; }
    size_t limit = (argc > 2 ? std::stoul(argv[2]) : 256) << 20, total = 0;
    std::vector<fs::path> paths;
    for (auto& e : fs::recursive_directory_iterator(argv[1])) if (e.is_regular_file() && !e.is_symlink()) paths.push_back(e.path());
    std::sort(paths.begin(), paths.end());
    std::vector<std::unique_ptr<std::string>> data;
    for (auto& p : paths) {
        std::ifstream in(p, std::ios::binary);
        auto s = std::make_unique<std::string>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        if ((total += s->size()) > limit) break;
        data.push_back(std::move(s));
    }
    std::vector<std::string_view> views;
    std::vector<std::string> keys;
    std::vector<uint64_t> sizes;
    for (size_t f = 0; f < data.size(); f++) {
        views.emplace_back(*data[f]);
        keys.push_back(paths[f].extension().string());
        sizes.push_back(data[f]->size());
    }
    Corpus co = make_corpus(views);
    auto& cs = co.cs;
    auto& files = co.files;
    auto& train = co.train;
    auto& test = co.test;
    uint64_t test_raw = co.test_raw;
    if (!enough(co)) { fprintf(stderr, "corpus troppo piccolo\n"); return 1; }
    printf("corpus: %zu file, %.1f MiB, %zu chunk unici (%zu di addestramento, %zu di verifica, %.1f MiB)\n", data.size(),
           std::min(total, limit) / 1048576.0, cs.size(), train.size(), test.size(), test_raw / 1048576.0);
    printf("%-44s %12s %10s %8s\n", "variante", "verifica", "dizionari", "rapporto");

    auto report = [&](const char* name, const Dicts& ds, const Lsh* lsh) {
        uint64_t n = eval_test(co, ds, lsh);
        printf("%-44s %12llu %10zu %8.3f\n", name, (unsigned long long)n, ds.bytes, (double)test_raw / (n + ds.bytes));
    };

    Dicts none;
    report("zstd senza dizionario", none, nullptr);
    std::vector<int> lab(cs.size(), 0);
    report("un solo dizionario", train_dicts(cs, train, lab, 1), nullptr);

    report("oggi: gruppi per tipo e peso del file", train_dicts(cs, train, labels_by_file(co, keys, sizes), K), nullptr);

    lab = kmeans(cs, train);
    Dicts cur = train_dicts(cs, train, lab, K);
    report("2. k-means", cur, nullptr);

    lab = refine(co, lab, [] {}, [](int round, uint64_t sum) { printf("   giro %d: addestramento + dizionari = %llu byte\n", round, (unsigned long long)sum); });
    cur = train_dicts(cs, train, lab, K);
    report("2+3. k-means + zstd iterativo (tutti i diz.)", cur, nullptr);

    Lsh lsh;
    for (int i : train) lsh.add(cs[i], lab[i]);
    report("1+2+3. con preselezione LSH (4 di 16)", cur, &lsh);
    size_t hit = 0, with = 0;
    for (int i : test) {
        int who;
        best_size(cs[i], cur, nullptr, &who);
        if (who < 0) continue;
        with++;
        auto c = lsh.candidates(cs[i]);
        hit += std::find(c.begin(), c.end(), who) != c.end();
    }
    printf("   LSH: il dizionario migliore e' fra i candidati in %.1f%% dei casi (%zu)\n", with ? 100.0 * hit / with : 0, with);

    // 4. posizione: vertici = chunk, iperarchi = file; i chunk della stessa parte finiscono nella stessa regione
    hfs::Hypergraph g;
    g.n = (int)cs.size();
    for (auto& f : files) {
        std::set<int> u(f.begin(), f.end());
        if (u.size() >= 2) g.edges.emplace_back(u.begin(), u.end());
    }
    int parts = (int)std::clamp<uint64_t>(total >> 20, 2, 256);
    hfs::set_partition_threads(4);
    const char* who = "";
    auto part = hfs::partition(g, parts, 0.1, &who);
    std::vector<int> order(cs.size());
    for (size_t i = 0; i < order.size(); i++) order[i] = (int)i;     // ordine di arrivo (come si scrive oggi)
    auto layout = [&](const std::vector<int>& ord, const char* name) {
        std::vector<uint32_t> seg(cs.size());
        uint64_t off = 0;
        for (int i : ord) { seg[i] = (uint32_t)(off >> 16); off += cs[i].d.size(); }     // segmenti da 64 KiB
        uint64_t touched = 0, jumps = 0;
        for (auto& f : files) {
            std::unordered_set<uint32_t> s;
            for (size_t j = 0; j < f.size(); j++) {
                s.insert(seg[f[j]]);
                if (j && seg[f[j]] != seg[f[j - 1]] && seg[f[j]] != seg[f[j - 1]] + 1) jumps++;
            }
            touched += s.size();
        }
        printf("%-44s segmenti per file %.3f, salti per file %.3f\n", name, (double)touched / files.size(), (double)jumps / files.size());
    };
    layout(order, "4. ordine di arrivo");
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return part[a] < part[b]; });
    char label[96];
    snprintf(label, sizeof label, "4. regioni da %s (%d parti)", who, parts);
    layout(order, label);
    return 0;
}

// Che cosa c'e' in una cartella: tipi dei file e dei tratti codificati al loro interno. Stampa solo totali.
// uso: hyperfs-formats <cartella-plugin> <cartella>   (oppure: <cartella-plugin> - per leggere i percorsi da stdin)
#include <cstdio>
#include <fstream>
#include <iostream>
#include "registry.hpp"

int main(int argc, char** argv) {
    if (argc != 3) { fprintf(stderr, "uso: hyperfs-formats <plugin> <cartella|->\n"); return 2; }
    hfs::fmt::Registry reg;
    for (auto& n : reg.load(argv[1])) fprintf(stderr, "%s\n", n.c_str());
    hfs::fmt::Totals files, parts;
    auto one = [&](const std::string& p) {
        std::ifstream f(p, std::ios::binary);
        if (!f) return;
        std::string s{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
        reg.classify((const uint8_t*)s.data(), s.size(), files, parts);
    };
    if (std::string(argv[2]) == "-") for (std::string p; std::getline(std::cin, p);) one(p);
    else for (auto& e : std::filesystem::recursive_directory_iterator(argv[2])) if (e.is_regular_file() && !e.is_symlink()) one(e.path().string());
    for (auto [title, t] : {std::pair{"file", &files}, std::pair{"tratti decodificati", &parts}}) {
        std::vector<std::pair<std::string, hfs::fmt::Stat>> v(t->begin(), t->end());
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second.bytes > b.second.bytes; });
        printf("%s:\n", title);
        for (auto& [k, s] : v) printf("  %-22s %8llu  %14llu byte\n", k.c_str(), (unsigned long long)s.files, (unsigned long long)s.bytes);
    }
}

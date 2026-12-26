// SPDX-License-Identifier: GPL-2.0-or-later
// hyperfs-mp3 <punto-di-montaggio> [opzioni] <file o cartelle>: la politica MP3 di hyperfsd, a richiesta.
//   --group-mb N   limite di un gruppo (predefinito 2048)    --model auto|on|off
//   --state FILE   appartenenza ai gruppi fra un'esecuzione e l'altra
//   --threads N    thread di compressione (predefinito: meta dei processori)
//   --dry-run      calcola e riferisce, senza modificare
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include "mp3groups.hpp"

int main(int argc, char** argv) try {
    hfs::mp3::Options o;
    std::vector<std::string> arg, files;
    for (int i = 1; i < argc; i++) {
        const std::string s = argv[i];
        if (s == "--group-mb" && i + 1 < argc) o.group_bytes = std::max(1ull, strtoull(argv[++i], nullptr, 0)) << 20;
        else if (s == "--state" && i + 1 < argc) o.state = argv[++i];
        else if (s == "--model" && i + 1 < argc) { const std::string v = argv[++i]; o.model = v == "on" ? 1 : v == "off" ? 0 : -1; }
        else if (s == "--threads" && i + 1 < argc) o.threads = (unsigned)atoi(argv[++i]);
        else if (s == "--dry-run") o.apply = false;
        else arg.push_back(s);
    }
    if (arg.size() < 2) {
        fprintf(stderr, "uso: hyperfs-mp3 <punto-di-montaggio> [--group-mb N] [--model auto|on|off] [--state FILE] [--dry-run] <file o cartelle>\n");
        return 2;
    }
    hfs::Control c(arg[0]);
    for (size_t i = 1; i < arg.size(); i++) {
        if (std::filesystem::is_directory(arg[i])) {
            for (auto& e : std::filesystem::recursive_directory_iterator(arg[i]))
                if (e.is_regular_file()) files.push_back(e.path().string());
        } else {
            files.push_back(arg[i]);
        }
    }
    std::sort(files.begin(), files.end());
    hfs::mp3::Groups g(c, o, [](const std::string& s) { puts(s.c_str()); fflush(stdout); });
    printf("mp3: %zu brani archiviati su %zu file esaminati\n", g.add(files), files.size());
    return 0;
} catch (const std::exception& e) {
    fprintf(stderr, "hyperfs-mp3: %s\n", e.what());
    return 1;
}

// Il modulo non si fida: gruppi base64 alterati devono essere rifiutati e il file restare com'era. Poi quello giusto passa.
// uso: hyperfs-b64reject <montaggio> <file con almeno un allegato base64>
#include <cstdio>
#include <functional>
#include "packer.hpp"

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    hfs::Control c(argv[1]);
    std::string path = argv[2];
    auto content = hfs::read_whole_file(path);
    auto good = hfs::make_pack_plan(content, 3, 0.05, nullptr, false, true);
    size_t at = 0;
    while (at < good.chunks.size() && !good.chunks[at].enc) at++;
    if (at == good.chunks.size()) { fprintf(stderr, "nessun gruppo base64\n"); return 1; }
    uint64_t ino = hfs::Control::ino_of(path);
    int bad = 0;
    auto expect = [&](const char* what, const std::function<void(hfs::PackPlan&)>& spoil) {
        auto p = good;
        spoil(p);
        try {
            c.pack(ino, c.stats(ino).gen, p.chunks, p.data);
            printf("FALLITO: accettato %s\n", what);
            bad++;
        } catch (const hfs::CtlError& e) { printf("rifiutato %s: %s\n", what, e.what()); }
    };
    expect("riga piu' lunga", [&](auto& p) { for (auto& k : p.chunks) if (k.enc) k.enc_width += 4; });
    expect("fine riga scambiato", [&](auto& p) { for (auto& k : p.chunks) if (k.enc) k.enc_eol = 3 - k.enc_eol; });
    expect("riga non multipla di 4", [&](auto& p) { p.chunks[at].enc_width = 61; });
    expect("codec sconosciuto", [&](auto& p) { p.chunks[at].enc = 7; });
    expect("gruppo senza inizio", [&](auto& p) { p.chunks[at].enc_first = 0; });
    expect("chunk di un gruppo dichiarato semplice", [&](auto& p) { p.chunks[at].enc = 0; });
    if (hfs::read_whole_file(path) != content) { printf("FALLITO: il file e' cambiato\n"); return 1; }
    c.pack(ino, c.stats(ino).gen, good.chunks, good.data);
    if (hfs::read_whole_file(path) != content) { printf("FALLITO: contenuto diverso dopo l'archiviazione\n"); return 1; }
    printf("gruppo corretto accettato\n");
    return bad ? 1 : 0;
}

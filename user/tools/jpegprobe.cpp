// Misura quanto renderebbe un dizionario di blocchi DCT condiviso fra i JPEG allegati. Legge percorsi da stdin, stampa
// solo totali; scrive i JPEG distinti in <cartella> (nomi numerici) per le prove con altri codificatori.
// Il costo di un blocco e' la sua codifica con le tabelle Huffman standard (solo coefficienti AC). Un blocco va nel
// dizionario solo se (n-1)*bit - n*riferimento > 0: la somma e' un limite superiore del guadagno.
// compilazione: g++ -std=c++23 -O2 -Iuser/formats user/tools/jpegprobe.cpp -ljpeg -ldl -o hyperfs-jpegprobe
#include <cstdio>
#include <jpeglib.h>
#include <csetjmp>
#include <cmath>
#include <fstream>
#include <iostream>
#include <unordered_map>
#include <unordered_set>
#include "registry.hpp"

struct Err { jpeg_error_mgr m; jmp_buf env; };
static void die(j_common_ptr c) { longjmp(reinterpret_cast<Err*>(c->err)->env, 1); }
static void quiet(j_common_ptr) {}

static int AC_LEN[256];                 // lunghezza del codice Huffman standard (luminanza) per ogni simbolo corsa/taglia
static void load_std_tables() {
    jpeg_compress_struct c{};
    jpeg_error_mgr e;
    c.err = jpeg_std_error(&e);
    jpeg_create_compress(&c);
    c.in_color_space = JCS_RGB;
    c.input_components = 3;
    jpeg_set_defaults(&c);
    const JHUFF_TBL* t = c.ac_huff_tbl_ptrs[0];
    for (int len = 1, k = 0; len <= 16; len++)
        for (int i = 0; i < t->bits[len]; i++) AC_LEN[t->huffval[k++]] = len;
    jpeg_destroy_compress(&c);
}

static const int ZZ[64] = {0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63};

struct Entry { uint32_t n = 0; uint16_t bits = 0, nz = 0; };
static std::unordered_map<uint64_t, Entry> blocks;
static uint64_t total_blocks = 0, total_bits = 0;

static bool analyze(const uint8_t* d, size_t n) {
    jpeg_decompress_struct c{};
    Err e;
    c.err = jpeg_std_error(&e.m);
    e.m.error_exit = die;
    e.m.output_message = quiet;
    if (setjmp(e.env)) { jpeg_destroy_decompress(&c); return false; }
    jpeg_create_decompress(&c);
    jpeg_mem_src(&c, d, n);
    jpeg_read_header(&c, TRUE);
    jvirt_barray_ptr* coef = jpeg_read_coefficients(&c);
    for (int ci = 0; ci < c.num_components; ci++) {
        const jpeg_component_info& comp = c.comp_info[ci];
        for (JDIMENSION y = 0; y < comp.height_in_blocks; y++) {
            JBLOCKARRAY row = c.mem->access_virt_barray((j_common_ptr)&c, coef[ci], y, 1, FALSE);
            for (JDIMENSION x = 0; x < comp.width_in_blocks; x++) {
                const JCOEF* b = row[0][x];
                uint64_t h = 1469598103934665603ull;
                int run = 0, bits = 0, nz = 0;
                for (int k = 1; k < 64; k++) {
                    int v = b[ZZ[k]];
                    h = (h ^ (uint16_t)v) * 1099511628211ull;
                    if (!v) { run++; continue; }
                    while (run > 15) bits += AC_LEN[0xF0], run -= 16;
                    int s = 0;
                    for (unsigned a = v < 0 ? -v : v; a; a >>= 1) s++;
                    bits += AC_LEN[(run << 4 | s) & 255] + s;
                    run = 0, nz++;
                }
                if (run) bits += AC_LEN[0];
                auto& en = blocks[h];
                en.n++, en.bits = bits, en.nz = nz;
                total_blocks++, total_bits += bits;
            }
        }
    }
    jpeg_finish_decompress(&c);
    jpeg_destroy_decompress(&c);
    return true;
}

int main(int argc, char** argv) {
    if (argc != 2) { fprintf(stderr, "uso: hyperfs-jpegprobe <cartella-dei-jpeg> < percorsi\n"); return 2; }
    load_std_tables();
    hfs::fmt::Registry reg;
    std::unordered_set<std::string> seen;
    size_t found = 0, found_bytes = 0, uniq = 0, uniq_bytes = 0, bad = 0;
    std::string path;
    while (std::getline(std::cin, path)) {
        std::ifstream f(path, std::ios::binary);
        if (!f) continue;
        std::string s{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
        auto take = [&](const hfs_fmt_part& p) {
            if (p.data_len < 4 || memcmp(p.data, "\xff\xd8\xff", 3)) return;
            found++, found_bytes += p.data_len;
            if (!seen.emplace((const char*)p.data, p.data_len).second) return;
            if (!analyze(p.data, p.data_len)) { bad++; return; }
            if (std::string_view(argv[1]) != "-")
                std::ofstream(std::string(argv[1]) + "/" + std::to_string(uniq) + ".jpg", std::ios::binary).write((const char*)p.data, p.data_len);
            uniq++, uniq_bytes += p.data_len;
        };
        if (s.size() > 3 && !memcmp(s.data(), "\xff\xd8\xff", 3)) {      // il file e' gia' un JPEG
            hfs_fmt_part whole{0, s.size(), (const uint8_t*)s.data(), s.size(), {0, 0}};
            take(whole);
        } else reg.verified_parts((const uint8_t*)s.data(), s.size(), take);
    }
    printf("JPEG %zu (%zu byte); distinti %zu (%zu byte); illeggibili %zu\n", found, found_bytes, uniq, uniq_bytes, bad);
    if (!total_blocks) return 0;
    size_t shared = 0;
    for (auto& [h, e] : blocks) shared += e.n > 1;
    double ref = std::ceil(std::log2((double)std::max<size_t>(shared, 2)));
    double gain = 0;
    uint64_t dict = 0, refs = 0, rich = 0, rich_rep = 0;
    for (auto& [h, e] : blocks) {
        if (e.nz >= 6) rich += e.n, rich_rep += e.n - 1;
        double g = double(e.n - 1) * e.bits - double(e.n) * ref;
        if (g > 0) gain += g, dict++, refs += e.n;
    }
    printf("blocchi 8x8: %llu, distinti %zu; bit AC medi per blocco %.1f; AC stimati %.1f MB\n", (unsigned long long)total_blocks, blocks.size(),
           (double)total_bits / total_blocks, total_bits / 8e6);
    printf("blocchi con almeno 6 coefficienti: %llu, ripetuti %.3f%%\n", (unsigned long long)rich, rich ? 100.0 * rich_rep / rich : 0);
    printf("dizionario: %llu voci usate da %llu blocchi, riferimento %.0f bit; guadagno massimo %.2f MB = %.2f%% dei JPEG distinti\n",
           (unsigned long long)dict, (unsigned long long)refs, ref, gain / 8e6, 100.0 * gain / 8 / uniq_bytes);
}

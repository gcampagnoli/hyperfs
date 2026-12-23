// Misura, fuori dal volume, quanto renderebbe decodificare il base64 prima di tagliare e comprimere.
// Legge da stdin un percorso per riga; stampa soltanto totali. Stesso taglio e stessa soglia di pack_file
// (FastCDC, zstd 3, grezzo se si guadagna meno del 5 %). Un blocco si decodifica solo se ricodificandolo
// (stessa larghezza di riga, stesso fine riga) si riottengono gli stessi byte.
// compilazione: g++ -std=c++23 -O2 -Iuser/daemon user/tools/b64probe.cpp -lzstd -o hyperfs-b64probe
#include <zstd.h>
#include <array>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>
#include "fastcdc.hpp"

static const char ABC[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static std::array<int, 256> REV = [] {
    std::array<int, 256> r;
    r.fill(-1);
    for (int i = 0; i < 64; i++) r[(unsigned char)ABC[i]] = i;
    return r;
}();

// Riga base64 che comincia in p: lunghezza senza fine riga e lunghezza del fine riga (0 = non e' una riga valida).
struct Line { size_t len = 0, eol = 0, pad = 0; };
static Line line_at(std::string_view s, size_t p) {
    Line l;
    size_t i = p;
    while (i < s.size() && REV[(unsigned char)s[i]] >= 0) i++;
    while (i < s.size() && s[i] == '=' && l.pad < 2) i++, l.pad++;
    l.len = i - p;
    if (i < s.size() && s[i] == '\n') l.eol = 1;
    else if (i + 1 < s.size() && s[i] == '\r' && s[i + 1] == '\n') l.eol = 2;
    if (!l.len || l.len % 4) l.eol = 0;
    return l;
}

static void decode(std::string_view in, std::string& out) {
    unsigned acc = 0;
    int bits = 0;
    for (unsigned char c : in) {
        if (REV[c] < 0) continue;
        acc = acc << 6 | REV[c];
        if ((bits += 6) >= 8) out += (char)(acc >> (bits -= 8));
    }
}

static std::string encode(std::string_view d, size_t width, std::string_view eol) {
    std::string e;
    for (size_t i = 0; i < d.size(); i += 3) {
        unsigned n = (unsigned char)d[i] << 16;
        if (i + 1 < d.size()) n |= (unsigned char)d[i + 1] << 8;
        if (i + 2 < d.size()) n |= (unsigned char)d[i + 2];
        e += ABC[n >> 18];
        e += ABC[n >> 12 & 63];
        e += i + 1 < d.size() ? ABC[n >> 6 & 63] : '=';
        e += i + 2 < d.size() ? ABC[n & 63] : '=';
    }
    std::string out;
    for (size_t i = 0; i < e.size(); i += width) out.append(e, i, width), out += eol;
    return out;
}

struct Store {
    std::unordered_set<std::string> seen;
    size_t refs = 0, unique = 0, stored = 0;
    ZSTD_CCtx* cc = ZSTD_createCCtx();
    std::vector<char> tmp;
    void add(std::string_view d) {
        for (auto c : hfs::cdc::split({(const uint8_t*)d.data(), d.size()})) {
            refs++;
            auto [it, fresh] = seen.emplace(d.substr(c.off, c.len));
            if (!fresh) continue;
            unique += c.len;
            tmp.resize(ZSTD_compressBound(c.len));
            size_t n = ZSTD_compressCCtx(cc, tmp.data(), tmp.size(), it->data(), c.len, 3);
            stored += !ZSTD_isError(n) && n <= c.len * 0.95 ? n : c.len;
        }
    }
};

int main() {
    Store now, dec;
    size_t files = 0, total = 0, in_blocks = 0, decoded = 0, blocks = 0, refused = 0;
    std::string path, bin, text;
    while (std::getline(std::cin, path)) {
        std::ifstream f(path, std::ios::binary);
        if (!f) continue;
        std::string s{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
        files++;
        total += s.size();
        now.add(s);
        text.clear();
        size_t p = 0, kept = 0;
        while (p < s.size()) {
            Line first = line_at(s, p);
            if (first.eol && first.len >= 60 && !first.pad) {
                size_t end = p, step = first.len + first.eol;
                for (;;) {
                    Line l = line_at(s, end);
                    if (l.eol != first.eol || l.len > first.len) break;
                    end += l.len + l.eol;
                    if (l.len < first.len || l.pad) break;      // ultima riga
                }
                if (end - p >= 1024 + step) {
                    std::string_view src(s.data() + p, end - p);
                    bin.clear();
                    decode(src, bin);
                    if (encode(bin, first.len, first.eol == 1 ? "\n" : "\r\n") == src) {
                        text.append(s, kept, p - kept);
                        dec.add(bin);
                        blocks++, in_blocks += src.size(), decoded += bin.size();
                        kept = p = end;
                        continue;
                    }
                    refused++;
                }
                p = end;
                continue;
            }
            size_t nl = s.find('\n', p);
            p = nl == std::string::npos ? s.size() : nl + 1;
        }
        text.append(s, kept, std::string::npos);
        dec.add(text);
    }
    printf("file %zu, byte %zu\n", files, total);
    printf("blocchi decodificati %zu (rifiutati %zu): %zu byte di base64 (%.1f%%) -> %zu byte\n", blocks, refused, in_blocks,
           total ? 100.0 * in_blocks / total : 0, decoded);
    for (auto [name, st] : {std::pair{"come oggi", &now}, std::pair{"decodificato", &dec}})
        printf("%-13s riferimenti %zu, chunk unici %zu, byte unici %zu, memorizzati %zu\n", name, st->refs, st->seen.size(), st->unique, st->stored);
    // costo dei metadati, uguale criterio per i due: 64 byte per chunk unico, 16 per riferimento, 16 per blocco decodificato
    size_t a = now.stored + 64 * now.seen.size() + 16 * now.refs, b = dec.stored + 64 * dec.seen.size() + 16 * (dec.refs + blocks);
    printf("con i metadati stimati: %zu -> %zu byte (%+.1f%%)\n", a, b, 100.0 * ((double)b / a - 1));
}

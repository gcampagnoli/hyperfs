// Codec base64 (integrato): tratti a righe di larghezza costante, decodificati solo se la ricodifica li restituisce identici.
// recipe[0] = larghezza della riga, recipe[1] = lunghezza del fine riga (1 = LF, 2 = CRLF).
#pragma once
#include <array>
#include <cstring>
#include <string>
#include <string_view>
#include "hfs_format_plugin.h"

namespace hfs::fmt::b64 {

inline constexpr char ABC[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
inline constexpr auto REV = [] {
    std::array<int, 256> r{};
    for (auto& x : r) x = -1;
    for (int i = 0; i < 64; i++) r[(unsigned char)ABC[i]] = i;
    return r;
}();
constexpr size_t MIN_BYTES = 1024;       // sotto, la voce costerebbe piu' di quanto rende
constexpr uint32_t MIN_WIDTH = 60, MAX_WIDTH = 4096;

struct Line { size_t len = 0, eol = 0, pad = 0; };
inline Line line_at(std::string_view s, size_t p) {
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

inline void decode(std::string_view in, std::string& out) {
    unsigned acc = 0;
    int bits = 0;
    for (unsigned char c : in) {
        if (REV[c] < 0) continue;
        acc = acc << 6 | REV[c];
        if ((bits += 6) >= 8) out += (char)(acc >> (bits -= 8));
    }
}

inline size_t encoded_size(size_t n, size_t width, size_t eol) {
    size_t e = (n + 2) / 3 * 4;
    return e + (e + width - 1) / width * eol;
}

inline size_t join(const uint8_t* d, size_t n, const uint32_t recipe[2], uint8_t* out, size_t cap) {
    const size_t width = recipe[0], eol = recipe[1];
    if (!width || width % 4 || width > MAX_WIDTH || eol < 1 || eol > 2 || !n || encoded_size(n, width, eol) > cap) return 0;
    size_t o = 0, col = 0;
    auto put = [&](char c) {
        out[o++] = (uint8_t)c;
        if (++col == width) { if (eol == 2) out[o++] = '\r'; out[o++] = '\n'; col = 0; }
    };
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = d[i] << 16;
        if (i + 1 < n) v |= d[i + 1] << 8;
        if (i + 2 < n) v |= d[i + 2];
        put(ABC[v >> 18]);
        put(ABC[v >> 12 & 63]);
        put(i + 1 < n ? ABC[v >> 6 & 63] : '=');
        put(i + 2 < n ? ABC[v & 63] : '=');
    }
    if (col) { if (eol == 2) out[o++] = '\r'; out[o++] = '\n'; }
    return o;
}

inline void split(const uint8_t* data, size_t n, void (*emit)(void*, const hfs_fmt_part*), void* ctx) {
    std::string_view s((const char*)data, n);
    std::string bin;
    size_t p = 0;
    while (p < s.size()) {
        Line first = line_at(s, p);
        if (first.eol && first.len >= MIN_WIDTH && first.len <= MAX_WIDTH && !first.pad) {
            size_t end = p;
            for (;;) {
                Line l = line_at(s, end);
                if (l.eol != first.eol || l.len > first.len) break;
                end += l.len + l.eol;
                if (l.len < first.len || l.pad) break;      // ultima riga
            }
            if (end - p >= MIN_BYTES + first.len + first.eol) {
                bin.clear();
                decode(s.substr(p, end - p), bin);
                hfs_fmt_part part{p, end - p, (const uint8_t*)bin.data(), bin.size(), {(uint32_t)first.len, (uint32_t)first.eol}};
                emit(ctx, &part);
            }
            p = end;
            continue;
        }
        size_t nl = s.find('\n', p);
        p = nl == std::string_view::npos ? s.size() : nl + 1;
    }
}

inline int probe(const uint8_t*, size_t, const char**) { return 0; }       // si applica al contenuto, non all'intestazione

inline const hfs_fmt_plugin PLUGIN = {HFS_FMT_ABI, "base64", 1, probe, split, join};

}  // namespace hfs::fmt::b64

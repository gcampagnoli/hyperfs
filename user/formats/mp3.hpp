// Riconoscimento MP3 (MPEG audio layer III): etichetta ID3v2 e/o almeno tre frame consecutivi coerenti.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace hfs::fmt::mp3 {

// Lunghezza del frame che comincia in d (4 byte), 0 se l'intestazione non e' un frame layer III valido.
inline size_t frame_len(const uint8_t* d) {
    static const int BR1[16] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
    static const int BR2[16] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};
    static const int SR[3] = {44100, 48000, 32000};
    if (d[0] != 0xff || (d[1] & 0xe0) != 0xe0) return 0;
    int ver = d[1] >> 3 & 3, layer = d[1] >> 1 & 3, br = d[2] >> 4, sr = d[2] >> 2 & 3, pad = d[2] >> 1 & 1;
    if (ver == 1 || layer != 1 || sr == 3) return 0;
    int kbit = (ver == 3 ? BR1 : BR2)[br];
    if (!kbit) return 0;                                    // indice 15 e "formato libero" non si accettano
    int hz = SR[sr] >> (ver == 3 ? 0 : ver == 2 ? 1 : 2);
    return (size_t)((ver == 3 ? 144 : 72) * kbit * 1000 / hz + pad);
}

// Byte occupati dall'etichetta ID3v2 in testa, 0 se non c'e'.
inline size_t id3_len(const uint8_t* d, size_t n) {
    if (n < 10 || std::memcmp(d, "ID3", 3) || d[3] < 2 || d[3] > 4 || d[4] == 0xff || (d[6] | d[7] | d[8] | d[9]) & 0x80) return 0;
    return 10 + ((size_t)d[6] << 21 | (size_t)d[7] << 14 | (size_t)d[8] << 7 | d[9]) + (d[5] & 0x10 ? 10 : 0);
}

// Frame consecutivi a partire da p, con la stessa versione e frequenza di campionamento; si ferma a 'want'.
inline int frames(const uint8_t* d, size_t n, size_t p, int want) {
    int k = 0;
    uint8_t v = 0, f = 0;
    while (k < want && p + 4 <= n) {
        size_t len = frame_len(d + p);
        if (!len || (k && ((d[p + 1] & 0xfe) != v || (d[p + 2] & 0x0c) != f))) break;
        v = d[p + 1] & 0xfe, f = d[p + 2] & 0x0c;
        p += len, k++;
    }
    return k;
}

inline int probe(const uint8_t* d, size_t n, const char** type) {
    size_t tag = id3_len(d, n);
    if (tag) {
        if (tag + 4 > n) { *type = "mp3"; return 70; }      // etichetta lunga (copertina): i frame sono oltre la testa
        while (tag < n && !d[tag]) tag++;                   // riempimento dopo l'etichetta
        if (!frames(d, n, tag, 1)) return 0;                // ID3 davanti a un altro formato
        *type = "mp3";
        return 95;
    }
    if (n < 4 || frames(d, n, 0, 3) < 3) return 0;
    *type = "mp3";
    return 85;
}

}  // namespace hfs::fmt::mp3

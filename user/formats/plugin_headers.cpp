// Plugin di solo riconoscimento per i formati comuni, dalle firme di intestazione.
#include <cstring>
#include "hfs_format_plugin.h"

namespace {
struct Sig { const char* type; size_t off, len; const char* bytes; };
const Sig SIGS[] = {
    {"jpeg", 0, 3, "\xff\xd8\xff"}, {"png", 0, 8, "\x89PNG\r\n\x1a\n"}, {"gif", 0, 4, "GIF8"}, {"pdf", 0, 5, "%PDF-"},
    {"zip/office", 0, 4, "PK\x03\x04"}, {"gzip", 0, 2, "\x1f\x8b"}, {"7z", 0, 6, "7z\xbc\xaf\x27\x1c"}, {"rar", 0, 4, "Rar!"},
    {"mp4/mov", 4, 4, "ftyp"}, {"tiff", 0, 4, "II*\0"}, {"tiff", 0, 4, "MM\0*"}, {"ole (doc/xls/msg)", 0, 8, "\xd0\xcf\x11\xe0\xa1\xb1\x1a\xe1"},
    {"webp/avi/wav", 0, 4, "RIFF"}, {"elf", 0, 4, "\x7f" "ELF"}, {"eseguibile windows", 0, 2, "MZ"},
    {"bmp", 0, 2, "BM"}, {"sqlite", 0, 16, "SQLite format 3"}, {"postscript", 0, 2, "%!"}, {"rtf", 0, 5, "{\\rtf"},
    {"posta", 0, 12, "Return-Path:"}, {"posta", 0, 9, "Received:"}, {"posta", 0, 13, "Delivered-To:"}, {"posta", 0, 13, "MIME-Version:"},
    {"posta", 0, 5, "From "},
};
int probe(const uint8_t* d, size_t n, const char** type) {
    for (const auto& s : SIGS)
        if (n >= s.off + s.len && !std::memcmp(d + s.off, s.bytes, s.len)) { *type = s.type; return s.len >= 4 ? 90 : 60; }
    return 0;
}
const hfs_fmt_plugin P = {HFS_FMT_ABI, "headers", 0, probe, nullptr, nullptr};
}
extern "C" const hfs_fmt_plugin* hfs_format_plugin(void) { return &P; }

// Flussi JPEG dentro un PDF: solo quelli scritti tali e quali (DCTDecode come unico filtro), cioè un "stream"
// il cui contenuto comincia con FF D8 FF. Il resto del PDF si conserva byte per byte e non si interpreta.
// Un file che è già un JPEG conta come un unico flusso.
#pragma once
#include <string_view>

static std::vector<std::pair<size_t, size_t>> pdf_jpegs(const Bytes& d) {        // (inizio, lunghezza)
    std::vector<std::pair<size_t, size_t>> out;
    std::string_view s((const char*)d.data(), d.size());
    auto jpeg_at = [&](size_t a) { return a + 3 <= s.size() && d[a] == 0xff && d[a + 1] == 0xd8 && d[a + 2] == 0xff; };
    if (jpeg_at(0)) return {{0, d.size()}};
    if (!s.starts_with("%PDF-")) return out;
    for (size_t p = 0; (p = s.find("stream", p)) != s.npos;) {
        size_t a = p + 6; p = a;
        if (a < s.size() && s[a] == '\r') a++;
        if (a >= s.size() || s[a] != '\n') continue;
        a++; if (!jpeg_at(a)) continue;
        size_t e = s.find("endstream", a); if (e == s.npos) break;
        size_t end = s.substr(a, e - a).rfind("\xff\xd9"); if (end == s.npos) continue;
        out.push_back({a, end + 2}); p = e + 9;
    }
    return out;
}

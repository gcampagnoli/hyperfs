// hyperfs-dictstat: statistiche sui dizionari zstd persistiti.
//   hyperfs-dictstat <immagine|punto-di-montaggio> [--sample N] [--suggest] [--json]
// Su un'immagine legge direttamente il volume (sola lettura, nessun modulo); su un volume montato usa gli ioctl
// (richiede CAP_SYS_ADMIN). Per ogni dizionario riporta quanti chunk lo usano, lo spazio che fa risparmiare
// (misurato ricomprimendo senza dizionario un campione dei suoi chunk) e se conviene tenerlo. Con --suggest addestra
// un dizionario di prova sui chunk compressi senza dizionario e stima il guadagno su campioni di valutazione distinti.
#include <sys/stat.h>
#include <zdict.h>
#include <zstd.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include "hyperfs.hpp"
#include "hyperfs_ctl.hpp"

using namespace hfs;

struct Ch { uint64_t id; uint32_t raw, comp, refs; uint16_t dict; uint8_t codec; };
struct Di { uint32_t id, size, refs, zdict_id, nblocks; uint64_t created_s; std::string label; };

struct Source {
    virtual ~Source() = default;
    virtual std::vector<Ch> chunks() = 0;
    virtual std::vector<Di> dicts() = 0;
    virtual std::vector<uint8_t> dict_bytes(uint32_t id) = 0;
    virtual std::vector<uint8_t> raw(uint64_t id) = 0;
};

struct ImageSource : Source {
    Image img; Reader r;
    explicit ImageSource(const std::string& p) : img(p), r(img) {}
    std::vector<Ch> chunks() override {
        std::vector<Ch> v;
        r.scan(Key{HFS_CHUNK_OBJ, HFS_CHUNK_ITEM, 0}, [&](const Key& k, std::span<const u8> d) {
            if (k.objectid != HFS_CHUNK_OBJ || k.type != HFS_CHUNK_ITEM) return false;
            if (d.size() == sizeof(hfs_chunk_item)) { hfs_chunk_item c; std::memcpy(&c, d.data(), sizeof c); v.push_back({k.offset, c.raw_len, c.comp_len, c.refs, c.dict_id, c.codec}); }
            return true;
        });
        return v;
    }
    std::vector<Di> dicts() override {
        std::vector<Di> v;
        r.scan(Key{HFS_CHUNK_OBJ, HFS_DICT_ITEM, 0}, [&](const Key& k, std::span<const u8> d) {
            if (k.objectid != HFS_CHUNK_OBJ || k.type != HFS_DICT_ITEM) return k.objectid == HFS_CHUNK_OBJ && k.type < HFS_DICT_ITEM;
            if (d.size() == sizeof(hfs_dict_item)) { hfs_dict_item x; std::memcpy(&x, d.data(), sizeof x); v.push_back({(uint32_t)k.offset, x.size, x.refs, x.zdict_id, x.nblocks, x.created_ns / 1000000000, std::string((const char*)x.label, strnlen((const char*)x.label, 24))}); }
            return true;
        });
        return v;
    }
    std::vector<uint8_t> dict_bytes(uint32_t id) override { return r.read_dict(id); }
    std::vector<uint8_t> raw(uint64_t id) override { return r.read_chunk(id); }
};

struct MountSource : Source {
    Control c;
    explicit MountSource(const std::string& p) : c(p) {}
    std::vector<Ch> chunks() override {
        std::vector<Ch> v; uint64_t since = 0;
        do { for (auto& x : c.chunk_list(since)) v.push_back({x.id, x.raw_len, x.comp_len, x.refs, x.dict_id, x.codec}); } while (since);
        return v;
    }
    std::vector<Di> dicts() override {
        std::vector<Di> v;
        for (auto& d : c.dict_list()) if (d.zdict_id != HFS_MODEL_MAGIC) v.push_back({d.id, d.size, d.refs, d.zdict_id, d.nblocks, d.created_ns / 1000000000, std::string((const char*)d.label, strnlen((const char*)d.label, 24))});
        return v;
    }
    std::vector<uint8_t> dict_bytes(uint32_t id) override { return c.dict_read(id); }
    std::vector<uint8_t> raw(uint64_t id) override { return c.chunk_read(id); }
};

static size_t zsize(const std::vector<uint8_t>& raw, int level = 3) {
    std::vector<uint8_t> z(ZSTD_compressBound(raw.size()));
    size_t n = ZSTD_compress(z.data(), z.size(), raw.data(), raw.size(), level);
    return ZSTD_isError(n) ? raw.size() : n;
}
static std::string human(double b) {
    char t[32]; const char* u[] = {"B", "KiB", "MiB", "GiB"}; int i = 0;
    while (b >= 1024 && i < 3) { b /= 1024; i++; }
    snprintf(t, sizeof t, i ? "%.1f %s" : "%.0f %s", b, u[i]); return t;
}
static std::string age(uint64_t created) {
    if (!created) return "?";
    long d = (long)time(nullptr) - (long)created;
    char t[32];
    if (d < 0) d = 0;
    if (d < 3600) snprintf(t, sizeof t, "%ld min", d / 60);
    else if (d < 86400) snprintf(t, sizeof t, "%ld h", d / 3600);
    else snprintf(t, sizeof t, "%ld giorni", d / 86400);
    return t;
}

int main(int argc, char** argv) try {
    std::string target; unsigned sample = 200; bool suggest = false, json = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--sample" && i + 1 < argc) sample = (unsigned)atoi(argv[++i]);
        else if (a == "--suggest") suggest = true;
        else if (a == "--json") json = true;
        else if (a.rfind("--", 0) == 0) { fprintf(stderr, "opzione sconosciuta: %s\n", a.c_str()); return 2; }
        else target = a;
    }
    if (target.empty()) {
        fprintf(stderr, "uso: hyperfs-dictstat <immagine|punto-di-montaggio> [--sample N] [--suggest] [--json]\n");
        return 2;
    }
    struct stat st;
    if (stat(target.c_str(), &st) < 0) { perror(target.c_str()); return 1; }
    std::unique_ptr<Source> src;
    if (S_ISDIR(st.st_mode)) src = std::make_unique<MountSource>(target); else src = std::make_unique<ImageSource>(target);

    auto chunks = src->chunks();
    auto dicts = src->dicts();
    struct Agg { uint64_t n = 0, refs = 0, raw = 0, comp = 0, srefs = 0; };
    std::map<uint32_t, Agg> per;                    // 0 = senza dizionario (zstd), 0xffffffff = grezzi
    for (auto& c : chunks) {
        Agg& a = per[c.codec == HFS_CODEC_RAW ? 0xffffffffu : c.dict];
        a.n++; a.refs += c.refs; a.raw += c.raw; a.comp += c.comp; a.srefs += (uint64_t)c.raw * c.refs;
    }
    // stima del risparmio: un campione regolare dei chunk di ogni dizionario, ricompresso senza dizionario
    struct Est { double with = 0, without = 0; unsigned n = 0; };
    std::map<uint32_t, Est> est;
    for (auto& d : dicts) {
        std::vector<const Ch*> mine;
        for (auto& c : chunks) if (c.dict == d.id && c.codec == HFS_CODEC_ZSTD) mine.push_back(&c);
        size_t step = std::max<size_t>(1, mine.size() / std::max(1u, sample));
        Est& e = est[d.id];
        for (size_t i = 0; i < mine.size() && e.n < sample; i += step) {
            e.with += mine[i]->comp; e.without += zsize(src->raw(mine[i]->id)); e.n++;
        }
    }
    uint64_t tot_raw = 0, tot_comp = 0;
    for (auto& [k, a] : per) { tot_raw += a.raw; tot_comp += a.comp; }
    uint64_t dict_total = 0; for (auto& d : dicts) dict_total += d.size;

    if (json) {
        printf("{\"chunks\":%zu,\"raw\":%llu,\"stored\":%llu,\"dict_bytes\":%llu,\"dicts\":[", chunks.size(), (unsigned long long)tot_raw, (unsigned long long)tot_comp, (unsigned long long)dict_total);
        for (size_t i = 0; i < dicts.size(); i++) {
            auto& d = dicts[i]; auto& a = per[d.id]; auto& e = est[d.id];
            double gain = e.without ? 1.0 - e.with / e.without : 0;
            printf("%s{\"id\":%u,\"size\":%u,\"label\":\"%s\",\"chunks\":%llu,\"refs\":%u,\"stored\":%llu,\"gain\":%.4f,\"saved_est\":%.0f}", i ? "," : "", d.id, d.size, d.label.c_str(),
                   (unsigned long long)a.n, d.refs, (unsigned long long)a.comp, gain, e.without ? (e.without - e.with) * (double)a.n / e.n : 0.0);
        }
        printf("]}\n");
        return 0;
    }
    printf("volume: %s (%s)\n", target.c_str(), S_ISDIR(st.st_mode) ? "montato" : "immagine");
    printf("chunk %zu: %s decompressi, %s memorizzati (rapporto %.2f), dizionari %zu (%s)\n", chunks.size(), human((double)tot_raw).c_str(),
           human((double)tot_comp).c_str(), tot_comp ? (double)tot_raw / tot_comp : 0.0, dicts.size(), human((double)dict_total).c_str());
    auto line = [&](const char* name, const Agg& a) {
        printf("  %-22s chunk %8llu  riferimenti %9llu  %10s -> %10s  (%.2f)\n", name, (unsigned long long)a.n, (unsigned long long)a.refs,
               human((double)a.raw).c_str(), human((double)a.comp).c_str(), a.comp ? (double)a.raw / a.comp : 0.0);
    };
    printf("\ncodifica\n");
    if (per.count(0)) line("zstd senza dizionario", per[0]);
    if (per.count(0xffffffffu)) line("grezzi (incomprimibili)", per[0xffffffffu]);
    if (dicts.empty()) printf("\nnessun dizionario persistito\n");
    double net = 0;
    for (auto& d : dicts) {
        auto& a = per[d.id]; auto& e = est[d.id];
        double gain = e.without ? 1.0 - e.with / e.without : 0.0;
        double saved = e.n ? (e.without - e.with) * (double)a.n / e.n : 0.0;
        net += saved - d.size;
        printf("\ndizionario %u '%s'  (DictID zstd %u, creato %s fa)\n", d.id, d.label.c_str(), d.zdict_id, age(d.created_s).c_str());
        printf("  dimensione %s   chunk %llu (contatore del volume %u)   byte memorizzati %s su %s\n", human(d.size).c_str(), (unsigned long long)a.n, d.refs,
               human((double)a.comp).c_str(), human((double)a.raw).c_str());
        if (!a.n) printf("  INUTILIZZATO: nessun chunk lo usa, si puo' eliminare (hyperfs-ctl <mnt> dict-del %u)\n", d.id);
        else if (!e.n) printf("  nessun campione comprimibile\n");
        else {
            printf("  senza dizionario i %u chunk campionati occuperebbero %s invece di %s: guadagno %.1f%%, risparmio stimato sul volume %s\n", e.n,
                   human(e.without).c_str(), human(e.with).c_str(), gain * 100, human(saved).c_str());
            if (gain < 0.03) printf("  POCO UTILE (< 3%%): candidato all'eliminazione dopo `recompress` dei suoi chunk\n");
        }
    }
    if (!dicts.empty()) printf("\nrisparmio netto stimato dei dizionari (al netto della loro dimensione): %s\n", human(net).c_str());

    if (suggest) {
        std::vector<const Ch*> pool;
        for (auto& c : chunks) if (c.codec == HFS_CODEC_ZSTD && c.dict == 0) pool.push_back(&c);
        printf("\nproposta: chunk zstd senza dizionario %zu\n", pool.size());
        if (pool.size() < 64) { printf("  troppo pochi per addestrare un dizionario\n"); return 0; }
        size_t cap = 4000;                                  // campioni complessivi
        size_t step = std::max<size_t>(1, pool.size() / cap);
        std::vector<uint8_t> samples; std::vector<size_t> sizes;
        std::vector<std::vector<uint8_t>> evalset; double eval_plain = 0; size_t k = 0;
        for (size_t i = 0; i < pool.size(); i += step, k++) {
            auto raw = src->raw(pool[i]->id);
            if (k % 2 == 0 && samples.size() < (16u << 20)) { samples.insert(samples.end(), raw.begin(), raw.end()); sizes.push_back(raw.size()); }
            else if (evalset.size() < 400) { eval_plain += zsize(raw); evalset.push_back(std::move(raw)); }
        }
        std::vector<uint8_t> dict(32768);
        size_t n = ZDICT_trainFromBuffer(dict.data(), dict.size(), samples.data(), sizes.data(), (unsigned)sizes.size());
        if (ZDICT_isError(n)) { printf("  addestramento fallito: %s\n", ZDICT_getErrorName(n)); return 0; }
        dict.resize(n);
        ZSTD_CDict* cd = ZSTD_createCDict(dict.data(), dict.size(), 3);
        double with = 0;
        for (auto& r : evalset) {
            std::vector<uint8_t> z(ZSTD_compressBound(r.size()));
            size_t m = ZSTD_compress_usingCDict(ZSTD_createCCtx(), z.data(), z.size(), r.data(), r.size(), cd);
            with += ZSTD_isError(m) ? r.size() : m;
        }
        ZSTD_freeCDict(cd);
        double gain = eval_plain ? 1.0 - with / eval_plain : 0;
        double poolbytes = 0; for (auto* c : pool) poolbytes += c->comp;
        printf("  dizionario di prova %s addestrato su %zu campioni; su %zu chunk di valutazione (non usati per l'addestramento): %s -> %s, guadagno %.1f%%\n",
               human((double)n).c_str(), sizes.size(), evalset.size(), human(eval_plain).c_str(), human(with).c_str(), gain * 100);
        printf("  risparmio stimato se applicato a tutti i chunk senza dizionario: %s (costo del dizionario %s)\n", human(poolbytes * gain).c_str(), human((double)n).c_str());
        printf("  %s\n", gain >= 0.05 ? "CONVIENE: hyperfs-ctl <mnt> dict-train <etichetta> <file...> poi recompress" : "non conviene (guadagno sotto il 5%)");
    }
    return 0;
} catch (const std::exception& e) {
    fprintf(stderr, "hyperfs-dictstat: %s\n", e.what());
    return 1;
}

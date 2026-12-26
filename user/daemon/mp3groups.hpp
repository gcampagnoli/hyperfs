// SPDX-License-Identifier: GPL-2.0-or-later
// HyperFS: la politica per gli MP3, usata da hyperfsd e da hyperfs-mp3.
//   1. di ogni brano nuovo si calcolano le caratteristiche dell'audio (mp3audio.hpp);
//   2. va nel gruppo col modello piu' vicino; senza modelli i brani nuovi formano un gruppo solo;
//   3. un gruppo che supera il limite si divide con Mt-KaHyPar sull'ipergrafo dei vicini piu' simili, e i suoi brani si
//      riarchiviano con i modelli nuovi;
//   4. un modello si crea solo se quanto fa risparmiare supera lo spazio che occupa.
// L'appartenenza ai gruppi sta in un file di stato (una riga per brano); tutto il resto e' nel volume.
#pragma once
#include <sys/stat.h>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <thread>
#include "groups.hpp"
#include "mp3audio.hpp"
#include "packer.hpp"

namespace hfs::mp3 {

struct Options {
    uint64_t group_bytes = 2048ull << 20;     // oltre, il gruppo si divide
    unsigned knn = 6, threads = 0;
    bool apply = true;                        // false: si calcola e si riferisce soltanto
    int model = -1;                           // -1 se conviene, 0 mai, 1 sempre
    std::string state;                        // file di stato ("" = in memoria)
};

struct Track { uint64_t ino = 0, size = 0; uint32_t model = 0; Features f{}; std::string path; };

class Groups {
public:
    using Log = std::function<void(const std::string&)>;
    Groups(const Control& c, Options o, Log log) : c_(c), o_(std::move(o)), log_(std::move(log)) { load(); }

    bool known(uint64_t ino) const { return tracks_.count(ino); }

    // Archivia i file indicati (PLAIN, non aperti) che risultano MP3. Restituisce quanti ne ha archiviati.
    size_t add(const std::vector<std::string>& paths, const std::function<void()>& tick = {}) {
        std::vector<Track> fresh;
        for (auto& p : paths) {
            if (tick) tick();
            try {
                Track t;
                if (describe(p, t)) fresh.push_back(std::move(t));
            } catch (const std::exception& e) { say("mp3: %s: %s", p.c_str(), e.what()); }
        }
        if (fresh.empty()) return 0;
        forget_gone();

        std::map<uint32_t, std::vector<Track>> groups;       // modello (0 = nessuno) -> brani
        for (auto& [ino, t] : tracks_) groups[t.model].push_back(t);
        const std::map<uint32_t, Features> centres = centroids();
        std::set<uint64_t> added;
        for (auto& t : fresh) {
            added.insert(t.ino);
            groups[nearest(centres, t, fresh)].push_back(t);
        }
        size_t done = 0;
        for (auto& [model, members] : groups) {
            uint64_t bytes = 0;
            bool news = false;
            for (auto& t : members) bytes += t.size, news |= added.count(t.ino) > 0;
            if (!news) continue;
            const size_t parts = std::min<size_t>({(size_t)((bytes + o_.group_bytes - 1) / o_.group_bytes), members.size() / 2, 16});
            if (parts >= 2) {
                done += split(model, members, (int)parts, added, tick);
            } else {
                const uint32_t id = model ? model : make_model(members, tick);
                for (auto& t : members)
                    if (added.count(t.ino)) done += store(t, id, tick);
                    else if (id != t.model) done += repack(t, id, tick);
            }
        }
        sweep_models();
        save();
        return done;
    }

private:
    const Control& c_;
    Options o_;
    Log log_;
    std::map<uint64_t, Track> tracks_;

    template <class... A> void say(const char* fmt, A... a) {
        char b[1024];
        snprintf(b, sizeof b, fmt, a...);
        log_(b);
    }

    void load() {
        std::ifstream f(o_.state);
        std::string line;
        while (std::getline(f, line)) {
            std::istringstream in(line);
            Track t;
            in >> t.ino >> t.model >> t.size;
            for (auto& v : t.f) in >> v;
            in.get();
            std::getline(in, t.path);
            if (in || !t.path.empty()) tracks_[t.ino] = t;
        }
    }
    void save() {
        if (o_.state.empty() || !o_.apply) return;
        const std::string tmp = o_.state + ".tmp";
        std::ofstream f(tmp);
        for (auto& [ino, t] : tracks_) {
            f << t.ino << ' ' << t.model << ' ' << t.size;
            for (float v : t.f) f << ' ' << v;
            f << ' ' << t.path << '\n';
        }
        f.close();
        if (!f || ::rename(tmp.c_str(), o_.state.c_str())) say("mp3: stato non salvato in %s", o_.state.c_str());
    }
    // Brani cancellati, rinominati altrove o tornati PLAIN (scritti o ripristinati): non contano piu'.
    void forget_gone() {
        for (auto it = tracks_.begin(); it != tracks_.end();) {
            struct stat sb;
            bool keep = !::lstat(it->second.path.c_str(), &sb) && sb.st_ino == it->first && (uint64_t)sb.st_size == it->second.size;
            if (keep && o_.apply) {
                try { keep = c_.stats(it->first).leaf_type == HFS_LEAF_PACKED; } catch (const std::exception&) { keep = false; }
            }
            if (keep) ++it; else it = tracks_.erase(it);
        }
    }

    // Caratteristiche del brano: blocchi presi all'inizio, a un terzo e a due terzi.
    bool describe(const std::string& path, Track& t) {
        struct stat sb;
        if (::lstat(path.c_str(), &sb) || !S_ISREG(sb.st_mode) || sb.st_size < 64 * 1024) return false;
        if (tracks_.count(sb.st_ino)) return false;
        auto head = hfs::read_range(path, 0, 4096);
        if (!looks_mp3(head)) return false;
        auto k = workspace();
        auto a = std::make_unique<Analyzer>();
        const uint64_t size = sb.st_size, piece = 8 * HM3_BLOCK;
        for (uint64_t at : {uint64_t(0), size / 3, 2 * size / 3}) {
            auto d = hfs::read_range(path, at, std::min<uint64_t>(piece, size - at));
            a->add(*k, d);
            if (size <= piece) break;
        }
        if (!a->enough()) return false;          // non sembra audio MPEG-1 Layer III: resta alla via ordinaria
        t = {(uint64_t)sb.st_ino, size, 0, a->finish(), path};
        return true;
    }

    std::vector<uint32_t> model_ids() {
        std::vector<uint32_t> v;
        for (auto& d : c_.dict_list())
            if (d.zdict_id == HFS_MODEL_MAGIC) v.push_back(d.id);
        return v;
    }
    std::map<uint32_t, Features> centroids() {
        std::map<uint32_t, Features> m;
        if (!o_.apply) return m;
        for (uint32_t id : model_ids()) {
            ModelInfo i;
            if (model_info(c_.dict_read(id), i)) m[id] = i.centroid;
        }
        return m;
    }
    // Il modello col centroide piu' vicino (nello spazio standardizzato su brani noti e nuovi).
    uint32_t nearest(const std::map<uint32_t, Features>& centres, const Track& t, const std::vector<Track>& fresh) {
        if (centres.empty()) return 0;
        std::vector<Features> all{t.f};
        std::vector<uint32_t> ids;
        for (auto& [id, f] : centres) all.push_back(f), ids.push_back(id);
        for (auto& [ino, o] : tracks_) all.push_back(o.f);
        for (auto& o : fresh) all.push_back(o.f);
        const auto s = standardize(all);
        size_t best = 0;
        for (size_t i = 1; i < ids.size(); i++)
            if (distance(s[0], s[1 + i]) < distance(s[0], s[1 + best])) best = i;
        return ids[best];
    }

    // Addestra e, se conviene, salva nel volume il modello del gruppo. 0 = senza modello.
    uint32_t make_model(const std::vector<Track>& members, const std::function<void()>& tick) {
        if (!o_.model || !o_.apply) return 0;
        uint64_t bytes = 0;
        Features centre{};
        for (auto& t : members) {
            bytes += t.size;
            for (int d = 0; d < DIM; d++) centre[d] += t.f[d] / members.size();
        }
        std::vector<Bytes> heads;
        std::vector<std::span<const uint8_t>> spans;
        const size_t step = std::max<size_t>(1, members.size() / 256);
        for (size_t i = 0; i < members.size(); i += step) {
            if (tick) tick();
            heads.push_back(hfs::read_range(members[i].path, 0, std::min<uint64_t>(members[i].size, 24 * HM3_BLOCK)));
        }
        for (auto& h : heads) spans.push_back(h);
        auto k = workspace();
        const Bytes m = train(*k, spans, centre, (uint32_t)members.size());
        if (o_.model < 0) {          // risparmio atteso, misurato su blocchi lontani dall'inizio (non usati per addestrare)
            uint64_t plain = 0, without = 0, with = 0;
            for (size_t i = 0; i < members.size() && plain < 48ull * HM3_BLOCK; i += std::max<size_t>(1, members.size() / 24)) {
                const uint64_t at = members[i].size / 4 * 3;
                auto d = hfs::read_range(members[i].path, at, std::min<uint64_t>(members[i].size - at, 2 * HM3_BLOCK));
                for (size_t off = 0; off < d.size(); off += HM3_BLOCK) {
                    std::span<const uint8_t> part(d.data() + off, std::min<size_t>(HM3_BLOCK, d.size() - off));
                    const Bytes a = encode(*k, nullptr, part, HM3_BLOCK), b = encode(*k, m.data(), part, HM3_BLOCK);
                    plain += part.size();
                    without += a.empty() ? part.size() : a.size();
                    with += b.empty() ? part.size() : b.size();
                }
            }
            const double saved = plain && without > with ? (double)(without - with) / plain * bytes : 0;
            if (saved <= (double)HM3_MODEL_SIZE) {
                say("mp3: niente modello per %zu brani (%llu byte): risparmierebbe circa %.0f byte, ne occupa %u",
                    members.size(), (unsigned long long)bytes, saved, HM3_MODEL_SIZE);
                return 0;
            }
        }
        try {
            auto r = c_.dict_add(m, "mp3-" + std::to_string((long long)::time(nullptr)), -1);
            say("mp3: MODELLO %u creato da %zu brani (%llu byte)", r.id, members.size(), (unsigned long long)bytes);
            return r.id;
        } catch (const std::exception& e) {          // tipicamente ENOSPC: servono 4 MiB contigui
            say("mp3: modello non salvato: %s", e.what());
            return 0;
        }
    }

    size_t split(uint32_t old, std::vector<Track>& members, int parts, const std::set<uint64_t>& added, const std::function<void()>& tick) {
        std::vector<Features> f;
        for (auto& t : members) f.push_back(t.f);
        Hypergraph g;
        g.n = (int)members.size();
        g.edges = neighbours(f, (int)o_.knn);
        const char* used = "";
        const auto part = hfs::partition(g, parts, 0.15, &used);
        say("mp3: gruppo del modello %u oltre il limite: %zu brani divisi in %d con %s (taglio %llu)", old, members.size(), parts, used,
            (unsigned long long)cut_cost(g, part, parts));
        size_t done = 0;
        for (int p = 0; p < parts; p++) {
            std::vector<Track> sub;
            for (size_t i = 0; i < members.size(); i++)
                if (part[i] == p) sub.push_back(members[i]);
            if (sub.empty()) continue;
            const uint32_t id = make_model(sub, tick);
            for (auto& t : sub)
                if (added.count(t.ino)) done += store(t, id, tick);
                else if (id != t.model) done += repack(t, id, tick);
        }
        return done;
    }

    size_t repack(Track t, uint32_t model, const std::function<void()>& tick) {
        try {
            if (c_.stats(t.ino).open_count) return 0;
            c_.unpack(t.ino, c_.stats(t.ino).gen);
        } catch (const std::exception& e) { say("mp3: %s non riarchiviato: %s", t.path.c_str(), e.what()); return 0; }
        return store(std::move(t), model, tick);
    }

    // Comprime a blocchi in parallelo e archivia a campate. Il kernel ricostruisce e confronta ogni blocco.
    size_t store(Track t, uint32_t model, const std::function<void()>& tick) {
        if (!o_.apply) {
            say("mp3: SIMULA archivia %s (%llu byte)", t.path.c_str(), (unsigned long long)t.size);
            return 1;
        }
        bool staged = false;
        try {
            const Bytes m = model ? c_.dict_read(model) : Bytes();
            const uint64_t span = (uint64_t)HM3_BLOCK * 180;
            const unsigned nt = o_.threads ? o_.threads : std::max(1u, std::thread::hardware_concurrency() / 2);
            uint64_t stored = 0;
            for (uint64_t off = 0; off < t.size;) {
                if (tick) tick();
                const uint64_t len = std::min(span, t.size - off);
                const auto d = hfs::read_range(t.path, off, len);
                if (d.size() != len) throw CtlError(EAGAIN, "il file e' cambiato durante la lettura");
                const size_t nb = (d.size() + HM3_BLOCK - 1) / HM3_BLOCK;
                std::vector<Bytes> comp(nb);
                {
                    std::atomic<size_t> next{0};
                    std::vector<std::jthread> pool;
                    for (unsigned w = 0; w < std::min<size_t>(nt, nb); w++)
                        pool.emplace_back([&] {
                            auto k = workspace();
                            for (size_t i; (i = next++) < nb;) {
                                std::span<const uint8_t> part(d.data() + i * HM3_BLOCK, std::min<size_t>(HM3_BLOCK, d.size() - i * HM3_BLOCK));
                                comp[i] = encode(*k, m.empty() ? nullptr : m.data(), part, HM3_BLOCK);
                                if (comp[i].size() > part.size() * 49 / 50) comp[i].clear();
                            }
                        });
                }
                PackPlan plan;
                std::set<uint64_t> seen;
                auto chunk = [&](std::span<const uint8_t> piece, bool mp3, bool first) {
                    hfs_pack_chunk pc{};
                    blake3_hasher h;
                    blake3_hasher_init(&h);
                    blake3_hasher_update(&h, piece.data(), piece.size());
                    blake3_hasher_finalize(&h, pc.hash, 32);
                    pc.raw_len = (uint32_t)piece.size();
                    if (mp3) { pc.enc = HFS_ENC_MP3; pc.enc_first = first; pc.enc_width = (uint16_t)model; }
                    uint64_t id;
                    std::memcpy(&id, pc.hash, 8);
                    // il primo chunk di un blocco porta sempre i byte: in testa c'e' la lunghezza, che il kernel legge
                    if (seen.insert(id).second || (mp3 && first)) {
                        pc.codec = HFS_CODEC_RAW;
                        pc.comp_len = pc.raw_len;
                        plan.data.insert(plan.data.end(), piece.begin(), piece.end());
                    }
                    plan.chunks.push_back(pc);
                };
                for (size_t i = 0; i < nb; i++) {
                    std::span<const uint8_t> part(d.data() + i * HM3_BLOCK, std::min<size_t>(HM3_BLOCK, d.size() - i * HM3_BLOCK));
                    const bool mp3 = !comp[i].empty();
                    std::span<const uint8_t> body = mp3 ? std::span<const uint8_t>(comp[i]) : part;
                    for (size_t at = 0; at < body.size(); at += HFS_MAX_CHUNK)
                        chunk(body.subspan(at, std::min<size_t>(HFS_MAX_CHUNK, body.size() - at)), mp3, at == 0);
                }
                const bool last = off + len == t.size;
                const uint64_t gen = off == 0 ? c_.stats(t.ino).gen : 0;
                auto r = off == 0 && last ? c_.pack(t.ino, gen, plan.chunks, plan.data)
                                          : c_.pack_span(t.ino, gen, off, !last, plan.chunks, plan.data);
                staged = !last;
                stored += r.stored_bytes;
                off += len;
            }
            say("mp3: ARCHIVIATO %s (modello %u): %llu byte, %llu memorizzati", t.path.c_str(), model, (unsigned long long)t.size,
                (unsigned long long)stored);
            t.model = model;
            tracks_[t.ino] = t;
            return 1;
        } catch (const std::exception& e) {
            if (staged) { try { c_.pack_abort(t.ino); } catch (...) {} }
            say("mp3: archiviazione di %s non riuscita: %s", t.path.c_str(), e.what());
            tracks_.erase(t.ino);
            return 0;
        }
    }

    // Modelli senza piu' riferimenti: occupano spazio e basta.
    void sweep_models() {
        if (!o_.apply) return;
        for (auto& d : c_.dict_list())
            if (d.zdict_id == HFS_MODEL_MAGIC && !d.refs) {
                try { c_.dict_del(d.id); say("mp3: modello %u eliminato (non piu' usato)", d.id); } catch (const std::exception&) {}
            }
    }
};

}  // namespace hfs::mp3

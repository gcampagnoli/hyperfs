// Risorse e parametri: parametri del modulo, memoria occupata, affinita' NUMA, partizionamento dei campioni.
#pragma once
#include <sched.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace res {

// Parametro del modulo (/sys/module/hyperfs/parameters/<nome>): vuoto se il modulo non e' caricato.
inline std::optional<long> module_param(const std::string& name) {
    std::ifstream f("/sys/module/hyperfs/parameters/" + name);
    long v;
    if (f >> v) return v;
    return std::nullopt;
}

// Dimensione massima per un dizionario nuovo: il minimo fra il formato (32 KiB) e il parametro del modulo.
inline size_t max_dict_bytes() {
    auto p = module_param("max_dict_bytes");
    size_t m = 32768;
    if (p && *p >= 16 && (size_t)*p < m) m = (size_t)*p;
    return m;
}

// Memoria residente del processo, in byte (0 se illeggibile).
// Picco di RSS del processo (VmHWM).
inline uint64_t peak_rss_bytes() {
    std::ifstream f("/proc/self/status");
    std::string k;
    while (f >> k) { if (k == "VmHWM:") { uint64_t kb = 0; f >> kb; return kb << 10; } f.ignore(1 << 16, '\n'); }
    return 0;
}

inline uint64_t rss_bytes() {
    std::ifstream f("/proc/self/statm");
    uint64_t total = 0, rss = 0;
    if (!(f >> total >> rss)) return 0;
    return rss * (uint64_t)sysconf(_SC_PAGESIZE);
}

// ---- NUMA (senza libnuma: sysfs + sched_setaffinity + set_mempolicy)
inline std::vector<unsigned> numa_cpus(int node) {
    std::vector<unsigned> v;
    std::ifstream f("/sys/devices/system/node/node" + std::to_string(node) + "/cpulist");
    std::string s;
    if (!std::getline(f, s)) return v;
    std::stringstream ss(s);
    std::string part;
    while (std::getline(ss, part, ',')) {
        unsigned a, b;
        if (sscanf(part.c_str(), "%u-%u", &a, &b) == 2) for (unsigned c = a; c <= b; c++) v.push_back(c);
        else if (sscanf(part.c_str(), "%u", &a) == 1) v.push_back(a);
    }
    return v;
}

inline int numa_node_count() {
    int n = 0;
    while (access(("/sys/devices/system/node/node" + std::to_string(n)).c_str(), F_OK) == 0) n++;
    return n;
}

// Nodo NUMA del dispositivo che ospita il punto di montaggio; -1 se sconosciuto.
inline int numa_node_of(const std::string& path) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return -1;
    std::ifstream f("/sys/dev/block/" + std::to_string(major(st.st_dev)) + ":" + std::to_string(minor(st.st_dev)) + "/device/numa_node");
    int n = -1;
    if (!(f >> n)) return -1;
    return n;
}

// Fissa i thread del processo alle CPU del nodo e preferisce la sua memoria (preferenza, non obbligo).
// Restituisce una descrizione, o stringa vuota se non fattibile.
inline std::string numa_bind(int node) {
    auto cpus = numa_cpus(node);
    if (cpus.empty()) return "";
    cpu_set_t set; CPU_ZERO(&set);
    for (unsigned c : cpus) if (c < CPU_SETSIZE) CPU_SET(c, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0) return "";
    unsigned long mask[16] = {0};
    if (node >= 0 && node < (int)(16 * 8 * sizeof(long))) {
        mask[node / (8 * sizeof(long))] |= 1ul << (node % (8 * sizeof(long)));
        syscall(SYS_set_mempolicy, 3 /*MPOL_PREFERRED*/, mask, 16 * 8 * sizeof(long));
    }
    return "nodo " + std::to_string(node) + ", " + std::to_string(cpus.size()) + " CPU";
}

// ---- partizionamento dei file di addestramento in n gruppi
// Euristica a costo basso: si raggruppa per "genere" (estensione, o ELF/testo senza estensione) e si
// riequilibra per dimensione; il partizionamento per ipergrafo (Mt-KaHyPar) puo' sostituirla.
struct PartItem { std::string path; uint64_t size; std::string key; };

inline std::string genre_of(const std::string& path, const uint8_t* head, size_t n) {
    auto dot = path.rfind('.'), sl = path.rfind('/');
    if (dot != std::string::npos && (sl == std::string::npos || dot > sl)) {
        std::string e = path.substr(dot + 1);
        for (auto& c : e) c = (char)tolower((unsigned char)c);
        if (e.size() <= 8) return e;
    }
    if (n >= 4 && head[0] == 0x7f && head[1] == 'E' && head[2] == 'L' && head[3] == 'F') return "elf";
    return "-";
}

inline std::vector<std::vector<size_t>> partition(const std::vector<PartItem>& items, unsigned n) {
    std::vector<std::vector<size_t>> out;
    if (!n || items.empty()) return out;
    std::map<std::string, std::vector<size_t>> by;
    for (size_t i = 0; i < items.size(); i++) by[items[i].key].push_back(i);
    for (auto& [k, v] : by) out.push_back(std::move(v));
    auto weight = [&](const std::vector<size_t>& g) { uint64_t w = 0; for (auto i : g) w += items[i].size; return w; };
    while (out.size() > n) {                                  // si fondono i due gruppi piu' piccoli
        std::sort(out.begin(), out.end(), [&](auto& a, auto& b) { return weight(a) < weight(b); });
        out[1].insert(out[1].end(), out[0].begin(), out[0].end());
        out.erase(out.begin());
    }
    while (out.size() < n) {                                  // si divide il gruppo piu' pesante, se ha almeno 2 file
        auto big = std::max_element(out.begin(), out.end(), [&](auto& a, auto& b) { return weight(a) < weight(b); });
        if (big->size() < 2) break;
        std::vector<size_t> half(big->begin() + big->size() / 2, big->end());
        big->resize(big->size() / 2);
        out.push_back(std::move(half));
    }
    return out;
}

}  // namespace res

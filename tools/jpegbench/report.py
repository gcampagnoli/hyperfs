#!/usr/bin/env python3
"""Raccoglie le misure di una cartella di prova in file condivisibili (nessun percorso, nessun nome di file).
Uso: report.py <cartella-prova> <uscita>"""
import collections, csv, json, os, shutil, statistics, sys

run, out = sys.argv[1], sys.argv[2]
os.makedirs(out, exist_ok=True)
VARIANTS = "B1 B2 B3-4k B3-64k D0 D1 D2 D3 D3-file D3-dir D3-1M D3-8M D3-32M D3-dqt D6 D6-file D7 H HS R R8".split()


def lines(path):
    return [json.loads(l) for l in open(path)] if os.path.exists(path) else []


rows = []
for c in ("sint", "posta", "foto"):
    d = f"{run}/out-{c}"
    packs = {v: json.load(open(f"{d}/{v}.pack.json")) for v in VARIANTS if os.path.exists(f"{d}/{v}.pack.json")}
    latency = lines(f"{run}/perf-{c}/latency.jsonl")
    for v, p in packs.items():
        u = json.load(open(f"{d}/{v}.u100.json"))
        check = json.load(open(f"{d}/{v}.verify.json"))
        arc = f"{d}/{v}.arc"
        warm = [r["p95_ms"] for r in latency if r["variant"] == v and not r["cold"] and not r.get("reopen")]
        rows.append({
            "raccolta": c, "variante": v, "file": p["files"], "file_unici": p["unique"],
            "S": p["S"], "A": p["A"], "payload": p["payload"], "dizionari": p["dicts"], "segmenti": p["chunks"], "indice_e_testata": p["index"],
            "spazio_allocato": os.stat(arc).st_blocks * 512 if os.path.exists(arc) else "",
            "risparmio_totale_pct": round(100 * (p["S"] - p["A"]) / p["S"], 3),
            "delta_vs_B1_pct": round(100 * (p["A"] - packs["B1"]["A"]) / packs["B1"]["A"], 3),
            "estrazione_MiB_s_100t": u["mib_s"], "ram_estrazione_MiB": u["peak_rss_mib"],
            "p95_ms": statistics.median(warm) if warm else "",
            "ripiego_pct_byte": round(100 * p["fallback_bytes"] / p["S_unique"], 2),
            "errori": u["errors"] + check["different_or_missing"],
            "pack_s": p["seconds"], "pack_ram_MiB": p["peak_rss_mib"],
        })
# le righe di una prova precedente restano, se la cartella di prova non le contiene più
if os.path.exists(f"{out}/matrice.csv"):
    have = {(r["raccolta"], r["variante"]) for r in rows}
    for old in csv.DictReader(open(f"{out}/matrice.csv")):
        if (old["raccolta"], old["variante"]) not in have:
            for k in old:
                if k not in ("raccolta", "variante") and old[k]:
                    old[k] = float(old[k]) if "." in old[k] else int(old[k])
            rows.append(old)
rows.sort(key=lambda r: (("sint", "posta", "foto").index(r["raccolta"]), VARIANTS.index(r["variante"])))
with open(f"{out}/matrice.csv", "w", newline="") as f:
    w = csv.DictWriter(f, rows[0].keys())
    w.writeheader()
    w.writerows(rows)

with open(f"{out}/tabella.md", "w") as f:
    f.write("# Matrice completa\n\nGenerata da `report.py`. p95: estrazione di un file, archivio aperto, pagine in cache; vuoto = non misurato.\n")
    for c in ("posta", "foto", "sint"):
        f.write(f"\n## {c}\n\n| Variante | Gruppo | File | MiB originali | MiB archivio | MiB dizionari e indici inclusi | Δ vs B1 % "
                "| Estrazione MiB/s | p95 ms | RAM MiB | Ripiego % byte | Errori finali |\n|---|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|\n")
        for r in rows:
            if r["raccolta"] == c:
                f.write(f"| {r['variante']} | {c} | {r['file']} | {r['S']/2**20:.1f} | {r['A']/2**20:.1f} | {(r['dizionari']+r['indice_e_testata'])/2**20:.2f} "
                        f"| {r['delta_vs_B1_pct']:+.2f} | {r['estrazione_MiB_s_100t']:.0f} | {r['p95_ms']} | {r['ram_estrazione_MiB']} | {r['ripiego_pct_byte']} | {r['errori']} |\n")

for c in ("sint", "posta", "foto"):
    for sub, names in (("scale", ("scale", "split", "split-unpack")), ("perf", ("unpack", "pack", "numa", "latency", "corrupt", "update"))):
        for n in names:
            src = f"{run}/{sub}-{c}/{n}.jsonl"
            if os.path.exists(src):
                shutil.copy(src, f"{out}/{c}-{n}.jsonl")
    for n in ("stats.json", "maps8x8.csv"):
        src = f"{run}/stats-{c}/{n}"
        if os.path.exists(src):
            shutil.copy(src, f"{out}/{c}-{n}")
print(f"{len(rows)} righe di matrice; errori totali: {sum(r['errori'] for r in rows)}")

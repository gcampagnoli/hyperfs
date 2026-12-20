#!/usr/bin/env python3
"""Costruisce le tabelle del rapporto F6 dai risultati JSON/testo. Uso: make_report.py <cartella-risultati>"""
import json, re, sys, glob, statistics, os
R = sys.argv[1]
MB = 1e6
def mb(x): return f"{x/MB:,.2f}".replace(",", " ")
def pct(a, b): return f"{100*a/b:.1f}%" if b else "-"
out = []
sets = ["rappresentativo", "ripetizioni", "incomprimibile"]
A = {s: json.load(open(f"{R}/A_{s}.json")) for s in sets}
BE = {s: json.load(open(f"{R}/BE_{s}.json")) for s in sets}

out.append("### Prova A: riferimento (Maildir su ext4; HyperFS senza ottimizzazioni)\n")
out.append("| Insieme | File | Byte logici (MB) | ext4 occupato (MB) | ext4 netto del volume vuoto (MB) | HyperFS occupato (MB) | Popolamento ext4 (s) | Import HyperFS (s) |\n|---|---:|---:|---:|---:|---:|---:|---:|")
for s in sets:
    a = A[s]
    out.append(f"| {s} | {a['file']} | {mb(a['byte_logici'])} | {mb(a['ext4_occupati'])} | {mb(a['ext4_netto'])} | {mb(a['hyperfs_occupati'])} | {a['ext4_durata_s']} | {a['hyperfs_durata_s']} |")

out.append("\n### Prove B, C, D, E: byte fisici stimati (payload + metadati + dizionari)\n")
out.append("Metadati: 16 byte per riferimento, 64 per voce d'indice di chunk univoco, 64 per nodo condiviso (ipotesi del documento di progetto). I dizionari sono 32 KiB al massimo per gruppo.\n")
out.append("| Insieme | Logico (MB) | B: dedup+zstd | C: B + sottoalberi | D: B + diz. per tipo | E: B + diz. ipergrafo (K = tipi) | E2: diz. ipergrafo K=domini | D2: diz. per dominio |\n|---|---:|---:|---:|---:|---:|---:|---:|")
for s in sets:
    d = BE[s]; L = d["byte_logici"]
    d2 = d["D2_E2"]
    out.append(f"| {s} | {mb(L)} | {mb(d['B']['totale'])} ({pct(d['B']['totale'],L)}) | {mb(d['C']['totale'])} ({pct(d['C']['totale'],L)}) | {mb(d['D']['totale'])} ({pct(d['D']['totale'],L)}) | {mb(d['E']['totale'])} ({pct(d['E']['totale'],L)}) | {mb(d2['ipergrafo_totale'])} ({pct(d2['ipergrafo_totale'],L)}) | {mb(d2['semplice_totale'])} ({pct(d2['semplice_totale'],L)}) |")

d = BE["rappresentativo"]
out.append("\n**Dettaglio per categoria (insieme rappresentativo, prova B):**\n")
out.append("| Content-Type | File | Logico (MB) | Payload nuovo (MB) | Byte evitati dalla dedup (MB) |\n|---|---:|---:|---:|---:|")
for c, v in sorted(d["B"]["per_categoria"].items(), key=lambda kv: -kv[1]["logico"]):
    out.append(f"| {c} | {v['file']} | {mb(v['logico'])} | {mb(v['payload_nuovo'])} | {mb(v['dedup_byte'])} |")
b = d["B"]
out.append(f"\nB: {b['chunk']} chunk, {b['nuovi']} univoci, {b['duplicati']} duplicati ({mb(b['dedup_byte'])} MB evitati), {b['grezzi']} conservati grezzi. Payload {mb(b['payload'])} MB + metadati {mb(b['metadati'])} MB.")
c = d["C"]
out.append(f"C: {c['nodi']} nodi condivisi, riferimenti {c['riferimenti_prima']} -> {c['riferimenti_dopo']}; metadati risparmiati {c['metadati_risparmiati']:.0f} B, costo dei nodi {c['costo_nodi']:.0f} B, **netto {c['netto']:.0f} B** ({pct(c['netto'], d['B']['totale'])} di B); profondita' massima {c['profondita_max']}, media per riferimento {c['profondita_media_per_riferimento']}.")
e = d["E"]; dd = d["D"]; e2 = d["D2_E2"]
out.append(f"D: {dd['dizionari_accettati']}/{dd['gruppi']} dizionari accettati (guadagno >= 5% sul campione di VALUTAZIONE, separato da quello di addestramento); risparmio su B {mb(dd['risparmio_su_B'])} MB.")
out.append(f"E (K = {e['gruppi']} come i tipi di contenuto): partizionatore {e['partizionatore']}; taglio dell'ipergrafo {e['taglio_ipergrafo']} contro {e['taglio_semplice']} del raggruppamento per tipo; totale E {mb(e['totale'])} MB contro D {mb(dd['totale'])} MB (differenza {mb(e['risparmio_su_D'])} MB a favore di E se positiva); partizionatore interno: {mb(e['interno_totale'])} MB.")
out.append(f"E2 (K = {e2['gruppi']} come i domini dei mittenti): ipergrafo {mb(e2['ipergrafo_totale'])} MB contro dominio {mb(e2['semplice_totale'])} MB: **risparmio dell'ipergrafo sul raggruppamento semplice {mb(e2['risparmio_ipergrafo_su_semplice'])} MB** ({pct(e2['risparmio_ipergrafo_su_semplice'], e2['semplice_totale'])}); taglio {e2['taglio_ipergrafo']} contro {e2['taglio_semplice']}.")
out.append(f"E con C: {mb(d['E_con_C']['totale'])} MB.")
out.append(f"Ricostruzione integrale: {sum(BE[s]['ricostruzione']['file'] for s in sets)} file ricostruiti dai chunk, {sum(BE[s]['ricostruzione']['diversi'] for s in sets)} diversi.")

out.append("\n**Risorse dell'analizzatore (insieme rappresentativo):**\n")
out.append("| Prova | CPU (s) | Durata (s) |\n|---|---:|---:|")
for k in "BCDE":
    out.append(f"| {k} | {d[k]['cpu_s']} | {d[k]['durata_s']} |")
out.append(f"\nRAM massima del processo: {d['ram_max_mb']} MB. Energia incrementale: **non misurata** (VM senza contatori).")

# ---- prova F
def parse(path):
    txt = open(path, errors="replace").read()
    res = {}
    for m in re.finditer(r"RESULT (\S+) (\S+) (\d+) ([\d.]+) (\d+) (\d+) (\d+)", txt):
        ph, op, n, rate, p50, p99, mx = m.groups()
        res[(ph, op)] = dict(n=int(n), rate=float(rate), p50=int(p50), p99=int(p99), max=int(mx))
    burst = {}
    for m in re.finditer(r"BURST_(START|END) (\S+) t=(\d+)", txt):
        burst[(m.group(2), m.group(1))] = int(m.group(3))
    prog = [(int(m.group(1)), int(m.group(2))) for m in re.finditer(r"D2\| PROGRESS files=(\d+) bytes=\d+ t=(\d+)", txt)]
    prog1 = [(int(m.group(1)), int(m.group(2))) for m in re.finditer(r"D1\| PROGRESS files=(\d+) bytes=\d+ t=(\d+)", txt)]
    sosp = [int(m.group(1)) for m in re.finditer(r"SOSPESO t=(\d+)", txt)]
    ripr = [int(m.group(1)) for m in re.finditer(r"RIPRESO t=(\d+)", txt)]
    return res, burst, prog1, prog, sosp, ripr
out.append("\n### Prova F: traffico di posta durante l'ottimizzazione (VM, kernel dist, immagine su file)\n")
out.append("Traffico: consegna con `fsync` + rinomina in `cur/` + lettura, ~3 ms di pausa fra messaggi; 12 s per fase. P0 = solo traffico; P1 = traffico + ottimizzatore (`hyperfsd analyze --loop`) senza cortesia; P2 = come P1 con cortesia (priorita' CPU/I/O minima + sospensione quando altri processi usano il volume). Mediana delle ripetizioni; fra parentesi il minimo-massimo.\n")
for cpus in (1, 2):
    runs = [parse(f) for f in sorted(glob.glob(f"{R}/F_{cpus}_*.vm.log"))]
    if not runs: continue
    out.append(f"**{cpus} vCPU, {len(runs)} ripetizioni**\n")
    out.append("| Fase | Operazione | Messaggi/s | p50 (ms) | p99 (ms) | max (ms) |\n|---|---|---:|---:|---:|---:|")
    for ph in ("P0", "P1", "P2"):
        for op in ("consegna", "sposta", "leggi"):
            vals = [r[0].get((ph, op)) for r in runs if r[0].get((ph, op))]
            if not vals: continue
            def agg(k, div=1.0):
                xs = [v[k] / div for v in vals]
                return f"{statistics.median(xs):.1f} ({min(xs):.1f}-{max(xs):.1f})"
            out.append(f"| {ph} | {op} | {agg('rate')} | {agg('p50', 1000)} | {agg('p99', 1000)} | {agg('max', 1000)} |")
    # lavoro svolto dall'ottimizzatore durante il traffico e tempo per cedere le risorse
    out.append("")
    lines = []
    for i, (res, burst, p1, p2, sosp, ripr) in enumerate(runs, 1):
        def work(prog, ph):
            s, e = burst.get((ph, "START")), burst.get((ph, "END"))
            if s is None: return None
            n = [f for f, t in prog if s <= t <= e]
            return (max(n) - min(n)) if len(n) > 1 else 0
        y = [ (t - burst[("P2", "START")]) / 1e9 for t in sosp if t >= burst.get(("P2", "START"), 1 << 62)]
        lines.append(f"ripetizione {i}: file analizzati durante il traffico P1 = {work(p1,'P1')}, P2 = {work(p2,'P2')}; tempo dall'avvio del traffico alla prima sospensione = {y[0]:.2f} s" if y else f"ripetizione {i}: file analizzati durante il traffico P1 = {work(p1,'P1')}, P2 = {work(p2,'P2')}; nessuna sospensione registrata")
    out.extend("- " + l for l in lines)
    out.append("")
print("\n".join(out))

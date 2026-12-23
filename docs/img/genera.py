#!/usr/bin/env python3
"""Rigenera i diagrammi e i grafici SVG del README. I numeri sono quelli delle misure (vedi le fonti nel README).
uso: python3 docs/img/genera.py"""
import math, os
from xml.sax.saxutils import escape

OUT = os.path.dirname(os.path.abspath(__file__))
INK, MUTED, LINE, GRID, BG = "#191919", "#666666", "#c9c9c9", "#e8e8e8", "#ffffff"
BLUE, ORANGE, AQUA, YELLOW = "#257de0", "#f47230", "#00b894", "#f2a600"
TINT = {BLUE: "#e9f2fd", ORANGE: "#fef0e8", AQUA: "#e3f7f2", YELLOW: "#fdf3dc", MUTED: "#f4f4f4"}


class Svg:
    def __init__(self, w, h, title):
        self.w, self.h = w, h
        self.p = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}" role="img" '
                  f'aria-label="{escape(title)}" font-family="Helvetica, Arial, sans-serif">',
                  f'<title>{escape(title)}</title>',
                  '<defs><marker id="a" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="7" markerHeight="7" orient="auto-start-reverse">'
                  f'<path d="M0 0L10 5L0 10z" fill="{MUTED}"/></marker></defs>',
                  f'<rect width="{w}" height="{h}" rx="10" fill="{BG}" stroke="{GRID}"/>']

    def text(self, x, y, s, size=13, color=INK, anchor="start", bold=False):
        self.p.append(f'<text x="{x}" y="{y}" font-size="{size}" fill="{color}" text-anchor="{anchor}"'
                      f'{" font-weight=\"bold\"" if bold else ""}>{escape(s)}</text>')

    def rect(self, x, y, w, h, fill, stroke="none", rx=6, dash=False):
        self.p.append(f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="{rx}" fill="{fill}" stroke="{stroke}"'
                      f'{" stroke-dasharray=\"6 4\"" if dash else ""}/>')

    def box(self, x, y, w, h, title, lines=(), color=BLUE):
        self.rect(x, y, w, h, TINT[color], color)
        top = y + (h - (18 + 16 * len(lines))) / 2 + 14
        self.text(x + w / 2, top, title, 14, INK, "middle", True)
        for i, s in enumerate(lines):
            self.text(x + w / 2, top + 18 + 16 * i, s, 12, MUTED, "middle")

    def arrow(self, pts, label=None, lx=0, ly=0, anchor="middle", dash=False):
        d = "M" + " L".join(f"{x} {y}" for x, y in pts)
        self.p.append(f'<path d="{d}" fill="none" stroke="{MUTED}" stroke-width="1.5" marker-end="url(#a)"'
                      f'{" stroke-dasharray=\"5 4\"" if dash else ""}/>')
        if label:
            self.text(lx, ly, label, 12, MUTED, anchor)

    def save(self, name):
        open(os.path.join(OUT, name), "w").write("\n".join(self.p + ["</svg>"]) + "\n")


# ------------------------------------------------------------------ diagrammi
def architettura():
    s = Svg(900, 560, "Architettura: spazio utente, modulo kernel e formato su disco")
    s.text(24, 34, "Architettura: il demone decide, il modulo verifica", 18, bold=True)
    s.text(876, 58, "SPAZIO UTENTE (C++23)", 12, MUTED, "end", True)
    s.box(24, 78, 270, 118, "hyperfsd", ["osserva l'uso dei file", "archivia, ripristina, riordina", "addestra dizionari, compatta", "in idle, con tetto di memoria"])
    s.box(315, 78, 270, 118, "Strumenti", ["hyperfs-ctl (volume montato)", "mkfs, fsck, dump, rollback", "import, export (offline)", "hyperfs-formats"])
    s.box(606, 78, 270, 118, "Plugin di formato (.so)", ["riconoscono il contenuto", "dalle intestazioni", "headers, mp3", "base64 integrato"], AQUA)
    s.arrow([(606, 137), (590, 137), (590, 62), (159, 62), (159, 76)], dash=True)
    s.arrow([(130, 196), (130, 268)], "ioctl", 122, 236, "end")
    s.arrow([(190, 268), (190, 196)], "eventi e contatori", 198, 236, "start")
    s.arrow([(450, 196), (450, 268)], "ioctl", 458, 236, "start")
    s.text(876, 258, "KERNEL (modulo hyperfs.ko, C)", 12, MUTED, "end", True)
    s.box(24, 270, 270, 92, "VFS", ["file, directory, mmap, xattr", "quote, page cache"], ORANGE)
    s.box(315, 270, 270, 92, "Foglie dei file", ["PLAIN (estensioni) e INLINE", "PACKED (chunk zstd + base64)"], ORANGE)
    s.box(606, 270, 270, 92, "Meccanismi comuni", ["B-tree copy-on-write, allocatore", "commit, checksum, snapshot, scrub"], ORANGE)
    s.arrow([(294, 316), (313, 316)])
    s.arrow([(585, 316), (604, 316)])
    s.arrow([(450, 362), (450, 418)], "blocchi da 4 KiB", 458, 395, "start")
    s.text(876, 408, "DISCO (formato proprio)", 12, MUTED, "end", True)
    for i, (t, l) in enumerate((("Superblocchi", "due copie"), ("B-tree", "inode, directory, indici"), ("Dati PLAIN", "con crc32c per blocco"),
                                ("Segmenti", "chunk compressi"), ("Dizionari", "zstd, max 32 KiB"))):
        s.box(24 + i * 172, 420, 164, 80, t, [l], MUTED)
    s.text(450, 534, "Il modulo non si fida: ogni archiviazione proposta dal demone è ricostruita e confrontata byte per byte.", 13, INK, "middle")
    s.save("architettura.svg")


def ciclo():
    s = Svg(900, 400, "Ciclo di vita di un file fra PLAIN e PACKED")
    s.text(24, 34, "Ciclo di vita di un file", 18, bold=True)
    s.box(40, 130, 210, 100, "PLAIN", ["dove nasce ogni file", "lettura e scrittura diretta"])
    s.box(345, 130, 210, 100, "Candidato", ["inattivo, non aperto", "non database, comprimibile"], MUTED)
    s.box(650, 130, 210, 100, "PACKED", ["chunk zstd deduplicati", "base64 decodificato"], AQUA)
    s.arrow([(250, 180), (343, 180)], "tempo in idle", 297, 172)
    s.arrow([(555, 180), (648, 180)], "verifica ok", 602, 172)
    s.arrow([(755, 130), (755, 82), (145, 82), (145, 128)], "scrittura, truncate, mmap scrivibile: il modulo ripristina subito", 450, 74)
    s.arrow([(720, 230), (720, 290), (180, 290), (180, 232)], "file letto di nuovo spesso: il demone ripristina", 450, 282)
    s.box(345, 312, 210, 56, "INLINE", ["file piccolissimi, nell'albero"], MUTED)
    s.text(450, 392, "La foglia cambia le prestazioni, mai la semantica: ogni operazione funziona su ogni foglia.", 13, INK, "middle")
    s.save("ciclo-di-vita.svg")


def formato():
    s = Svg(900, 520, "Formato PACKED: riferimenti, nodi di sequenza, chunk e segmenti")
    s.text(24, 34, "Come è fatto un file PACKED", 18, bold=True)
    s.text(24, 66, "Il file (per esempio un messaggio con un allegato)", 13, MUTED)
    s.rect(24, 76, 210, 40, TINT[BLUE], BLUE); s.text(129, 101, "intestazioni e testo", 13, anchor="middle")
    s.rect(236, 76, 450, 40, TINT[ORANGE], ORANGE); s.text(461, 101, "allegato in base64", 13, anchor="middle")
    s.rect(688, 76, 188, 40, TINT[BLUE], BLUE); s.text(782, 101, "coda", 13, anchor="middle")
    s.text(150, 148, "Elenco di riferimenti del file (nel B-tree)", 13, MUTED)
    s.box(70, 170, 120, 46, "rif. chunk", [], BLUE)
    s.box(394, 170, 134, 46, "rif. nodo", [], ORANGE)
    s.box(722, 170, 120, 46, "rif. chunk", [], BLUE)
    s.arrow([(129, 116), (129, 168)]); s.arrow([(461, 116), (461, 168)]); s.arrow([(782, 116), (782, 168)])
    s.box(316, 252, 290, 62, "Nodo con codec base64", ["larghezza riga, fine riga, lunghezza"], ORANGE)
    s.arrow([(461, 216), (461, 250)])
    s.text(624, 278, "ricodifica i figli:", 12, MUTED)
    s.text(624, 295, "torna identico", 12, MUTED)
    for x in (250, 394, 538):
        s.box(x, 352, 134, 46, "chunk binario", [], AQUA)
        s.arrow([(461, 314), (x + 67, 350)])
    s.box(40, 352, 150, 46, "chunk di testo", [], BLUE)
    s.box(710, 352, 150, 46, "chunk di testo", [], BLUE)
    s.arrow([(115, 216), (115, 350)]); s.arrow([(797, 216), (797, 350)])
    s.rect(24, 438, 852, 44, TINT[MUTED], LINE)
    s.text(450, 465, "Segmenti: run fino a 64 KiB in cui i chunk compressi sono accostati senza spazi", 13, anchor="middle")
    for x in (115, 317, 461, 605, 785):
        s.arrow([(x, 398), (x, 436)])
    s.text(450, 506, "Un chunk identico in più file è memorizzato una volta sola (chiave BLAKE3, confronto byte per byte).", 13, INK, "middle")
    s.save("formato-packed.svg")


def verifica():
    s = Svg(900, 520, "Sequenza di archiviazione con verifica nel kernel")
    s.text(24, 34, "Archiviazione: chi fa cosa", 18, bold=True)
    s.box(120, 56, 220, 44, "hyperfsd / hyperfs-ctl", [], BLUE)
    s.box(560, 56, 220, 44, "modulo kernel", [], ORANGE)
    for x in (230, 670):
        s.p.append(f'<line x1="{x}" y1="100" x2="{x}" y2="480" stroke="{LINE}" stroke-dasharray="4 4"/>')

    def step(y, t, side):
        x = 40 if side == 0 else 480
        s.box(x, y, 380, 40, t, [], BLUE if side == 0 else ORANGE)

    step(118, "1. taglia con FastCDC (media 8 KiB)", 0)
    step(166, "2. impronta BLAKE3, compressione zstd", 0)
    s.arrow([(232, 232), (668, 232)], "3. ioctl: chunk proposti + generazione del file", 450, 224)
    step(248, "4. file cambiato o aperto? rifiuta", 1)
    step(296, "5. decomprime e confronta col file", 1)
    step(344, "6. alloca tutte le run prima di modificare", 1)
    step(392, "7. una sola transazione: PLAIN diventa PACKED", 1)
    s.arrow([(668, 456), (232, 456)], "8. esito (in caso di errore il file resta com'era)", 450, 448)
    s.text(450, 504, "Un errore del demone può far rifiutare l'operazione, non corrompere un file.", 13, INK, "middle")
    s.save("archiviazione.svg")


def livelli():
    s = Svg(900, 330, "Livelli di ottimizzazione in idle")
    s.text(24, 34, "Cosa fa il demone quando il sistema è tranquillo", 18, bold=True)
    steps = [("Classifica", ["tipo dalle", "intestazioni"]), ("Decodifica", ["base64", "(opzionale)"]), ("Deduplica", ["chunk e", "sequenze"]),
             ("Dizionari", ["per gruppi di", "file simili"]), ("Riordina", ["compatta e avvicina", "i file letti insieme"])]
    for i, (t, l) in enumerate(steps):
        x = 24 + i * 174
        s.box(x, 66, 148, 92, t, l, AQUA if i in (0, 1) else BLUE)
        if i:
            s.arrow([(x - 26, 112), (x - 2, 112)])
    s.text(24, 196, "Raggruppamento per i dizionari (--dict-cluster)", 14, bold=True)
    for i, (t, l) in enumerate((("MinHash / LSH", "contenuti simili"), ("K-means sferico", "gruppi statistici"), ("zstd iterativo", "raffina sul risparmio"),
                                ("Mt-KaHyPar", "località e condivisione"))):
        x = 24 + i * 218
        s.box(x, 212, 188, 66, t, [l], MUTED)
        if i:
            s.arrow([(x - 30, 245), (x - 2, 245)])
    s.text(24, 310, "LSH e Mt-KaHyPar per la disposizione sono nel prototipo fuori dal volume (hyperfs-layers); il demone usa k-means e zstd iterativo.", 12, MUTED)
    s.save("ottimizzazione.svg")


# ------------------------------------------------------------------ grafici
def nice_max(v):
    e = 10 ** math.floor(math.log10(v))
    return next(m * e for m in (1, 2, 2.5, 4, 5, 10) if m * e >= v)


def fmt(v):
    if v >= 10000:
        return f"{v / 1000:.0f}k"
    if v >= 1000:
        return f"{v:,.0f}".replace(",", ".")
    return (f"{v:.0f}" if v >= 100 else f"{v:.1f}" if v >= 10 else f"{v:.2f}").replace(".", ",")


def panels(name, title, subtitle, series, data, cols=None, w=900, ph=230):
    """data: [(titolo pannello, [etichette], [[valori della serie 1], ...])]; ogni pannello ha la sua scala da zero."""
    cols = cols or len(data)
    rows = math.ceil(len(data) / cols)
    top = 90 if len(series) > 1 else 68
    s = Svg(w, top + rows * ph + 12, title)
    s.text(24, 32, title, 18, bold=True)
    s.text(24, 52, subtitle, 12, MUTED)
    if len(series) > 1:
        x = 24
        for n, c in series:
            s.rect(x, 66, 12, 12, c, rx=3)
            s.text(x + 18, 77, n, 12)
            x += 40 + 7.2 * len(n)
    pw = (w - 32) / cols
    for i, (pt, labels, values) in enumerate(data):
        x0, y0 = 16 + (i % cols) * pw, top + (i // cols) * ph
        s.text(x0 + pw / 2, y0 + 20, pt, 13, INK, "middle", True)
        base, height = y0 + ph - 32, ph - 84
        mx = max(max(v) for v in values) * 1.02
        s.p.append(f'<line x1="{x0 + 10}" y1="{base}" x2="{x0 + pw - 10}" y2="{base}" stroke="{LINE}"/>')
        gw = (pw - 20) / len(labels)
        n = len(values)
        bw = min(46, (gw - 10) / n - 2)
        for j, lab in enumerate(labels):
            gx = x0 + 10 + j * gw + (gw - n * (bw + 2)) / 2
            for k in range(n):
                v = values[k][j]
                h = max(1.5, v / mx * height)
                bx, by, r = gx + k * (bw + 2), base - h, min(4, h, bw / 2)
                s.p.append(f'<path d="M{bx} {base}V{by + r}Q{bx} {by} {bx + r} {by}H{bx + bw - r}Q{bx + bw} {by} {bx + bw} {by + r}V{base}z" '
                           f'fill="{series[k][1]}"><title>{escape(series[k][0])}, {escape(lab)}: {fmt(v)}</title></path>')
                t = fmt(v)
                if len(t) * 6.2 <= bw + 2:
                    s.text(bx + bw / 2, by - 4, t, 11, INK, "middle")
                else:                               # barre strette: etichetta verticale
                    s.p.append(f'<text transform="translate({bx + bw / 2 + 4} {by - 4}) rotate(-90)" font-size="11" fill="{INK}">{t}</text>')
            s.text(x0 + 10 + j * gw + gw / 2, base + 18, lab, 12, MUTED, "middle")
    s.save(name)


def grafici():
    panels("grafico-spazio.svg", "Spazio occupato da un campione di posta reale",
           "9.142 messaggi, 2,99 GB; GiB occupati sul volume, più basso è meglio",
           [("GiB", BLUE)], [("", ["PLAIN", "PACKED", "PACKED + base64"], [[2.81, 1.41, 1.26]])], w=560, ph=260)
    panels("grafico-lettura-base64.svg", "Lettura a freddo dei messaggi archiviati",
           "Stesso campione; secondi per leggere tutto, più basso è meglio; ogni riquadro ha la sua scala",
           [("PACKED", BLUE), ("PACKED + base64", AQUA)],
           [(f"{t} thread", [""], [[a], [b]]) for t, a, b in ((1, 20.0, 18.2), (8, 2.57, 2.22), (32, 2.18, 1.03))])
    fs = [("HyperFS", BLUE), ("ext4", ORANGE), ("XFS", AQUA), ("Btrfs", YELLOW)]
    panels("grafico-posta-fs.svg", "Posta sintetica: confronto fra file system (file PLAIN)",
           "20.000 messaggi, VM con 32 CPU; messaggi al secondo, più alto è meglio; ogni riquadro ha la sua scala", fs,
           [("consegna (cp + sync)", [""], [[12195], [22727], [12048], [18181]]),
            ("lettura, 1 thread", [""], [[3629], [3669], [3527], [3267]]),
            ("lettura, 8 thread", [""], [[33333], [33333], [32258], [32258]]),
            ("lettura, 32 thread", [""], [[74074], [68965], [71428], [74074]])])
    two = [("HyperFS", BLUE), ("ext4", ORANGE)]
    th = ["1", "8", "32"]
    panels("grafico-scalabilita.svg", "Dove HyperFS è indietro: scalabilità coi thread",
           "VM su NVMe, parametri predefiniti, 22 dicembre 2026; più alto è meglio; asse orizzontale: thread", two,
           [("lettura sequenziale, MiB/s", th, [[674, 1174, 1283], [2209, 2893, 2738]]),
            ("scrittura casuale 4K, op/s", th, [[21822, 10214, 8210], [92626, 217242, 208862]]),
            ("creazione file, op/s", th, [[26519, 12369, 11123], [33301, 80962, 83556]]),
            ("append + fsync, op/s", th, [[467, 429, 346], [631, 2631, 7909]])], cols=2, ph=250)
    panels("grafico-parametri.svg", "File PLAIN: effetto di wb_batch e finestra adattiva",
           "Parametri spenti di predefinito; MiB/s, più alto è meglio; asse orizzontale: thread",
           [("predefinito", BLUE), ("wb_batch=256", ORANGE), ("adaptive_window", AQUA)],
           [("scrittura sequenziale", th, [[330, 334, 315], [697, 1862, 1646], [690, 1754, 1545]]),
            ("lettura sequenziale", th, [[640, 1263, 1328], [661, 2165, 2062], [977, 2166, 2158]])], ph=260)


if __name__ == "__main__":
    for f in (architettura, ciclo, formato, verifica, livelli, grafici):
        f()
    print("scritte", len([n for n in os.listdir(OUT) if n.endswith(".svg")]), "immagini")

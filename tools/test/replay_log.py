#!/usr/bin/env python3
"""Replay di un log dm-log-writes con riordino delle scritture non protette da flush/FUA.

Modello di crash (pessimistico ma realistico):
  * una scrittura con PREFLUSH rende durevoli tutte le scritture inviate prima;
  * una scrittura con FUA e' durevole non appena e' stata inviata la scrittura successiva
    (chi la invia ne attende il completamento: lo fa __sync_dirty_buffer);
  * tutte le altre scritture inviate dopo l'ultima barriera possono essere persistite in
    qualunque sottoinsieme e in qualunque ordine.
Per ogni punto di crash campionato si costruisce l'immagine, si lancia fsck e si verifica che i
file annunciati come durevoli (marcatori f_N) prima di quel punto esistano con lo sha atteso.
"""
import argparse, hashlib, os, random, shutil, struct, subprocess, sys, tempfile

FLUSH, FUA, DISCARD, MARK = 1, 2, 4, 8
SECT = 512

def parse_log(path):
    ents = []
    with open(path, 'rb') as f:
        sup = f.read(SECT)
        magic, ver, nr, ssz = struct.unpack_from('<QQQI', sup)
        if magic != 0x6a736677736872 or ver != 1:
            sys.exit('log dm-log-writes non valido')
        s = 1
        while True:
            f.seek(s * SECT); h = f.read(SECT)
            if len(h) < SECT: break
            sector, nsec, flags, dlen = struct.unpack_from('<QQQQ', h)
            if sector == 0 and nsec == 0 and flags == 0 and dlen == 0: break
            if flags & MARK:
                ents.append(dict(mark=h[32:32 + dlen].decode(errors='replace'), flags=flags))
                s += 1
            elif flags & DISCARD:
                ents.append(dict(sector=sector, nsec=nsec, flags=flags, data=None)); s += 1
            else:
                data = f.read(nsec * SECT) if nsec else b''
                ents.append(dict(sector=sector, nsec=nsec, flags=flags, data=data)); s += 1 + nsec
    return ents

def build_state(ents, P, rng, prob):
    """Quali scritture fra le prime P sono persistite, e in che ordine."""
    persisted_upto = -1
    for i in range(P):
        e = ents[i]
        if 'mark' in e: continue
        if e['flags'] & FLUSH: persisted_upto = i - 1
    sure, inflight = [], []
    for i in range(P):
        e = ents[i]
        if 'mark' in e or e['data'] is None or e['nsec'] == 0: continue
        if i <= persisted_upto or ((e['flags'] & FUA) and i < P - 1):
            sure.append(i)
        else:
            inflight.append(i)
    chosen = [i for i in inflight if rng.random() < prob]
    rng.shuffle(chosen)
    return sure, chosen

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('base'); ap.add_argument('log'); ap.add_argument('--work', required=True)
    ap.add_argument('--hfs', required=True, help='cartella con fsck.hyperfs e hyperfs-export')
    ap.add_argument('--durable', required=True); ap.add_argument('--samples', type=int, default=40)
    ap.add_argument('--seed', type=int, default=1)
    a = ap.parse_args()
    rng = random.Random(a.seed)
    ents = parse_log(a.log)
    nw = sum(1 for e in ents if 'mark' not in e)
    print(f'log: {len(ents)} voci ({nw} scritture, {sum(1 for e in ents if "mark" in e)} marcatori)')
    sha = {}
    for l in open(a.durable):
        p = l.split()
        if len(p) == 3 and p[0] == 'DURABLE': sha[p[1]] = p[2]
    marks = [(i, e['mark']) for i, e in enumerate(ents) if 'mark' in e and e['mark'].startswith('f_')]
    if not marks or not sha: sys.exit('nessun marcatore/sha durevole: prova vuota')
    first = next(i for i, e in enumerate(ents) if 'mark' in e and e['mark'] == 'inizio')
    # punti di crash: casuali + subito dopo/prima delle barriere + dopo ogni tanto un marcatore
    barriers = [i for i, e in enumerate(ents) if 'mark' not in e and e['flags'] & (FLUSH | FUA)]
    pts = set(rng.randrange(first + 1, len(ents) + 1) for _ in range(a.samples * 2 // 3))
    pts |= set(rng.choice(barriers) + rng.choice((0, 1, 2)) for _ in range(a.samples // 3))
    pts |= set(m[0] + 1 for m in rng.sample(marks, min(len(marks), 4)))
    pts = sorted(p for p in pts if first < p <= len(ents))
    os.makedirs(a.work, exist_ok=True)
    bad = 0
    for n, P in enumerate(pts, 1):
        prob = rng.choice((0.0, 0.25, 0.5, 0.75, 1.0))
        sure, chosen = build_state(ents, P, rng, prob)
        img = os.path.join(a.work, 's.img'); shutil.copyfile(a.base, img)
        with open(img, 'r+b') as f:
            for i in sure + chosen:
                e = ents[i]; f.seek(e['sector'] * SECT); f.write(e['data'])
        r = subprocess.run([os.path.join(a.hfs, 'fsck.hyperfs'), img], capture_output=True, text=True)
        expect = [m[1] for m in marks if m[0] < P]
        status = 'ok'
        if r.returncode != 0:
            status = 'FSCK FALLITO'
            print(r.stderr[-800:], r.stdout[-300:])
        else:
            out = os.path.join(a.work, 'out'); shutil.rmtree(out, ignore_errors=True)
            rr = subprocess.run([os.path.join(a.hfs, 'hyperfs-export'), img, out], capture_output=True, text=True)
            if rr.returncode != 0: status = 'EXPORT FALLITO: ' + rr.stderr[-300:]
            else:
                for name in expect:
                    p = os.path.join(out, 'durable', name)
                    if not os.path.exists(p) or hashlib.sha256(open(p, 'rb').read()).hexdigest() != sha.get(name):
                        status = f'FILE DUREVOLE PERSO/DIVERSO: {name}'; break
        print(f'[{n}/{len(pts)}] crash dopo {P}/{len(ents)} voci, persistite {len(sure)}+{len(chosen)}/{len(sure)+len(chosen) if prob==1 else "?"} (p={prob}), durevoli attesi {len(expect)}: {status}')
        if status != 'ok': bad += 1
    print('RISULTATO:', 'TUTTI I PUNTI DI CRASH CONSISTENTI' if not bad else f'{bad} PUNTI DI CRASH INCONSISTENTI')
    sys.exit(1 if bad else 0)

if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Crash con riordino delle scritture, confrontati con il modello esterno di hfs-torture.

Per ogni punto di crash campionato: fsck, export del volume (e degli snapshot garantiti) e confronto. Con k = ultimo punto
durevole prima del crash, ogni file NON toccato nell'epoca k+1 deve essere identico allo stato k (e non devono esserci file
che a quello stato non c'erano). Uno snapshot creato al punto c e' garantito da quando c'e' un punto durevole successivo,
fino all'epoca in cui viene eliminato.
"""
import argparse, os, random, shutil, subprocess, sys, zlib
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from replay_log import parse_log, build_state, FLUSH, FUA

def parse_model(path):
    states, touched, snaps = {}, {}, {}
    cur, files = None, {}
    for line in open(path, errors='replace'):
        p = line.split()
        if not p: continue
        if p[0] == 'E' and len(p) == 2: cur = int(p[1]); touched[cur] = set(); files = {}
        elif p[0] == 'T' and len(p) == 2: touched[cur].add(p[1])
        elif p[0] == 'F' and len(p) == 5: files[p[1]] = (int(p[2]), int(p[3]), int(p[4]))
        elif p[0] == 'M' and len(p) == 2: states[int(p[1])] = files
        elif p[0] == 'S' and len(p) == 3: snaps[p[1]] = [int(p[2]), None]
        elif p[0] == 'U' and len(p) == 3: snaps[p[1]][1] = int(p[2])
    return states, touched, snaps

def tree(root):
    out = {}
    for d, _, names in os.walk(root):
        for n in names:
            p = os.path.join(d, n)
            rel = os.path.relpath(p, root)
            if rel.startswith(('lost+found', '.hyperfs-staging')): continue
            data = open(p, 'rb').read()
            out[rel] = (len(data), zlib.crc32(data), zlib.adler32(data))
    return out

def compare(have, want, skip):
    for n, s in want.items():
        if n not in skip and have.get(n) != s:
            return f'{n}: {"manca" if n not in have else "diverso"}'
    for n in have:
        if n not in want and n not in skip: return f'{n}: inatteso'
    return None

def check_image(a, img, states, touched, snaps, k):
    r = subprocess.run([os.path.join(a.hfs, 'fsck.hyperfs'), img], capture_output=True, text=True)
    if r.returncode: return 'FSCK: ' + (r.stdout + r.stderr)[-500:]
    def export(extra):
        out = os.path.join(a.work, 'out'); shutil.rmtree(out, ignore_errors=True)
        rr = subprocess.run([os.path.join(a.hfs, 'hyperfs-export')] + extra + [img, out], capture_output=True, text=True)
        return (None, rr.stderr[-400:]) if rr.returncode else (tree(out), None)
    have, err = export([])
    if err: return 'EXPORT: ' + err
    if k is not None:
        e = compare(have, states[k], touched.get(k + 1, set()))
        if e: return f'DUREVOLE (punto {k}): {e}'
        for name, (created, deleted) in snaps.items():
            if k >= created + 1 and (deleted is None or k < deleted):
                have, err = export(['--snapshot', name])
                if err: return f'EXPORT snapshot {name}: {err}'
                e = compare(have, states[created], set())
                if e: return f'SNAPSHOT {name}: {e}'
    return None

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('base'); ap.add_argument('log'); ap.add_argument('model')
    ap.add_argument('--work', required=True); ap.add_argument('--hfs', required=True)
    ap.add_argument('--samples', type=int, default=60); ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--keep', type=int, default=0, help='immagini di crash da conservare per montarle nel kernel')
    a = ap.parse_args()
    rng = random.Random(a.seed)
    ents = parse_log(a.log)
    states, touched, snaps = parse_model(a.model)
    marks = [(i, int(e['mark'][1:])) for i, e in enumerate(ents) if 'mark' in e and e['mark'].startswith('m')]
    if not marks or len(states) < 2: sys.exit('nessun punto durevole: prova vuota')
    first = next(i for i, e in enumerate(ents) if 'mark' in e and e['mark'] == 'inizio')
    barriers = [i for i, e in enumerate(ents) if 'mark' not in e and e['flags'] & (FLUSH | FUA) and i > first]
    pts = set(rng.randrange(first + 1, len(ents) + 1) for _ in range(a.samples * 2 // 3))
    pts |= set(rng.choice(barriers) + rng.choice((0, 1, 2)) for _ in range(a.samples // 3))
    pts |= set(m[0] + 1 for m in rng.sample(marks, min(len(marks), 6)))
    pts = sorted(p for p in pts if first < p <= len(ents))
    os.makedirs(a.work, exist_ok=True)
    keep = set(rng.sample(range(len(pts)), min(a.keep, len(pts))))
    bad = kept = 0
    for n, P in enumerate(pts):
        prob = rng.choice((0.0, 0.25, 0.5, 0.75, 1.0))
        sure, chosen = build_state(ents, P, rng, prob)
        img = os.path.join(a.work, 's.img'); shutil.copyfile(a.base, img)
        with open(img, 'r+b') as f:
            for i in sure + chosen:
                f.seek(ents[i]['sector'] * 512); f.write(ents[i]['data'])
        done = [k for i, k in marks if i < P]
        k = done[-1] if done else None
        err = check_image(a, img, states, touched, snaps, k)
        print(f'[{n + 1}/{len(pts)}] crash dopo {P}/{len(ents)} voci (p={prob}), punto durevole {k}: {err or "ok"}', flush=True)
        if err: bad += 1; shutil.copyfile(img, os.path.join(a.work, f'bad{bad}.img'))
        if n in keep and not err and k is not None:       # prima del primo punto durevole non c'e' uno stato atteso
            kept += 1; shutil.copyfile(img, os.path.join(a.work, f'keep{kept}.img'))
            with open(os.path.join(a.work, f'keep{kept}.state'), 'w') as f:        # cio' che il kernel deve trovare montandola
                if k is not None:
                    skip = touched.get(k + 1, set())
                    for name in skip: f.write(f'F X {name} 0 0 0\n')
                    for name, s in states[k].items():
                        if name not in skip: f.write(f'F - {name} {s[0]} {s[1]} {s[2]}\n')
    print(f'RISULTATO: {len(pts)} punti di crash, {bad} inconsistenti, {kept} immagini conservate, punti durevoli {len(states)}, snapshot {len(snaps)}')
    sys.exit(1 if bad else 0)

if __name__ == '__main__':
    main()

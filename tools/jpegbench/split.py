#!/usr/bin/env python3
"""Divide un manifesto 80/20 per gruppi: copie e scatti della stessa sequenza (o cartella) restano insieme.
Uso: split.py <manifesto> <sviluppo.jsonl> <verifica.jsonl>"""
import datetime, json, sys, random
rows = [json.loads(l) for l in open(sys.argv[1])]
parent = {}
def find(x):
    while parent.setdefault(x, x) != x:
        parent[x] = parent[parent[x]]
        x = parent[x]
    return x
# gruppo di scatti: stessa sequenza, con pause di al massimo 30 secondi; senza data, la cartella
def stamp(r):
    try:
        return datetime.datetime.strptime(r.get("time", "")[:19], "%Y:%m:%d %H:%M:%S")
    except ValueError:
        return None
last, shot = None, 0
for t, r in sorted(((stamp(r), r) for r in rows if stamp(r)), key=lambda x: (x[0], x[1]["id"])):
    if last is None or (t - last).total_seconds() > 30:
        shot += 1
    last = t
    parent[find(("s", r["sha256"]))] = find(("g", shot))
for r in rows:
    if not stamp(r):
        key = ("c", r["rel"].rsplit("/", 1)[0] if "/" in r["rel"] else r["sha256"])
        parent[find(("s", r["sha256"]))] = find(key)
groups = sorted({find(("s", r["sha256"])) for r in rows}, key=str)
random.Random(42).shuffle(groups)
count = {}
for r in rows:
    count[find(("s", r["sha256"]))] = count.get(find(("s", r["sha256"])), 0) + 1
test, n = set(), 0
for g in groups:
    if n >= len(rows) // 5:
        break
    if n + count[g] <= len(rows) * 3 // 10:
        test.add(g)
        n += count[g]
for path, want in ((sys.argv[2], False), (sys.argv[3], True)):
    with open(path, "w") as f:
        for r in rows:
            if (find(("s", r["sha256"])) in test) == want:
                f.write(json.dumps(r, separators=(",", ":"), ensure_ascii=False) + "\n")
print(f"{len(groups)} gruppi; verifica {n} file su {len(rows)}")

# Uso: jxlenc.py <manifest.jsonl> <cartella> <elenco>
# Converte ogni JPEG distinto in JPEG XL (cjxl -e 7, verificato con djxl) e scrive l'elenco per jxlserve.
import sys, os, json, time, subprocess, resource
from multiprocessing import Pool
manifest, out, lst = sys.argv[1:4]
os.makedirs(out, exist_ok=True)
items = [json.loads(l) for l in open(manifest)]
uniq = {}
for x in items: uniq.setdefault(x["sha256"], x["root"] + "/" + x["rel"])
def one(t):
    h, p = t; j = f"{out}/{h}.jxl"; o = f"{out}/{h}.tmp.jpg"; n = os.path.getsize(p)
    ok = subprocess.run(["cjxl", p, j, "--lossless_jpeg=1", "-e", "7", "--num_threads=0", "--quiet"], capture_output=True).returncode == 0 \
        and subprocess.run(["djxl", j, o, "--num_threads=0", "--quiet"], capture_output=True).returncode == 0 \
        and os.path.exists(o) and open(o, "rb").read() == open(p, "rb").read() and os.path.getsize(j) < n
    if os.path.exists(o): os.remove(o)
    if not ok and os.path.exists(j): os.remove(j)
    return h, (j, 1, os.path.getsize(j)) if ok else (p, 0, n), n
t0 = time.time()
with Pool(64) as pool: res = list(pool.imap_unordered(one, list(uniq.items()), 1))
u = resource.getrusage(resource.RUSAGE_CHILDREN)
m = {h: v for h, v, _ in res}
open(lst, "w").writelines(f"{m[x['sha256']][0]}\t{m[x['sha256']][1]}\t{x['sha256']}\n" for x in items)
print(json.dumps({"distinti": len(res), "originali": sum(n for *_, n in res), "archivio": sum(v[2] for _, v, _ in res), "non_convertiti": sum(1 for _, v, _ in res if not v[1]),
                  "secondi": round(time.time() - t0, 1), "cpu_secondi": round(u.ru_utime + u.ru_stime, 1)}))

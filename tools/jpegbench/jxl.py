# JPEG XL senza perdita (cjxl --lossless_jpeg=1 -e 7) per ogni JPEG distinto, con ritorno verificato byte per byte,
# poi scelta per file fra JPEG XL e la variante R di jpegbench. Stampa solo aggregati; temporanei in /dev/shm.
import sys, os, json, time, random, shutil, tempfile, subprocess, resource
from multiprocessing import Pool
manifest, arc = sys.argv[1], sys.argv[2]
tmp = tempfile.mkdtemp(dir="/dev/shm")

def run(*a):
    return subprocess.run(a, capture_output=True).returncode == 0

def one(t):
    sha, path = t
    d = open(path, "rb").read(); j = f"{tmp}/{sha}.jxl"; o = f"{tmp}/{sha}.out.jpg"
    size, zs, ok = len(d), 0, False
    if run("cjxl", path, j, "--lossless_jpeg=1", "-e", "7", "--num_threads=0", "--quiet") and run("djxl", j, o, "--num_threads=0", "--quiet") and os.path.exists(o) and open(o, "rb").read() == d:
        x = os.path.getsize(j)
        if x < len(d):
            size, ok = x, True
            zs = len(subprocess.run(["zstd", "-19", "-q", "-c", j], capture_output=True, check=True).stdout)
    if os.path.exists(o): os.remove(o)
    if not ok and os.path.exists(j): os.remove(j)
    return sha, len(d), size, ok, zs

def archive(p):                                   # indice di JPB1: sha del file -> (metodo, byte)
    b = open(p, "rb").read(); i = 4
    def v():
        nonlocal i; r = s = 0
        while True:
            c = b[i]; i += 1; r |= (c & 127) << s; s += 7
            if c < 128: return r
    dicts = 0
    for _ in range(v()):
        i += 2; v(); n = v(); i += n + 32; dicts += n
    for _ in [v() for _ in range(v())]: pass
    out = {}
    for _ in range(v()):
        n = v(); i += n; v(); h = b[i:i+32].hex(); i += 32; m = b[i]; i += 1; v(); v(); out[h] = (m, v())
    return out, dicts

items = {}
for l in open(manifest):
    x = json.loads(l); items.setdefault(x["sha256"], x["root"] + "/" + x["rel"])
t0 = time.time()
with Pool(64) as pool: res = list(pool.imap_unordered(one, list(items.items()), 1))
wall = time.time() - t0
u = resource.getrusage(resource.RUSAGE_CHILDREN)
r, model = archive(arc)
S = {k: sum(f(x) for x in res) for k, f in {
    "originali": lambda x: x[1], "jxl": lambda x: x[2], "r": lambda x: r[x[0]][1], "migliore": lambda x: min(x[2], r[x[0]][1])}.items()}
S["r"] += model; S["migliore"] += model
ok = [x for x in res if x[3]]
# tempo di ricostruzione di un file: 200 richieste, un thread, avvio di djxl compreso
rng = random.Random(42); ms = []
for _ in range(200):
    x = rng.choice(res); j = f"{tmp}/{x[0]}.jxl"; o = f"{tmp}/l.jpg"; a = time.perf_counter()
    if x[3]: run("djxl", j, o, "--num_threads=0", "--quiet")
    else: open(o, "wb").write(open(items[x[0]], "rb").read())
    ms.append((time.perf_counter() - a) * 1000)
ms.sort()
print(json.dumps({"distinti": len(res), **S, "modello_R": model, "jxl_file": len(ok), "jxl_non_reversibili_o_piu_grandi": len(res) - len(ok),
    "jxl_byte_non_convertiti": sum(x[1] for x in res if not x[3]), "vince_R": sum(1 for x in res if r[x[0]][1] < x[2]), "vince_jxl": sum(1 for x in res if x[2] < r[x[0]][1]),
    "jxl_dei_convertiti": sum(x[2] for x in ok), "zstd19_sul_jxl": sum(min(x[2], x[4]) for x in ok),
    "secondi": round(wall, 1), "cpu_secondi": round(u.ru_utime + u.ru_stime, 1), "djxl_p50_ms": round(ms[100], 1), "djxl_p95_ms": round(ms[190], 1)}))
shutil.rmtree(tmp)

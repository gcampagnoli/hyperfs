# Confronto con zstd -3 per file (solo aggregati): PDF intero contro PDF scomposto con i flussi JPEG fuori.
import sys, json, hashlib, subprocess
from multiprocessing import Pool
def z(b): return len(subprocess.run(["zstd", "-3", "-q", "-c"], input=b, capture_output=True, check=True).stdout)
def jpegs(d):
    p = 0; out = []
    while True:
        p = d.find(b"stream", p)
        if p < 0: return out
        a = p = p + 6
        if d[a:a+1] == b"\r": a += 1
        if d[a:a+1] != b"\n" or d[a+1:a+4] != b"\xff\xd8\xff": continue
        a += 1; e = d.find(b"endstream", a)
        if e < 0: return out
        end = d[a:e].rfind(b"\xff\xd9")
        if end < 0: continue
        out.append((a, a + end + 2)); p = e + 9
def one(path):
    d = open(path, "rb").read(); cuts = jpegs(d); sk = bytearray(); last = 0; st = []
    for a, b in cuts: sk += d[last:a]; last = b; st.append(d[a:b])
    sk += d[last:]
    return z(d), len(sk), z(bytes(sk)), len(d), [(hashlib.sha256(s).digest(), len(s), z(s)) for s in st]
seen = {}
for l in open(sys.argv[1]):
    j = json.loads(l); seen.setdefault(j["sha256"], j["root"] + "/" + j["rel"])
t = dict(pdf=0, pdf_byte=0, pdf_zstd=0, scheletro=0, scheletro_zstd=0, con_jpeg=0, flussi=0, flussi_byte=0, flussi_distinti=0, flussi_distinti_byte=0, flussi_distinti_zstd=0)
u = set()
with Pool(32) as pool:
    for zd, ns, zs, n, st in pool.imap_unordered(one, list(seen.values()), 4):
        t["pdf"] += 1; t["pdf_byte"] += n; t["pdf_zstd"] += zd; t["scheletro"] += ns; t["scheletro_zstd"] += zs; t["con_jpeg"] += bool(st)
        for h, m, mz in st:
            t["flussi"] += 1; t["flussi_byte"] += m
            if h not in u: u.add(h); t["flussi_distinti"] += 1; t["flussi_distinti_byte"] += m; t["flussi_distinti_zstd"] += mz
print(json.dumps(t))

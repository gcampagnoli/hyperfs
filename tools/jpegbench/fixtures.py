#!/usr/bin/env python3
"""Genera le fixture JPEG sintetiche (unico punto in cui si creano nuove immagini). Uso: fixtures.py <cartella>. Serve Pillow."""
import io, os, random, sys, shutil
from PIL import Image

out = sys.argv[1]
random.seed(42)

def scene(w, h, dx=0, dy=0, kind="mix"):
    """Sorgente deterministica: gradienti, bordi, trame e rumore, traslabile di (dx, dy) pixel."""
    im = Image.new("RGB", (w, h))
    px = im.load()
    for y in range(h):
        for x in range(w):
            X, Y = x + dx, y + dy
            if kind == "flat":
                v = (120, 120, 120)
            elif kind == "edges":
                v = (255, 255, 255) if (X // 13 + Y // 11) % 2 else (0, 0, 0)
            elif kind == "noise":
                n = random.Random(X * 100003 + Y).getrandbits(24)
                v = (n & 255, n >> 8 & 255, n >> 16)
            else:
                v = ((X * 3 + Y) % 256, (X * Y // 7) % 256, (((X // 5) ^ (Y // 3)) * 17) % 256)
            px[x, y] = v
    return im

def save(rel, im, **kw):
    p = os.path.join(out, rel)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    im.save(p, "JPEG", **kw)
    return p

for w, h in ((8, 8), (17, 19), (33, 31)):
    src = scene(w, h)
    for mode, sub in (("L", None), ("RGB", 0), ("RGB", 1), ("RGB", 2)):
        for prog in (False, True):
            for rst in (0, 1):
                for opt in (False, True):
                    kw = dict(quality=85, progressive=prog, optimize=opt, restart_marker_blocks=rst)
                    if sub is not None:
                        kw["subsampling"] = sub
                    save(f"casi/{w}x{h}-{mode}{sub}-p{int(prog)}r{rst}o{int(opt)}.jpg", src.convert(mode), **kw)

for d in (0, 1, 7, 8, 16):
    for sub in (0, 2):
        save(f"traslazioni/s{sub}-d{d}.jpg", scene(256, 192, dx=d), quality=90, subsampling=sub)
for kind in ("flat", "edges", "noise", "mix"):
    save(f"estremi/{kind}.jpg", scene(256, 256, kind=kind), quality=90)

base = scene(320, 240)
ex = Image.Exif(); ex[0x9003] = "2026:12:23 10:00:00"; ex[0x010F] = "Fixture"
a = save("casi/exif.jpg", base, quality=88, exif=ex.tobytes())
save("casi/icc-suddiviso.jpg", base, quality=88, icc_profile=bytes(random.getrandbits(8) for _ in range(150000)))
save("casi/commento.jpg", base, quality=88, comment=b"commento di prova")
thumb = io.BytesIO(); base.resize((64, 48)).save(thumb, "JPEG")
data = open(a, "rb").read()
payload = b"Exif\0\0" + thumb.getvalue()
open(os.path.join(out, "casi/miniatura.jpg"), "wb").write(data[:2] + b"\xff\xe1" + (len(payload) + 2).to_bytes(2, "big") + payload + data[2:])
open(os.path.join(out, "casi/dopo-eoi.jpg"), "wb").write(data + b"dati aggiunti dopo la fine" * 10)
open(os.path.join(out, "casi/troncato.jpg"), "wb").write(data[: len(data) * 2 // 3])
open(os.path.join(out, "casi/non-jpeg.jpg"), "wb").write(b"non sono un jpeg")
os.makedirs(os.path.join(out, "controlli"), exist_ok=True)
for i in range(3):
    shutil.copy(a, os.path.join(out, f"controlli/copia{i}.jpg"))
    c = f"commento {i}".encode()
    open(os.path.join(out, f"controlli/stesso-flusso{i}.jpg"), "wb").write(data[:2] + b"\xff\xfe" + (len(c) + 2).to_bytes(2, "big") + c + data[2:])

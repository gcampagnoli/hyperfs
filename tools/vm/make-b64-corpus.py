#!/usr/bin/env python3
"""Posta sintetica con allegati base64 e casi limite. uso: make-b64-corpus.py <cartella>"""
import base64, os, random, sys

r = random.Random(11)
out = sys.argv[1]
os.makedirs(out + "/mail", exist_ok=True)
words = "posta allegato fattura riunione domani grazie saluti contratto foto elenco".split()

def text(n):
    return (" ".join(r.choice(words) for _ in range(n)) + "\n").encode()

def b64(data, width, eol):
    e = base64.b64encode(data)
    return b"".join(e[i:i + width] + eol for i in range(0, len(e), width))

def mail(body):
    return b"Return-Path: <x@example.org>\nSubject: prova\n\n" + text(30) + body + b"--fine--\n" + text(8)

atts = [r.randbytes(n) for n in (900, 1500, 4096, 57 * 100, 57 * 100 + 1, 57 * 100 + 2, 90112, 90113, 300000)]
atts.append(text(30000))                                   # allegato comprimibile
atts.append(bytes(200000))                                 # zeri: chunk di lunghezza massima
files = {}
for i, a in enumerate(atts):
    for j, (w, eol) in enumerate(((76, b"\n"), (76, b"\r\n"), (60, b"\n"), (72, b"\r\n"))):
        files[f"m{i:02d}-{j}"] = mail(b64(a, w, eol))
files["due"] = mail(b64(atts[2], 76, b"\n") + text(3) + b64(atts[6], 76, b"\n"))
files["attaccati"] = mail(b64(atts[3], 76, b"\n") + b64(atts[2], 76, b"\n"))
files["senza-testo"] = b64(atts[6], 76, b"\n")             # il file e' solo base64
files["non-canonico"] = mail((b"A" * 76 + b"\n") * 40 + b"QR==\n")
files["troncato"] = mail(b64(atts[6], 76, b"\n"))[:100000]
files["larga"] = mail(b64(atts[8], 4096, b"\n"))
files["grande"] = mail(b"".join(text(5) + b64(r.randbytes(400000), 76, b"\r\n") for _ in range(6)))   # piu' campate
for name, data in files.items():
    open(f"{out}/mail/{name}", "wb").write(data)
open(f"{out}/negativo", "wb").write(mail(b64(atts[6], 76, b"\n")))
print(len(files) + 1, "file,", sum(map(len, files.values())), "byte")

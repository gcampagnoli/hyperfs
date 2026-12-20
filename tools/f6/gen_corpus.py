#!/usr/bin/env python3
"""Genera, in modo deterministico, tre insiemi di prova per F6 (NESSUN dato reale):

  rappresentativo/   Maildir sintetiche con i casi del documento di progetto: conversazioni con citazioni, inoltri,
                     consegna a piu' destinatari, newsletter con modelli HTML, firme e avvisi legali, allegati
                     distribuiti a piu' destinatari (anche con codifica MIME diversa), notifiche automatiche.
  ripetizioni/       un messaggio con ripetizioni controllate (stesso corpo, intestazioni diverse).
  incomprimibile/    messaggi con corpo casuale.

Uso: gen_corpus.py <cartella> [scala]   (scala 1.0 ~ 60 MB complessivi)
"""
import base64, os, random, sys, hashlib

root = sys.argv[1]
scale = float(sys.argv[2]) if len(sys.argv) > 2 else 1.0
R = random.Random(20261220)

# vocabolario con distribuzione di Zipf: il testo si comprime come un testo naturale (circa 3:1 con zstd)
syll = ["ba","be","bi","bo","ca","ce","ci","co","cu","da","de","di","do","fa","fe","fi","fo","ga","ge","gi","la","le","li","lo","ma","me","mi","mo","na","ne","ni","no","pa","pe","pi","po","ra","re","ri","ro","sa","se","si","so","ta","te","ti","to","va","ve","vi","vo","zza","tt","nn","rr","sc","gn","qu","st","pr","tr"]
vocab = []
for i in range(4000):
    vocab.append("".join(R.choice(syll) for _ in range(R.choice([1,2,2,2,3,3,4]))))
weights = [1.0 / (i + 1) ** 1.05 for i in range(len(vocab))]

def words(n):
    return R.choices(vocab, weights, k=n)

def paragraph(nw=None):
    nw = nw or R.randint(20, 90)
    w = words(nw)
    out, line = [], []
    for x in w:
        line.append(x)
        if len(" ".join(line)) > 68:
            out.append(" ".join(line)); line = []
    if line: out.append(" ".join(line))
    return "\n".join(out)

def body(paras=None):
    paras = paras or R.randint(1, 6)
    return "\n\n".join(paragraph() for _ in range(paras))

domains = ["azienda.example", "studio-rossi.example", "mail.example.org", "scuola.example", "negozio.example", "comune.example"]
people = []
for i in range(60):
    name = "".join(R.choice(syll) for _ in range(3)).capitalize()
    sur = "".join(R.choice(syll) for _ in range(3)).capitalize()
    dom = R.choice(domains)
    sig = f"-- \n{name} {sur}\n{R.choice(['Responsabile','Ufficio','Segreteria','Direzione','Amministrazione'])} {words(1)[0]}\nTel. 0{R.randint(10,99)} {R.randint(100000,999999)}\n{name.lower()}.{sur.lower()}@{dom}\n"
    if R.random() < 0.4:
        sig += "\nQuesto messaggio e' riservato e destinato esclusivamente al destinatario indicato. " + paragraph(60) + "\n"
    people.append((name, sur, dom, sig))

users = [f"u{i:02d}" for i in range(1, 13)]
msgid = [0]
def mid(dom="mail.local"):
    msgid[0] += 1
    return f"<{R.getrandbits(48):012x}.{msgid[0]}@{dom}>"

def rfc_date(i):
    return f"Mon, {1 + i % 28} Jan 2026 {i % 24:02d}:{(i * 7) % 60:02d}:{(i * 13) % 60:02d} +0100"

def header(frm, to, subj, i, extra="", rcpt_user="u01", hops=2, ctype='text/plain; charset="utf-8"', mid_=None):
    h = f"Delivered-To: {rcpt_user}@mail.local\n"
    for k in range(hops):
        h += f"Received: from mx{k}.{frm[2]} (mx{k}.{frm[2]} [192.0.2.{R.randint(1,250)}])\n\tby mail.local with ESMTPS id {R.getrandbits(40):010x}; {rfc_date(i)}\n"
    h += f"Return-Path: <{frm[0].lower()}.{frm[1].lower()}@{frm[2]}>\n"
    h += f"From: {frm[0]} {frm[1]} <{frm[0].lower()}.{frm[1].lower()}@{frm[2]}>\nTo: {to}\nSubject: {subj}\nDate: {rfc_date(i)}\n"
    h += f"Message-ID: {mid_ or mid(frm[2])}\nMIME-Version: 1.0\n{extra}Content-Type: {ctype}\nContent-Transfer-Encoding: 8bit\n\n"
    return h

files = {}   # percorso relativo -> byte
counter = [0]
def deliver(base, user, text, folder=None):
    if isinstance(text, tuple): text = text[0].encode() + text[1]
    counter[0] += 1
    folder = folder or R.choice(["cur", "cur", "cur", "new"])
    name = f"{1766000000 + counter[0]}.M{counter[0]}P{R.randint(100,9999)}.mail,S={len(text)}:2,{'S' if folder == 'cur' else ''}"
    files[f"{base}/{user}/Maildir/{folder}/{name}"] = text.encode("utf-8") if isinstance(text, str) else text

def quote(t, depth=1):
    return "\n".join(("> " * depth) + l for l in t.split("\n"))

def b64(data, width=76):
    s = base64.b64encode(data).decode()
    return "\n".join(s[i:i + width] for i in range(0, len(s), width))

def multipart(frm, to, subj, i, text, attachments, rcpt, width=76, boundary=None):
    b = boundary or f"----=_Part_{R.getrandbits(40):x}"
    h = header(frm, to, subj, i, rcpt_user=rcpt, ctype=f'multipart/mixed; boundary="{b}"')
    m = h + f"--{b}\nContent-Type: text/plain; charset=utf-8\n\n{text}\n"
    for (fname, ctype, data) in attachments:
        m += f"--{b}\nContent-Type: {ctype}; name=\"{fname}\"\nContent-Transfer-Encoding: base64\nContent-Disposition: attachment; filename=\"{fname}\"\n\n{b64(data, width)}\n"
    return m + f"--{b}--\n"

B = "rappresentativo"
N = lambda x: max(1, int(x * scale))

# --- conversazioni con citazioni annidate
for t in range(N(260)):
    a, b_ = R.sample(people, 2)
    subj = " ".join(words(R.randint(2, 6)))
    thread = []
    ru = R.sample(users, 2)
    for k in range(R.randint(2, 9)):
        frm, to = (a, b_) if k % 2 == 0 else (b_, a)
        txt = body(R.randint(1, 3))
        if thread:
            txt += "\n\nIl giorno " + rfc_date(k) + f", {to[0]} {to[1]} ha scritto:\n" + quote(thread[-1][1].split("\n-- \n")[0], 1)
            if len(thread) > 1 and R.random() < 0.6:
                txt += "\n" + quote(thread[-2][1].split("\n-- \n")[0], 2)
        txt += "\n\n" + frm[3]
        thread.append((frm, txt))
        text = header(frm, f"{to[0]} {to[1]} <{to[0].lower()}.{to[1].lower()}@{to[2]}>", ("Re: " if k else "") + subj, t * 10 + k, rcpt_user=ru[k % 2]) + txt
        deliver(B, ru[k % 2], text)
        # inoltro occasionale: tutto il messaggio incollato in un altro
        if R.random() < 0.08:
            c = R.choice(people)
            fw = f"Vedi sotto.\n\n---------- Messaggio inoltrato ----------\nDa: {frm[0]} {frm[1]}\nOggetto: {subj}\n\n{txt}"
            deliver(B, R.choice(users), header(c, "a", "Fwd: " + subj, t * 10 + k) + fw)

# --- consegna a piu' destinatari (stesso corpo, intestazioni diverse)
for t in range(N(120)):
    frm = R.choice(people)
    subj = " ".join(words(R.randint(2, 6)))
    txt = body(R.randint(2, 5)) + "\n\n" + frm[3]
    for u in R.sample(users, R.randint(2, 6)):
        deliver(B, u, header(frm, "lista@" + frm[2], subj, t, rcpt_user=u, mid_=f"<m{t}@{frm[2]}>") + txt)

# --- newsletter: modello HTML condiviso + contenuto variabile
for s in range(6):
    dom = f"news{s}.example"
    tpl_head = "<html><head><style>" + " ".join(f".c{i}{{margin:{i}px;padding:{i%7}px;color:#{R.getrandbits(24):06x}}}" for i in range(120)) + "</style></head><body><table width='600'>" + "".join(f"<tr><td class='c{i%120}'><img src='https://cdn.{dom}/img/{R.getrandbits(32):x}.png'></td></tr>" for i in range(40))
    tpl_foot = "</table><p>" + paragraph(90) + "</p><a href='https://" + dom + "/disiscrizione?u={u}'>Disiscriviti</a></body></html>\n"
    frm = ("Redazione", f"News{s}", dom, "")
    for issue in range(N(14)):
        art = "".join(f"<tr><td><h2>{' '.join(words(5))}</h2><p>{paragraph()}</p></td></tr>" for _ in range(R.randint(3, 8)))
        for u in R.sample(users, R.randint(4, 12)):
            text = header(frm, u + "@mail.local", f"Newsletter {s} numero {issue}", issue, rcpt_user=u, ctype='text/html; charset="utf-8"') + tpl_head + art + tpl_foot.replace("{u}", u)
            deliver(B, u, text)

# --- allegati distribuiti a piu' destinatari; alcuni ricodificati con altra larghezza di riga
pool = []
for a in range(N(40)):
    kind = R.choice(["pdf", "jpg", "xlsx", "docx"])
    sz = R.randint(30, 400) * 1024
    # contenuto parzialmente comprimibile (documenti) o casuale (immagini)
    if kind in ("pdf", "docx", "xlsx"):
        data = ("%PDF-1.7\n" + "\n".join(paragraph(40) for _ in range(sz // 400))).encode()[:sz] + os.urandom(sz // 6)
    else:
        data = b"\xff\xd8\xff\xe0" + R.randbytes(sz)
    pool.append((f"documento{a}.{kind}", {"pdf": "application/pdf", "jpg": "image/jpeg", "xlsx": "application/vnd.ms-excel", "docx": "application/msword"}[kind], data))
for a in range(N(100)):
    att = R.choice(pool)
    frm = R.choice(people)
    txt = body(R.randint(1, 2)) + "\n\n" + frm[3]
    for u in R.sample(users, R.randint(1, 5)):
        width = 76 if R.random() < 0.8 else 64
        deliver(B, u, multipart(frm, u + "@mail.local", "Documento " + att[0], a, txt, [att], u, width))

# --- notifiche automatiche (stesso modello, numeri diversi)
for t in range(N(300)):
    u = R.choice(users)
    txt = f"Il job {R.getrandbits(32):x} e' terminato con stato {R.choice(['OK', 'ERRORE', 'ATTENZIONE'])}.\nDurata: {R.randint(1, 5000)} s\nRepository: https://git.azienda.example/progetti/{R.choice(['alfa','beta','gamma'])}\n\n" + "Dettagli completi sul portale. Non rispondere a questo messaggio.\n"
    deliver(B, u, header(("Notifiche", "CI", "ci.azienda.example", ""), u + "@mail.local", f"[CI] build {t}", t, rcpt_user=u) + txt)

# --- ripetizioni controllate: stesso corpo da 200 KB, 100 copie con intestazioni diverse
big = (body(30) + "\n")
big = (big * (200 * 1024 // len(big) + 1))[:200 * 1024]
for k in range(N(100)):
    deliver("ripetizioni", "u01", header(people[k % len(people)], "x@y", "copia %d" % k, k, rcpt_user="u01") + big)

# --- incomprimibile: corpo casuale
for k in range(N(100)):
    deliver("incomprimibile", "u01", (header(people[k % len(people)], "x@y", "casuale %d" % k, k, rcpt_user="u01", ctype="application/octet-stream"), R.randbytes(150 * 1024)))

tot = {}
for p, d in files.items():
    full = os.path.join(root, p)
    os.makedirs(os.path.dirname(full), exist_ok=True)
    with open(full, "wb") as f: f.write(d)
    tot[p.split("/")[0]] = tot.get(p.split("/")[0], 0) + len(d)
for k, v in tot.items():
    print(f"{k}: {sum(1 for p in files if p.startswith(k + '/'))} file, {v/1e6:.1f} MB")

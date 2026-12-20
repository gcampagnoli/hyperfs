import os, sys, sqlite3, time, shutil
r = sys.argv[1]
shutil.rmtree(r, ignore_errors=True)
os.makedirs(r + "/vecchi"); os.makedirs(r + "/nuovi/sotto/profondo")
MiB = 1 << 20
with open(r + "/vecchi/testo.txt", "w") as f:
    i = 0
    while f.tell() < 4 * MiB:
        f.write("riga %08d: il gatto dorme sul divano e la posta arriva %d\n" % (i, i * 7)); i += 1
cas = os.urandom(4 * MiB)
open(r + "/vecchi/casuale.bin", "wb").write(cas)
open(r + "/vecchi/copia_casuale.bin", "wb").write(cas)
os.link(r + "/vecchi/casuale.bin", r + "/vecchi/hardlink.bin")
with open(r + "/nuovi/sparso.img", "wb") as f:
    f.truncate(16 * MiB); f.seek(8 * MiB); f.write(os.urandom(MiB))
db = sqlite3.connect(r + "/nuovi/History"); db.execute("create table t(x)")
db.executemany("insert into t values(?)", [("url %d" % i,) for i in range(5000)]); db.commit(); db.close()
os.symlink("../vecchi", r + "/nuovi/link")
os.mkfifo(r + "/nuovi/fifo")
open(r + "/nuovi/spostato.bin", "wb").write(b"x" * 100 + cas)
open(r + "/nuovi/sotto/profondo/blocchi.bin", "wb").write(cas[:2 * MiB] + os.urandom(2 * MiB))
open(r + "/nuovi/vuoto.txt", "wb").close()
open(r + "/nuovi/foto.jpg", "wb").write(b"\xff\xd8\xff\xe0" + os.urandom(MiB))
open(r + "/nuovi/senza_estensione", "wb").write(b"PK\x03\x04" + os.urandom(1000))
vecchio = time.time() - 400 * 86400
for n in ("testo.txt", "casuale.bin"):
    os.utime(r + "/vecchi/" + n, (vecchio, vecchio))
os.utime(r + "/vecchi/copia_casuale.bin", (time.time() - 10*86400, time.time() - 200 * 86400))
print("ok")

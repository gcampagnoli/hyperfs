#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
misura_fs.py - quanto spazio e' inattivo, comprimibile e duplicato?

Analizza una cartella o un intero disco in sola lettura e produce un rapporto su:
  * eta' dei file dall'ultima modifica e, se il sistema la registra,
    dall'ultimo accesso;
  * risparmio stimato con la compressione (zstd se disponibile, altrimenti zlib);
  * duplicati esatti di file interi;
  * duplicati a blocchi fissi, stimati campionando i blocchi in base al contenuto;
  * blocchi composti solo da zeri.
I risultati sono divisi per eta', per tipo di file e per cartella.

Funziona su Linux (Gentoo, Ubuntu, ...) e su Windows con Python 3.8 o successivo,
senza dipendenze obbligatorie. Per misurare con zstd serve il modulo "zstandard"
oppure Python 3.14, che include compression.zstd.

Esempi
  Linux:    sudo python3 misura_fs.py / --json radice.json
            python3 misura_fs.py ~/Scaricati --profondita 1
  Windows:  py misura_fs.py C:\\ --json disco_c.json --testo disco_c.txt
            py misura_fs.py "$env:USERPROFILE\\Downloads"

Il programma non modifica, sposta o cancella alcun file. Su Linux apre i file
con O_NOATIME quando possibile, per non alterare la data di ultimo accesso, e
chiede al kernel di non tenere in cache i dati letti.
"""

import argparse
import hashlib
import json
import os
import platform
import re
import stat as stat_mod
import subprocess
import sys
import time
import zlib
from fnmatch import fnmatch
from math import gcd

VERSIONE = "1.1"
WINDOWS = os.name == "nt"
GIORNO = 86400.0
SQLITE_MAGIA = b"SQLite format 3\x00"

# Attributi di file di Windows (alcuni mancano nel modulo stat)
FA_SPARSE_FILE = 0x200
FA_REPARSE_POINT = 0x400
FA_OFFLINE = 0x1000
FA_RECALL_ON_OPEN = 0x40000
FA_RECALL_ON_DATA_ACCESS = 0x400000
FA_NON_LOCALE = FA_OFFLINE | FA_RECALL_ON_OPEN | FA_RECALL_ON_DATA_ACCESS
# Reparse point dei file "su richiesta" di OneDrive e simili: si attraversano
TAG_CLOUD_MASCHERA = 0xFFFF0FFF
TAG_CLOUD = 0x9000001A

# File system virtuali che non si leggono mai, nemmeno con --tutti-i-fs
FS_VIRTUALI = {
    "proc", "sysfs", "devtmpfs", "devpts", "cgroup", "cgroup2", "securityfs",
    "debugfs", "tracefs", "pstore", "bpf", "configfs", "fusectl", "mqueue",
    "hugetlbfs", "autofs", "binfmt_misc", "efivarfs", "rpc_pipefs", "nsfs",
    "selinuxfs", "ramfs",
}

FASCE_ETA = [
    ("meno di 1 giorno", 1),
    ("1-7 giorni", 7),
    ("7-30 giorni", 30),
    ("1-3 mesi", 90),
    ("3-12 mesi", 365),
    ("1-3 anni", 3 * 365),
    ("oltre 3 anni", float("inf")),
]

CATEGORIE_EST = {}


def _registra(categoria, estensioni):
    for est in estensioni.split():
        CATEGORIE_EST["." + est] = categoria


_registra("foto, audio e video",
          "jpg jpeg png gif webp heic heif avif tif tiff bmp cr2 cr3 nef arw dng "
          "psd mp4 m4v mov mkv webm avi wmv flv mpg mpeg m2ts mts 3gp mp3 m4a aac "
          "ogg oga opus flac wma wav aiff")
_registra("archivi e pacchetti",
          "zip 7z rar gz tgz xz txz bz2 tbz2 zst tzst lz4 lzma cab msi msix "
          "msixbundle appx appxbundle jar war whl nupkg deb rpm apk xpi crx snap "
          "tar cpio")
_registra("documenti office",
          "docx xlsx pptx docm xlsm pptm odt ods odp odg epub doc xls ppt rtf pages")
_registra("pdf", "pdf")
_registra("posta", "eml emlx msg mbox mbx")
_registra("testo e codice",
          "txt md rst csv tsv log json jsonl xml html htm xhtml css scss js mjs cjs "
          "ts tsx jsx py pyi c h cc cpp hpp cxx java kt rs go rb php pl sh bash zsh "
          "ps1 psm1 bat cmd yml yaml toml ini cfg conf properties sql vcf "
          "ics tex srt po svg ebuild patch diff")
_registra("programmi e librerie",
          "exe dll sys drv ocx scr mui so a o ko lib obj pyc pyd class wasm efi")
_registra("dischi virtuali e immagini",
          "vhd vhdx avhdx vmdk vdi qcow2 qcow img iso wim esd swm vmem vmsn hdd")
_registra("database",
          "db sqlite sqlite3 db3 ldb sst mdb accdb ost pst edb frm ibd myd myi "
          "db-wal db-shm db-journal sqlite-wal sqlite-shm sqlite-journal")

# Primi byte che rivelano il formato quando l'estensione non basta
MAGIE = [
    (b"PK\x03\x04", "archivi e pacchetti"),
    (b"\x1f\x8b", "archivi e pacchetti"),
    (b"\x28\xb5\x2f\xfd", "archivi e pacchetti"),
    (b"\xfd7zXZ\x00", "archivi e pacchetti"),
    (b"7z\xbc\xaf\x27\x1c", "archivi e pacchetti"),
    (b"Rar!\x1a\x07", "archivi e pacchetti"),
    (b"\xff\xd8\xff", "foto, audio e video"),
    (b"\x89PNG\r\n\x1a\n", "foto, audio e video"),
    (b"%PDF-", "pdf"),
    (b"Return-Path:", "posta"),
    (b"Received:", "posta"),
    (b"Delivered-To:", "posta"),
    (b"X-Original-To:", "posta"),
    (b"\x7fELF", "programmi e librerie"),
    (b"MZ", "programmi e librerie"),
    (b"vhdxfile", "dischi virtuali e immagini"),
    (b"QFI\xfb", "dischi virtuali e immagini"),
    (b"KDMV", "dischi virtuali e immagini"),
]


def categoria_da_nome(nome):
    return CATEGORIE_EST.get(os.path.splitext(nome)[1].lower(), "altro")


def categoria_da_testa(testa, categoria):
    """I database SQLite si riconoscono sempre; gli altri formati solo se
    l'estensione non ha gia' deciso il tipo."""
    if testa.startswith(SQLITE_MAGIA):
        return "database"
    if categoria == "altro":
        for magia, cat in MAGIE:
            if testa.startswith(magia):
                return cat
    return categoria


# ---------------------------------------------------------------- formattazione

def fb(n):
    """Byte in forma leggibile, con la virgola decimale."""
    n = float(n)
    for unita in ("B", "KiB", "MiB", "GiB", "TiB", "PiB"):
        if abs(n) < 1024 or unita == "PiB":
            if unita == "B":
                return "%d B" % n
            return ("%.1f %s" % (n, unita)).replace(".", ",")
        n /= 1024.0
    return str(n)


def fi(n):
    """Intero con il punto come separatore delle migliaia."""
    return "{:,}".format(int(n)).replace(",", ".")


def fp(x):
    """Frazione come percentuale; '-' se non disponibile."""
    if x is None:
        return "-"
    return ("%.1f%%" % (100.0 * x)).replace(".", ",")


def fr(a, b):
    return (float(a) / b) if b else None


def durata(secondi):
    secondi = int(secondi)
    h, resto = divmod(secondi, 3600)
    m, s = divmod(resto, 60)
    if h:
        return "%d h %02d min" % (h, m)
    if m:
        return "%d min %02d s" % (m, s)
    return "%d s" % s


def accorcia(testo, larghezza):
    """Taglia al centro, cosi' restano leggibili sia l'inizio sia la fine."""
    if len(testo) <= larghezza:
        return testo
    testa = (larghezza - 3) // 2
    return testo[:testa] + "..." + testo[-(larghezza - 3 - testa):]


def percorso_visibile(p):
    """Toglie il prefisso \\\\?\\ dei percorsi lunghi di Windows."""
    if WINDOWS:
        if p.startswith("\\\\?\\UNC\\"):
            return "\\\\" + p[8:]
        if p.startswith("\\\\?\\"):
            return p[4:]
    return p


def prepara_radice(percorso):
    radice = os.path.abspath(os.path.expanduser(percorso))
    if WINDOWS and not radice.startswith("\\\\?\\"):
        # Il prefisso permette di leggere percorsi oltre i 260 caratteri
        if radice.startswith("\\\\"):
            radice = "\\\\?\\UNC\\" + radice[2:]
        else:
            radice = "\\\\?\\" + radice
    return radice


# ------------------------------------------------------------------ compressione

def scegli_compressore(livello=3):
    prova = b"prova di compressione " * 64
    try:
        from compression import zstd as zstd314  # Python 3.14 e successivi

        def comprimi(dati):
            return zstd314.compress(dati, level=livello)

        comprimi(prova)
        return "zstd livello %d (compression.zstd)" % livello, comprimi
    except Exception:
        pass
    try:
        import zstandard

        compressore = zstandard.ZstdCompressor(level=livello)
        compressore.compress(prova)
        return "zstd livello %d (modulo zstandard)" % livello, compressore.compress
    except Exception:
        pass

    def comprimi_zlib(dati):
        return zlib.compress(dati, 6)

    return "zlib livello 6 (zstd non disponibile: risparmio sottostimato)", comprimi_zlib


# ------------------------------------------------------------- lettura dei file

def apri_in_lettura(percorso):
    flag = os.O_RDONLY | getattr(os, "O_BINARY", 0)
    if not WINDOWS:
        # Una FIFO comparsa al posto di un file non deve bloccare la lettura
        flag |= getattr(os, "O_NONBLOCK", 0)
    noatime = getattr(os, "O_NOATIME", 0)
    if noatime:
        try:
            return os.open(percorso, flag | noatime)
        except PermissionError:
            pass  # O_NOATIME richiede di essere proprietari del file o root
    return os.open(percorso, flag)


def consiglia(fd, quale):
    funzione = getattr(os, "posix_fadvise", None)
    costante = getattr(os, "POSIX_FADV_" + quale, None)
    if funzione is None or costante is None:
        return
    try:
        funzione(fd, 0, 0, costante)
    except OSError:
        pass


# ------------------------------------------------------------------- statistiche

class Stat(object):
    CAMPI = ("file", "byte", "allocati", "freddi", "letti_file", "letti",
             "c_in", "c_out", "zeri", "dup_file", "dup_blocchi_camp",
             "non_leggibili", "online", "non_campionati")
    __slots__ = CAMPI

    def __init__(self):
        for campo in self.CAMPI:
            setattr(self, campo, 0)

    def compressione(self):
        """Risparmio della compressione sui dati non nulli."""
        return (1.0 - float(self.c_out) / self.c_in) if self.c_in else None

    def zeri_frazione(self):
        return fr(self.zeri, self.letti)

    def dup_file_frazione(self):
        return fr(self.dup_file, self.letti)

    def dup_blocchi(self, campionamento):
        if not self.letti:
            return None
        stima = float(self.dup_blocchi_camp) * campionamento / self.letti
        return max(0.0, min(stima, 1.0 - float(self.zeri) / self.letti))

    def combinata(self, campionamento):
        """Zeri e duplicati a blocchi tolti, poi compressione del resto."""
        if not self.letti:
            return None
        z = float(self.zeri) / self.letti
        d = self.dup_blocchi(campionamento) or 0.0
        r = (float(self.c_out) / self.c_in) if self.c_in else 1.0
        return 1.0 - max(0.0, 1.0 - z - d) * r

    def in_dict(self, campionamento):
        d = dict((campo, getattr(self, campo)) for campo in self.CAMPI)
        d["stime"] = {
            "risparmio_compressione": self.compressione(),
            "duplicati_file_interi": self.dup_file_frazione(),
            "duplicati_blocchi": self.dup_blocchi(campionamento),
            "zeri": self.zeri_frazione(),
            "riduzione_combinata": self.combinata(campionamento),
            "inattivi": fr(self.freddi, self.byte),
        }
        return d


def somma(s, dimensione, allocati, freddo, esito):
    s.file += 1
    s.byte += dimensione
    s.allocati += allocati
    if freddo:
        s.freddi += dimensione
    if esito is None:
        return
    tipo = esito[0]
    if tipo == "letto":
        _, letti, c_in, c_out, zeri, dup_file, dup_blocchi = esito
        s.letti_file += 1
        s.letti += letti
        s.c_in += c_in
        s.c_out += c_out
        s.zeri += zeri
        s.dup_file += dup_file
        s.dup_blocchi_camp += dup_blocchi
    elif tipo == "errore":
        s.non_leggibili += dimensione
    elif tipo == "online":
        s.online += dimensione
    elif tipo == "saltato":
        s.non_campionati += dimensione


def indice_fascia(giorni):
    for i, (_, limite) in enumerate(FASCE_ETA):
        if giorni < limite:
            return i
    return len(FASCE_ETA) - 1


class Progresso(object):
    def __init__(self):
        self.tty = sys.stderr.isatty()
        self.t0 = time.monotonic()
        self.prossimo = 0.0
        self.file = 0
        self.byte = 0
        self.letti = 0
        self.lunghezza = 0

    def aggiorna(self, forza=False):
        ora = time.monotonic()
        if not forza and ora < self.prossimo:
            return
        self.prossimo = ora + (1.0 if self.tty else 30.0)
        trascorso = max(ora - self.t0, 1e-6)
        riga = "%s file, %s esaminati, %s letti (%s/s), %s" % (
            fi(self.file), fb(self.byte), fb(self.letti),
            fb(self.letti / trascorso), durata(trascorso))
        if self.tty:
            spazi = max(0, self.lunghezza - len(riga))
            self.lunghezza = len(riga)
            sys.stderr.write("\r" + riga + " " * spazi)
        else:
            sys.stderr.write(riga + "\n")
        sys.stderr.flush()

    def fine(self):
        if self.tty:
            sys.stderr.write("\n")
            sys.stderr.flush()


# ---------------------------------------------------------------------- scansione

class Scansione(object):
    def __init__(self, args):
        self.args = args
        self.radice = prepara_radice(args.percorso)
        self.adesso = time.time()
        self.nome_compressore, self.comprimi = scegli_compressore()
        self.B = args.blocco_kib * 1024
        self.W = args.finestra_kib * 1024
        multiplo = self.B * self.W // gcd(self.B, self.W)
        self.lettura = multiplo * max(1, (1 << 20) // multiplo)
        self.zero_digest = hashlib.blake2b(bytes(self.B), digest_size=16).digest()
        self.blocchi_visti = set()
        self.firme_viste = set()
        self.inode_visti = set()
        self.tot = Stat()
        self.attivi = Stat()
        self.inattivi = Stat()
        self.per_eta = [Stat() for _ in FASCE_ETA]
        self.per_accesso = [Stat() for _ in FASCE_ETA]
        self.per_categoria = {}
        self.per_cartella = {}
        self.c = dict(link_saltati=0, reparse_saltati=0, fs_saltati=0,
                      fs_virtuali_saltati=0, esclusi=0, errori_cartelle=0,
                      errori_file=0, errori_lettura=0, hardlink_ripetuti=0,
                      date_future=0, accesso_dopo_modifica=0, sparsi=0,
                      sqlite_file=0, sqlite_byte=0)
        self.parziale = False
        self.durata = 0.0
        self.progresso = Progresso()
        self.dev_radice = None
        self.fs_per_dev = {}
        self.montaggio = None
        if not WINDOWS:
            self.dev_radice = os.stat(self.radice).st_dev
            self._leggi_mountinfo()

    # -- informazioni sul sistema -------------------------------------------------

    def _leggi_mountinfo(self):
        def decodifica(s):
            return re.sub(r"\\([0-7]{3})", lambda m: chr(int(m.group(1), 8)), s)

        reale = os.path.realpath(self.radice)
        migliore = None
        try:
            with open("/proc/self/mountinfo") as f:
                for riga in f:
                    parti = riga.split()
                    if "-" not in parti:
                        continue
                    i = parti.index("-")
                    if i + 1 >= len(parti) or len(parti) < 6:
                        continue
                    fstipo = parti[i + 1]
                    try:
                        maggiore, minore = (int(x) for x in parti[2].split(":"))
                        self.fs_per_dev[os.makedev(maggiore, minore)] = fstipo
                    except (ValueError, AttributeError):
                        pass
                    punto = decodifica(parti[4])
                    if (reale == punto or punto == "/"
                            or reale.startswith(punto.rstrip("/") + "/")):
                        if migliore is None or len(punto) >= len(migliore[0]):
                            migliore = (punto, fstipo, parti[5])
        except OSError:
            pass
        self.montaggio = migliore

    def info_accesso(self):
        """Righe che descrivono come il sistema registra l'ultimo accesso."""
        righe = []
        if WINDOWS:
            try:
                import winreg
                with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,
                                    r"SYSTEM\CurrentControlSet\Control\FileSystem") as k:
                    valore, _ = winreg.QueryValueEx(k, "NtfsDisableLastAccessUpdate")
                righe.append("Registro NtfsDisableLastAccessUpdate = 0x%08X" % valore)
            except Exception:
                righe.append("Registro NtfsDisableLastAccessUpdate: non leggibile")
            try:
                uscita = subprocess.run(
                    ["fsutil", "behavior", "query", "disablelastaccess"],
                    capture_output=True, timeout=15)
                testo = uscita.stdout.decode("oem", errors="replace").strip()
                if uscita.returncode == 0 and testo:
                    righe.append("fsutil: " + " ".join(testo.split()))
                else:
                    righe.append("fsutil: non disponibile (serve l'amministratore?)")
            except Exception:
                righe.append("fsutil: non disponibile")
        elif self.montaggio:
            punto, fstipo, opzioni = self.montaggio
            scelte = [o for o in opzioni.split(",")
                      if o in ("noatime", "relatime", "strictatime", "nodiratime", "lazytime")]
            righe.append("File system %s montato su %s, opzioni sull'accesso: %s"
                         % (fstipo, punto, ", ".join(scelte) or "relatime (predefinito)"))
        return righe

    # -- attraversamento -------------------------------------------------------------

    def esegui(self):
        t0 = time.monotonic()
        try:
            self._cammina()
        except KeyboardInterrupt:
            self.parziale = True
        self.durata = time.monotonic() - t0
        self.progresso.aggiorna(forza=True)
        self.progresso.fine()

    def _cammina(self):
        pila = [(self.radice, 0, "")]
        while pila:
            cartella, profondita, chiave = pila.pop()
            try:
                iteratore = os.scandir(cartella)
            except OSError:
                self.c["errori_cartelle"] += 1
                continue
            with iteratore:
                while True:
                    try:
                        voce = next(iteratore)
                    except StopIteration:
                        break
                    except OSError:
                        self.c["errori_cartelle"] += 1
                        break
                    try:
                        self._voce(voce, profondita, chiave, pila)
                    except OSError:
                        self.c["errori_file"] += 1

    def _escluso(self, percorso):
        visibile = percorso_visibile(percorso)
        return any(fnmatch(visibile, schema) for schema in self.args.escludi)

    def _reparse_cloud(self, voce, st):
        tag = getattr(st, "st_reparse_tag", 0)
        if not tag:
            try:
                tag = os.stat(voce.path, follow_symlinks=False).st_reparse_tag
            except (OSError, AttributeError):
                return False
        return (tag & TAG_CLOUD_MASCHERA) == TAG_CLOUD

    def _voce(self, voce, profondita, chiave, pila):
        if self.args.escludi and self._escluso(voce.path):
            self.c["esclusi"] += 1
            return
        if voce.is_symlink():
            self.c["link_saltati"] += 1
            return
        if voce.is_dir(follow_symlinks=False):
            st = voce.stat(follow_symlinks=False)
            if WINDOWS:
                # Junction e punti di montaggio si saltano: evitano cicli e doppi conteggi
                if (getattr(st, "st_file_attributes", 0) & FA_REPARSE_POINT
                        and not self._reparse_cloud(voce, st)):
                    self.c["reparse_saltati"] += 1
                    return
            elif st.st_dev != self.dev_radice:
                if not self.args.tutti_i_fs:
                    self.c["fs_saltati"] += 1
                    return
                if self.fs_per_dev.get(st.st_dev) in FS_VIRTUALI:
                    self.c["fs_virtuali_saltati"] += 1
                    return
            nuova = profondita + 1
            if nuova <= self.args.profondita:
                figlia = os.path.join(chiave, voce.name) if chiave else voce.name
            else:
                figlia = chiave
            pila.append((voce.path, nuova, figlia))
            return
        if voce.is_file(follow_symlinks=False):
            self._file(voce, chiave)

    def _primo_inode(self, dev, ino):
        chiave = (dev, ino)
        if chiave in self.inode_visti:
            self.c["hardlink_ripetuti"] += 1
            return False
        self.inode_visti.add(chiave)
        return True

    def _campionato(self, percorso):
        if self.args.campione >= 1.0:
            return True
        h = hashlib.blake2b(os.fsencode(percorso), digest_size=8).digest()
        return int.from_bytes(h, "little") / 18446744073709551616.0 < self.args.campione

    def _file(self, voce, chiave):
        st = voce.stat(follow_symlinks=False)
        dimensione = st.st_size
        mtime = st.st_mtime
        atime = st.st_atime
        allocati = 0
        esito = None
        if WINDOWS:
            attributi = getattr(st, "st_file_attributes", 0)
            if attributi & FA_NON_LOCALE:
                # File solo online (OneDrive e simili): leggerlo lo scaricherebbe
                esito = ("online",)
            else:
                # DirEntry su Windows non riporta i link: serve una stat completa
                try:
                    completo = os.stat(voce.path, follow_symlinks=False)
                    if completo.st_nlink > 1 and not self._primo_inode(
                            completo.st_dev, completo.st_ino):
                        return
                except OSError:
                    pass
            if attributi & FA_SPARSE_FILE:
                self.c["sparsi"] += 1
        else:
            allocati = getattr(st, "st_blocks", 0) * 512
            if st.st_nlink > 1 and not self._primo_inode(st.st_dev, st.st_ino):
                return

        eta = (self.adesso - mtime) / GIORNO
        if eta < 0:
            self.c["date_future"] += 1
        # Un file copiato conserva la data di modifica ma riceve come ultimo accesso
        # l'ora della copia. Si confronta quindi l'accesso anche con la creazione
        # (Windows) o con l'ultimo cambio dell'inode (Linux).
        if WINDOWS:
            riferimento = getattr(st, "st_birthtime", None) or st.st_ctime
        else:
            riferimento = st.st_ctime
        if atime > max(mtime, riferimento) + GIORNO:
            self.c["accesso_dopo_modifica"] += 1
        freddo = eta >= self.args.freddo_giorni
        categoria = categoria_da_nome(voce.name)
        if categoria == "altro" and os.path.basename(
                os.path.dirname(voce.path)) in ("cur", "new"):
            categoria = "posta"  # messaggio in una Maildir

        if esito is None and not self.args.solo_metadati:
            if not self._campionato(voce.path):
                esito = ("saltato",)
            else:
                try:
                    letti, c_in, c_out, zeri, dup_b, firma, testa = self._leggi(voce.path)
                except OSError:
                    self.c["errori_lettura"] += 1
                    esito = ("errore",)
                else:
                    dup_f = 0
                    if letti:
                        if firma in self.firme_viste:
                            dup_f = letti
                        else:
                            self.firme_viste.add(firma)
                    if testa.startswith(SQLITE_MAGIA):
                        self.c["sqlite_file"] += 1
                        self.c["sqlite_byte"] += dimensione
                    categoria = categoria_da_testa(testa, categoria)
                    esito = ("letto", letti, c_in, c_out, zeri, dup_f, dup_b)

        gruppi = [self.tot, self.per_eta[indice_fascia(eta)],
                  self.inattivi if freddo else self.attivi]
        g = self.per_categoria.get(categoria)
        if g is None:
            g = self.per_categoria[categoria] = Stat()
        gruppi.append(g)
        g = self.per_cartella.get(chiave)
        if g is None:
            g = self.per_cartella[chiave] = Stat()
        gruppi.append(g)
        for g in gruppi:
            somma(g, dimensione, allocati, freddo, esito)
        acc = self.per_accesso[indice_fascia((self.adesso - atime) / GIORNO)]
        acc.file += 1
        acc.byte += dimensione

        self.progresso.file += 1
        self.progresso.byte += dimensione
        self.progresso.aggiorna()

    def _leggi(self, percorso):
        """Legge tutto il file. Restituisce
        (letti, c_in, c_out, zeri, dup_blocchi_campionati, firma, primi_byte)."""
        fd = apri_in_lettura(percorso)
        try:
            if not stat_mod.S_ISREG(os.fstat(fd).st_mode):
                raise OSError("non e' un file regolare")
            f = os.fdopen(fd, "rb")
        except BaseException:
            os.close(fd)
            raise
        B, W = self.B, self.W
        passo = self.args.passo_finestre
        tasso = self.args.campiona_blocchi
        zero_digest = self.zero_digest
        visti = self.blocchi_visti
        comprimi = self.comprimi
        blake2b = hashlib.blake2b
        firma = blake2b(digest_size=16)
        letti = c_in = c_out = zeri = dup_b = 0
        testa = b""
        with f:
            consiglia(fd, "SEQUENTIAL")
            try:
                while True:
                    dati = f.read(self.lettura)
                    if not dati:
                        break
                    n = len(dati)
                    if letti == 0:
                        testa = dati[:32]
                    # Compressione su una finestra ogni "passo"; le finestre di soli
                    # zeri si escludono perche' sono contate a parte
                    base = letti // W
                    for w in range(0, n, W):
                        if (base + w // W) % passo:
                            continue
                        pezzo = dati[w:w + W]
                        if pezzo.count(0) == len(pezzo):
                            continue
                        c_in += len(pezzo)
                        c_out += min(len(comprimi(pezzo)), len(pezzo))
                    # Blocchi fissi: impronta di tutti, campione scelto sul contenuto
                    vista = memoryview(dati)
                    for b in range(0, n, B):
                        blocco = vista[b:b + B]
                        d = blake2b(blocco, digest_size=16).digest()
                        firma.update(d)
                        if d == zero_digest:
                            zeri += B
                            continue
                        k = int.from_bytes(d[:8], "little")
                        if k % tasso == 0:
                            if k in visti:
                                dup_b += len(blocco)
                            else:
                                visti.add(k)
                    letti += n
                    self.progresso.letti += n
                    self.progresso.aggiorna()
                    if n < self.lettura:
                        break
            finally:
                consiglia(fd, "DONTNEED")
        firma.update(letti.to_bytes(8, "little"))
        return letti, c_in, c_out, zeri, dup_b, firma.digest(), testa


# ------------------------------------------------------------------------ rapporto

def nome_sistema():
    if WINDOWS:
        return platform.platform()
    nome = platform.system() + " " + platform.release()
    try:
        with open("/etc/os-release") as f:
            for riga in f:
                if riga.startswith("PRETTY_NAME="):
                    nome += " (" + riga.split("=", 1)[1].strip().strip('"') + ")"
                    break
    except OSError:
        pass
    return nome


def tabella(voci, totale, mostra_inattivi, mostra_contenuto, campionamento, larghezza=34):
    intestazioni = ["", "File", "Byte", "% tot"]
    if mostra_inattivi:
        intestazioni.append("Inattivi")
    if mostra_contenuto:
        intestazioni += ["Compr.", "Dup file", "Dup blocchi", "Zeri"]
    righe = []
    for etichetta, s in voci:
        if not s.file:
            continue
        r = [accorcia(etichetta, larghezza), fi(s.file), fb(s.byte), fp(fr(s.byte, totale))]
        if mostra_inattivi:
            r.append(fp(fr(s.freddi, s.byte)))
        if mostra_contenuto:
            r += [fp(s.compressione()), fp(s.dup_file_frazione()),
                  fp(s.dup_blocchi(campionamento)), fp(s.zeri_frazione())]
        righe.append(r)
    if not righe:
        return ["  (nessun file)"]
    larghezze = [max(len(r[i]) for r in [intestazioni] + righe)
                 for i in range(len(intestazioni))]

    def formatta(r):
        celle = [r[0].ljust(larghezze[0])]
        celle += [r[i].rjust(larghezze[i]) for i in range(1, len(r))]
        return "  " + "  ".join(celle)

    uscita = [formatta(intestazioni)]
    uscita.append("  " + "-" * (sum(larghezze) + 2 * (len(larghezze) - 1)))
    uscita += [formatta(r) for r in righe]
    return uscita


def rapporto(sc):
    a = sc.args
    N = a.campiona_blocchi
    t = sc.tot
    contenuto = not a.solo_metadati
    out = []
    out.append("=" * 78)
    out.append("misura_fs %s - rapporto" % VERSIONE)
    out.append("=" * 78)
    out.append("Percorso:           %s" % percorso_visibile(sc.radice))
    out.append("Sistema:            %s" % nome_sistema())
    out.append("Python:             %s" % platform.python_version())
    out.append("Data:               %s" % time.strftime("%Y-%m-%d %H:%M", time.localtime(sc.adesso)))
    if contenuto:
        out.append("Compressione:       %s, una finestra da %d KiB ogni %d"
                   % (sc.nome_compressore, a.finestra_kib, a.passo_finestre))
        out.append("Duplicati a blocchi: blocchi fissi da %d KiB, campione di 1 su %d"
                   % (a.blocco_kib, N))
        if a.campione < 1.0:
            out.append("Campione di file:   %s dei file letti per intero" % fp(a.campione))
    else:
        out.append("Modalita':          solo metadati (nessun file letto)")
    out.append("Soglia inattivi:    nessuna modifica da almeno %d giorni" % a.freddo_giorni)
    out.append("Durata:             %s%s" % (durata(sc.durata),
               "   *** INTERROTTA: risultati parziali ***" if sc.parziale else ""))

    out.append("")
    out.append("RIEPILOGO")
    out.append("  File esaminati:          %s" % fi(t.file))
    if sc.c["hardlink_ripetuti"]:
        out.append("  Hard link ripetuti:      %s (contati una volta sola)" % fi(sc.c["hardlink_ripetuti"]))
    riga = "  Byte totali:             %s" % fb(t.byte)
    if not WINDOWS:
        riga += "   (allocati sul disco: %s)" % fb(t.allocati)
    out.append(riga)
    out.append("  Inattivi:                %s (%s)" % (fb(t.freddi), fp(fr(t.freddi, t.byte))))
    if contenuto:
        out.append("  Byte letti:              %s in %s file (%s del totale)"
                   % (fb(t.letti), fi(t.letti_file), fp(fr(t.letti, t.byte))))
    if t.non_leggibili:
        out.append("  Non leggibili:           %s in %s file (permessi o file in uso)"
                   % (fb(t.non_leggibili), fi(sc.c["errori_lettura"])))
    if t.online:
        out.append("  Solo online, non letti:  %s" % fb(t.online))
    if t.non_campionati:
        out.append("  Esclusi dal campione:    %s" % fb(t.non_campionati))
    if sc.c["sqlite_file"]:
        out.append("  Database SQLite:         %s file, %s"
                   % (fi(sc.c["sqlite_file"]), fb(sc.c["sqlite_byte"])))
    if WINDOWS and sc.c["sparsi"]:
        out.append("  File sparsi:             %s" % fi(sc.c["sparsi"]))
    if sc.c["date_future"]:
        out.append("  Modifica nel futuro:     %s file (contati come recenti)" % fi(sc.c["date_future"]))
    saltati = []
    for chiave, testo in (("link_saltati", "link simbolici"),
                          ("reparse_saltati", "junction o punti di montaggio"),
                          ("fs_saltati", "altri file system (usa --tutti-i-fs)"),
                          ("fs_virtuali_saltati", "file system virtuali"),
                          ("esclusi", "voci escluse con --escludi")):
        if sc.c[chiave]:
            saltati.append("%s %s" % (fi(sc.c[chiave]), testo))
    if saltati:
        out.append("  Saltati:                 " + "; ".join(saltati))
    errori = sc.c["errori_cartelle"] + sc.c["errori_file"]
    if errori or sc.c["errori_lettura"]:
        out.append("  Errori di accesso:       %s cartelle o voci, %s letture"
                   % (fi(errori), fi(sc.c["errori_lettura"])))
        out.append("                           (con root o amministratore se ne leggono di piu')")

    if contenuto and t.letti:
        out.append("")
        out.append("STIME SUI BYTE LETTI          Tutti     Inattivi    Attivi")
        voci = (("Risparmio compressione", lambda s: s.compressione()),
                ("Duplicati (file interi)", lambda s: s.dup_file_frazione()),
                ("Duplicati (blocchi)", lambda s: s.dup_blocchi(N)),
                ("Blocchi di soli zeri", lambda s: s.zeri_frazione()),
                ("Riduzione combinata*", lambda s: s.combinata(N)))
        for nome, f in voci:
            out.append("  %-25s %9s %11s %9s" % (nome, fp(f(t)), fp(f(sc.inattivi)), fp(f(sc.attivi))))
        stima = t.combinata(N)
        out.append("  Spazio stimato dopo dedup a blocchi e compressione: %s su %s letti"
                   % (fb(t.letti * (1.0 - stima)), fb(t.letti)))
        out.append("  * Toglie zeri e blocchi duplicati, poi comprime il resto: stima grezza.")
        out.append("    La compressione e' misurata solo sui dati non nulli.")

    out.append("")
    out.append("DATA DI ULTIMO ACCESSO")
    for riga in sc.info_accesso():
        out.append("  " + riga)
    quota = fr(sc.c["accesso_dopo_modifica"], t.file)
    out.append("  File letti almeno un giorno dopo la creazione e la modifica: %s" % fp(quota))
    noatime = bool(not WINDOWS and sc.montaggio
                   and "noatime" in sc.montaggio[2].split(","))
    affidabile = quota is not None and quota >= 0.02 and not noatime
    if not affidabile:
        if noatime:
            out.append("  ATTENZIONE: il file system e' montato con noatime, quindi")
            out.append("  l'ultimo accesso non viene mai aggiornato.")
        else:
            out.append("  ATTENZIONE: l'ultimo accesso sembra non essere aggiornato.")
        out.append("  Per decidere cosa e' inattivo usa la data di modifica.")

    out.append("")
    out.append("PER ETA' (ultima modifica)")
    out += tabella([(n, s) for (n, _), s in zip(FASCE_ETA, sc.per_eta)],
                   t.byte, False, contenuto, N)

    out.append("")
    out.append("PER ULTIMO ACCESSO%s" % ("" if affidabile else " (dato poco affidabile)"))
    out += tabella([(n, s) for (n, _), s in zip(FASCE_ETA, sc.per_accesso)],
                   t.byte, False, False, N)

    out.append("")
    out.append("PER TIPO DI FILE")
    voci = sorted(sc.per_categoria.items(), key=lambda kv: -kv[1].byte)
    out += tabella(voci, t.byte, True, contenuto, N)

    out.append("")
    out.append("CARTELLE PIU' GRANDI (profondita' %d, prime %d)" % (a.profondita, a.prime))
    voci = sorted(sc.per_cartella.items(), key=lambda kv: -kv[1].byte)[:a.prime]
    voci = [(k if k else "(radice)", s) for k, s in voci]
    out += tabella(voci, t.byte, True, contenuto, N, larghezza=40)

    out.append("")
    out.append("LIMITI DELLA MISURA")
    out.append("  - I blocchi fissi non riconoscono i dati spostati di pochi byte: la")
    out.append("    deduplicazione a contenuto variabile (CDC) troverebbe di piu'.")
    out.append("  - Comprimere finestre da %d KiB rende piu' di blocchi piccoli compressi"
               % a.finestra_kib)
    out.append("    uno per uno: il risparmio reale per blocco sara' un po' minore.")
    out.append("  - I duplicati sono attribuiti alla copia incontrata per seconda.")
    out.append("  - I duplicati a blocchi sono stimati su un blocco ogni %d." % N)
    if a.campione < 1.0:
        out.append("  - Con il campione di file i duplicati fra file sono sottostimati.")
    if WINDOWS:
        out.append("  - Su Windows leggere un file puo' aggiornarne la data di ultimo accesso.")
    return out


def rapporto_json(sc):
    N = sc.args.campiona_blocchi
    return {
        "versione": VERSIONE,
        "percorso": percorso_visibile(sc.radice),
        "sistema": nome_sistema(),
        "python": platform.python_version(),
        "data": sc.adesso,
        "durata_s": sc.durata,
        "parziale": sc.parziale,
        "compressore": sc.nome_compressore,
        "parametri": dict((k, v) for k, v in vars(sc.args).items()),
        "contatori": sc.c,
        "accesso": sc.info_accesso(),
        "totale": sc.tot.in_dict(N),
        "inattivi": sc.inattivi.in_dict(N),
        "attivi": sc.attivi.in_dict(N),
        "per_eta": [dict(fascia=n, **s.in_dict(N)) for (n, _), s in zip(FASCE_ETA, sc.per_eta)],
        "per_accesso": [dict(fascia=n, file=s.file, byte=s.byte)
                        for (n, _), s in zip(FASCE_ETA, sc.per_accesso)],
        "per_categoria": dict((k, s.in_dict(N)) for k, s in sc.per_categoria.items()),
        "per_cartella": dict((k if k else "(radice)", s.in_dict(N))
                             for k, s in sc.per_cartella.items()),
    }


# --------------------------------------------------------------------------- main

def intero_positivo(testo):
    valore = int(testo)
    if valore < 1:
        raise argparse.ArgumentTypeError("deve essere almeno 1")
    return valore


def frazione(testo):
    valore = float(testo.replace(",", "."))
    if not 0.0 < valore <= 1.0:
        raise argparse.ArgumentTypeError("deve essere compreso fra 0 (escluso) e 1")
    return valore


def argomenti():
    p = argparse.ArgumentParser(
        description="Misura quanto spazio e' inattivo, comprimibile e duplicato. "
                    "Non modifica alcun file.")
    p.add_argument("percorso", help="cartella o disco da analizzare (es. / oppure C:\\)")
    p.add_argument("--solo-metadati", action="store_true",
                   help="non legge i file: solo eta', tipi e dimensioni (molto piu' veloce)")
    p.add_argument("--freddo-giorni", type=int, default=90, metavar="N",
                   help="giorni senza modifiche per considerare un file inattivo (90)")
    p.add_argument("--profondita", type=int, default=3, metavar="N",
                   help="profondita' delle cartelle nel rapporto (3)")
    p.add_argument("--prime", type=intero_positivo, default=25, metavar="N",
                   help="quante cartelle mostrare (25)")
    p.add_argument("--campione", type=frazione, default=1.0, metavar="F",
                   help="frazione dei file da leggere, per esempio 0.1 (1 = tutti)")
    p.add_argument("--blocco-kib", type=intero_positivo, default=4, metavar="K",
                   help="dimensione dei blocchi per i duplicati, in KiB (4)")
    p.add_argument("--campiona-blocchi", type=intero_positivo, default=64, metavar="N",
                   help="considera un blocco ogni N per stimare i duplicati (64)")
    p.add_argument("--finestra-kib", type=intero_positivo, default=64, metavar="K",
                   help="dimensione delle finestre compresse, in KiB (64)")
    p.add_argument("--passo-finestre", type=intero_positivo, default=8, metavar="N",
                   help="comprime una finestra ogni N (8)")
    p.add_argument("--tutti-i-fs", action="store_true",
                   help="Linux: attraversa anche gli altri file system montati")
    p.add_argument("--escludi", action="append", default=[], metavar="SCHEMA",
                   help="salta i percorsi che corrispondono, es. '*/node_modules' (ripetibile)")
    p.add_argument("--json", metavar="FILE", help="salva anche i risultati in JSON")
    p.add_argument("--testo", metavar="FILE", help="salva il rapporto in un file UTF-8")
    args = p.parse_args()
    if args.profondita < 0:
        p.error("--profondita non puo' essere negativa")
    return args


def main():
    for flusso in (sys.stdout, sys.stderr):
        try:
            flusso.reconfigure(errors="replace")
        except AttributeError:
            pass
    args = argomenti()
    if not os.path.isdir(args.percorso):
        sys.stderr.write("Errore: %s non e' una cartella\n" % args.percorso)
        return 2
    sc = Scansione(args)
    sys.stderr.write("Analizzo %s (Ctrl+C per fermarti e avere un rapporto parziale)\n"
                     % percorso_visibile(sc.radice))
    sc.esegui()
    testo = "\n".join(rapporto(sc))
    print(testo)
    if args.testo:
        with open(args.testo, "w", encoding="utf-8") as f:
            f.write(testo + "\n")
    if args.json:
        with open(args.json, "w", encoding="utf-8") as f:
            json.dump(rapporto_json(sc), f, ensure_ascii=False, indent=2)
    return 0


if __name__ == "__main__":
    sys.exit(main())

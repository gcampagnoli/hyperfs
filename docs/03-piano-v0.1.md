# HyperFS v0.1 — piano

**Stato:** il piano è pronto, ma non c'è ancora codice del modulo né
dell'orchestratore. Il formato su disco qui sotto è una bozza da validare nella
fase F1.

## Scelte dell'utente (20/12/2026)

| Domanda | Scelta |
|---|---|
| Base del modulo | Formato proprio su disco: B-tree, allocatore, commit propri, su un dispositivo o un file immagine |
| Funzioni dell'orchestratore nella v0.1 | Tutte e quattro: archiviazione dei file inattivi (zstd + FastCDC); ripristino quando tornano in uso; ipergrafo (Mt-KaHyPar) e dizionari zstd; aree di lancio delle applicazioni |
| Linguaggio dell'orchestratore | C++23 |
| Kernel di prova | `6.18.32-p2-gentoo-dist` sul server di prova (i5-4590T) |

Il lavoro è grande: un formato proprio con scrittura nel kernel è la parte più pesante.
Per questo le fasi hanno criteri di uscita, e ogni funzione dell'orchestratore parte
in modalità «solo simulazione», che riporta le decisioni senza applicarle.

## Bozza del formato su disco

- **Blocchi** da 4 KiB. Il volume può essere un dispositivo o un file immagine
  montato con `losetup`.
- **Superblocco** in due posizioni fisse, usate a turno per generazione. Contiene:
  magic, versione, feature (compat, incompat, ro_compat), dimensioni, UUID,
  generazione, puntatore alla radice dell'albero con il suo checksum, profilo del
  supporto misurato alla creazione, tabella delle classi di spazio, crc32c.
- **B+tree copy-on-write** con chiavi tipizzate `(oggetto u64, tipo u8, offset u64)`,
  sul modello di btrfs. Tipi di elemento:
  - `INODE`: modo, proprietari, dimensione, tempi in ns, nlink, tipo di foglia,
    generazione, classe;
  - `DIR_ENTRY` (hash del nome) e `DIR_INDEX` (ordine stabile per readdir);
  - `XATTR`;
  - `FILE_EXTENT`: la mappa offset logico → foglia. Varianti: INLINE (dati), PLAIN
    (intervallo fisico), PACKED (lista di riferimenti a chunk), DB (intervallo
    allineato alla pagina);
  - `CHUNK`: impronta del contenuto → istanza canonica (segmento, offset, lunghezza
    compressa, codifica, dizionario) più eventuali istanze di cache;
  - `DICT`, `LAUNCH_AREA` (lista ordinata di pagine, regione fisica, generazione),
    `STATS` (contatori d'uso persistenti);
  - `FREE_SPACE`, `CLASS` (riserva, limite, uso).
- **Commit:** i nodi nuovi si scrivono altrove, si svuota la cache del disco, poi si
  scrive il superblocco con la nuova radice. Al montaggio vince il superblocco
  valido con la generazione più alta. Nella v0.1 `fsync` fa un commit completo:
  lento ma corretto. Più avanti si aggiunge un albero di log come in btrfs.
- **Checksum:** crc32c su tutti i nodi e i blocchi di dati. Il kernel ha crc32c, e lo
  i5-4590T ha SSE4.2.
- **Identità del contenuto:** BLAKE3, calcolata in user space. Durante lo scambio il
  kernel verifica confrontando i byte, quindi BLAKE3 non gli serve. *Alternativa
  aperta:* BLAKE2b anche nel kernel.
- **Spazio libero:** bitmap per gruppo di allocazione nella v0.1, poi un albero di
  estensioni.
- **Conteggio dei riferimenti dei chunk:** *scelta aperta.* Proposta per la v0.1:
  contatori nel kernel, aggiornati nella stessa transazione, con verifica completa in
  `fsck` partendo dalle radici. Alternativa: garbage collection mark-and-sweep
  nell'orchestratore su una generazione fissata.

## Interfaccia fra kernel e orchestratore (proposta)

- **Telemetria:** un anello di eventi per volume, mappabile in memoria o letto con un
  ioctl. Eventi: `OPEN`, `OPEN_EXEC`, `MMAP_EXEC`, `READ` (intervallo), `WRITE`
  (intervallo), `READAHEAD` (pagine lette dal disco), `CLOSE`. Ogni evento porta ns,
  inode, generazione, pid e un hash del nome del processo. Più contatori per inode,
  salvati negli elementi `STATS` a ogni commit.

  Visto che HyperFS gestisce la propria page cache, `->readahead` e `->read_folio`
  vedono ogni pagina letta dal disco. È proprio la traccia che serve per le aree di
  lancio.
- **Area di appoggio:** l'orchestratore scrive chunk, dizionari e aree di lancio con
  scritture normali in file nascosti (`/.hyperfs/staging/`). Poi lo scambio converte
  quelle estensioni in istanze, senza copiarle di nuovo.
- **ioctl:**
  - `HYPERFS_IOC_INFO`: profilo del supporto, generazione, classi.
  - `HYPERFS_IOC_SWAP_LEAF`: riceve inode, generazione attesa, nuova foglia e ricetta
    (impronta, lunghezza logica, codifica, dizionario, posizione nell'area di
    appoggio). Il kernel controlla la generazione e che nessuno abbia il file aperto
    (per l'archiviazione), valida la ricetta, decomprime, confronta con il contenuto
    attuale e fa il commit in una transazione.
  - `HYPERFS_IOC_PROMOTE`: riporta un file alla foglia di riserva.
  - `HYPERFS_IOC_SET_CLASS`: riserva e limite di una classe.
  - `HYPERFS_IOC_SET_LAUNCH_AREA`, `HYPERFS_IOC_DROP_CACHED`.

## Fasi

**F0 — Ambiente sul server di prova**

- Header del kernel, gcc uguale a quello usato per il kernel, opzioni di
  configurazione (vedi i comandi più sotto).
- QEMU/KVM, perché l'i5-4590T ha VT-x. virtme-ng permette di avviare un kernel in una
  macchina virtuale con un solo comando.
- Per le prove serve un kernel di debug 6.18.32 da usare solo nella macchina virtuale,
  con KASAN, `PROVE_LOCKING` e `DEBUG_ATOMIC_SLEEP`.
- *Uscita:* un modulo «hello» compila e si carica nella macchina virtuale; un file
  immagine con `losetup` funziona.

**F1 — Formato e libreria C++23**

- `libhyperfs`: strutture del formato, crc32c, B-tree, commit.
- Strumenti: `mkfs.hyperfs` (con calibrazione del supporto), `fsck.hyperfs`,
  `hyperfs-dump`, `hyperfs-import` (copia offline un albero di cartelle in
  un'immagine) e `hyperfs-export`. L'ultimo legge tutto senza il kernel, come chiede
  il documento originale: il volume deve restare leggibile anche senza ottimizzatore.
- *Uscita:* importare ed esportare l'albero di `tools/test/genera_prova.py` e una
  copia di una Maildir produce file identici byte per byte, e `fsck` non trova errori.

**F2 — Modulo in sola lettura**

- Montaggio, lookup, readdir, getattr, read_iter, read_folio e readahead, mmap in
  lettura, esecuzione di programmi, lettura degli xattr, statfs.
- Foglie INLINE e PLAIN, più PACKED quando il formato è pronto.
- *Uscita:* le immagini prodotte in F1 si leggono correttamente, un binario si esegue
  dal volume, e il kernel di debug non segnala problemi.

**F3 — Scrittura (foglia di riserva)**

- create, mkdir, unlink, rmdir, rename, link, symlink, setattr e truncate,
  write_iter, writeback, fsync, scrittura degli xattr.
- *Uscita:* fsx e fsstress brevi passano; la simulazione di interruzioni di corrente
  (dm-log-writes con replay, oppure macchina virtuale uccisa in punti casuali) è
  sempre seguita da `fsck` pulito e verifica dei byte; il sottoinsieme «quick» di
  xfstests passa per quanto lo permettono le funzioni presenti.

**F4 — Telemetria e interfaccia per l'orchestratore**

- Anello degli eventi, ioctl, area di appoggio, scambio con verifica, ripristino,
  classi.
- *Uscita:* test da un client C++ minimo.

**F5 — Orchestratore `hyperfsd` (C++23)**

1. Lettura degli eventi e stato per file.
2. Classificazione alla nascita: intestazione SQLite, ELF, Maildir.
3. File inattivi con isteresi basata sulla storia del file.
4. Archiviazione: FastCDC (512 B / 4 KiB / 32 KiB), BLAKE3, zstd, dati grezzi quando
   la compressione non conviene.
5. Ripristino.
6. Gruppi con Mt-KaHyPar e dizionari zstd (ZDICT), con campioni separati per
   addestramento e valutazione.
7. Aree di lancio, dalle tracce di readahead, in ordine mediano.

Ogni funzione ha il suo flag, e la modalità di simulazione è quella predefinita.

**F6 — Prove**

- Prove A–F del documento originale.
- Criteri da soddisfare prima di usare dati reali, elencati nel documento originale.

## Dipendenze in user space (Gentoo)

- CMake e un gcc recente per C++23.
- `app-arch/zstd` (libzstd, ZDICT).
- BLAKE3 dal repository GitHub ufficiale, tramite FetchContent.
- Mt-KaHyPar da GitHub, che richiede `dev-cpp/tbb` e hwloc.

## Rischi da verificare subito

1. **API del VFS:** fra 6.14 e 6.18 sono cambiate molte firme. Fra queste:
   - `->mkdir` restituisce `struct dentry *`;
   - `d_revalidate` ha una nuova firma;
   - le funzioni `lookup_one*` sono cambiate;
   - le operazioni sugli inode ricevono `struct mnt_idmap *`;
   - è arrivato `mmap_prepare`.

   Va consultato il codice di 6.18.32, non la memoria.
2. **Dizionari zstd nel kernel:** controllare se `include/linux/zstd.h` in 6.18
   espone la decompressione con dizionario. Se manca, le strade sono due: includere
   nel modulo un decompressore zstd (licenza BSD/GPL), oppure fare a meno dei
   dizionari nel percorso del kernel nella v0.1.
3. **Firma dei moduli** sul kernel dist di Gentoo: se `CONFIG_MODULE_SIG_FORCE=y`,
   bisogna firmare il modulo con la chiave del kernel dist oppure usare il kernel
   della macchina virtuale.
4. **Dimensione del lavoro:** la v0.1 completa richiede diverse settimane. Ogni fase
   deve chiudersi con le sue prove prima di passare alla successiva.

## Primo passo della prossima sessione (F0)

```
uname -r
ls -l /lib/modules/$(uname -r)/build
gcc --version
( zcat /proc/config.gz 2>/dev/null || cat /boot/config-$(uname -r) ) \
  | grep -E 'MODULE_SIG|ZSTD|CRC32C|KASAN|LOCKDEP|CONFIG_KVM'
grep -n -i 'ddict\|dict' /lib/modules/$(uname -r)/build/include/linux/zstd.h
grep -c -E 'vmx' /proc/cpuinfo
```

Poi: QEMU e virtme-ng, il modulo «hello», un'immagine di prova con `losetup`.

## Fuori dalla v0.1

- Windows: driver di file system o minifiltro, oppure un prototipo con WinFsp.
- Snapshot esposti all'utente, repliche, rilevamento del ransomware. Il nucleo
  copy-on-write li rende possibili più avanti.

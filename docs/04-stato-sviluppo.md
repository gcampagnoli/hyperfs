# HyperFS — stato dello sviluppo (server di prova, 20/12/2026)

**Fasi chiuse: F0–F3, F4 (interfaccia per l'orchestratore), F5 (orchestratore `hyperfsd`), F6 (prove, verdetto: dati reali NO) e F7 (foglia PACKED), con i limiti dichiarati in fondo.**

## Fatto

| Fase | Stato | Dove |
|---|---|---|
| F0 ambiente | Fatto: header 6.18.32 pronti (`make modules_prepare` in `/usr/src`), QEMU/KVM e busybox installati con emerge, kernel di debug in `<progetto>/kdebug` | `kmod/`, `tools/vm/` |
| F1 formato + libreria C++23 + strumenti | Fatto, uscita verificata | `include/hyperfs_format.h`, `user/` |
| F2 modulo in sola lettura | Fatto su kernel dist 6.18.32 in VM; kernel di debug: vedi sotto | `kmod/` |
| F3 scrittura | Fatto per la foglia di riserva; mancano xattr e le suite esterne (vedi sotto) | `kmod/`, `tools/vm/` |

### Formato (bozza v0, realizzata)
Come in `03-piano-v0.1.md`, con queste scelte concrete (tutte in `include/hyperfs_format.h`):
- Superblocchi nei blocchi 0 e 1, vince quello valido con generazione più alta; dati dal blocco 2.
- Nodi: intestazione da 32 byte con crc32c, foglie in stile btrfs (elementi in testa, dati dal fondo).
- Elementi: `INODE`, `DIR_ENTRY` (offset = FNV-1a 64 bit del nome ridotto a 62 bit, sondaggio lineare
  nelle collisioni; 62 bit perché `2 + offset` è il cookie di `readdir`, un `loff_t`), `FILE_EXTENT`
  (INLINE / PLAIN, al massimo 512 blocchi), `CSUM` (crc32c per blocco di ogni estensione PLAIN).
- crc32c = valore di `crc32c(~0, buf, len)` del kernel, senza inversione finale.
- File ≤ 2 KiB e symlink vanno INLINE.
- `used_blocks` è il segnaposto di fine area usata; la bitmap dello spazio libero arriva in F3.

### Modifiche al formato fatte in F3
- Le voci di directory con lo stesso hash sono **impacchettate nello stesso elemento** (niente più sondaggio
  lineare: con le cancellazioni avrebbe reso irraggiungibili i nomi in coda alla catena).
- `len` di un'estensione PLAIN vale sempre `nblocks * 4096`; ogni blocco mappato deve iniziare prima di `i_size`.
- Limiti più piccoli perché ogni elemento stia in mezza foglia: 256 blocchi per estensione, 1 KiB inline,
  symlink fino a 1024 byte.
- `used_blocks` è il numero di blocchi in uso (non più il segnaposto di fine area); `fsck` lo verifica esatto.
  Un inode con `nlink` 0 e senza voci è un **avviso** (file cancellato ancora aperto al momento del crash):
  il kernel lo elimina al montaggio successivo.

### Strumenti (`user/`, CMake, C++23)
Un solo eseguibile `hyperfs` con sottocomandi, più i nomi `mkfs.hyperfs`, `fsck.hyperfs`,
`hyperfs-import`, `hyperfs-export`, `hyperfs-dump` (link simbolici creati da CMake).

```
cmake -S user -B user/build -DCMAKE_BUILD_TYPE=Release && cmake --build user/build
user/build/hyperfs-import cartella immagine.img   # costruisce il volume offline
user/build/fsck.hyperfs immagine.img              # B-tree, chiavi, nlink, estensioni, checksum dati
user/build/hyperfs-export immagine.img cartella-nuova
```
Verificato: `genera_prova.py` e una Maildir sintetica da 30000 file escono identici byte per byte
(contenuto, hard link, symlink, buchi, mtime in ns), `fsck` pulito, e un byte corrotto in un blocco
dati viene rilevato.

### Modulo (`kmod/`)
`make -C kmod` produce `hyperfs.ko`. Montaggio con `get_tree_bdev`, lookup, readdir, read (page cache
con `block_read_full_folio` e `mpage_readahead`), mmap in lettura, esecuzione di binari, symlink,
file speciali, statfs. Sempre in sola lettura: il montaggio forza `SB_RDONLY` e `remount,rw` dà `EROFS`.
Tutto ciò che arriva dal disco è validato (checksum dei nodi, limiti, livelli).

Limiti noti di F2, da chiudere più avanti:
- i checksum dei **dati** non sono ancora verificati dal kernel (li verificano `fsck` ed `export`);
  serve una `end_io` propria, da fare insieme alla scrittura;
- `hfs_get_block` fa una ricerca nell'albero per blocco: va aggiunta una cache delle estensioni;
- niente xattr, ACL, `DIR_INDEX`; il `..` di `readdir` usa il genitore del dentry.

## Come provare il modulo (mai sull'host)

```
tools/vm/run-vm-test.sh <cartella-di-lavoro>                       # kernel dist 6.18.32
KERNEL=... KO=... tools/vm/run-vm-test.sh <cartella-di-lavoro>     # kernel di debug
```
Lo script costruisce l'albero di prova, lo importa in un'immagine, la passa alla VM in sola lettura
e confronta metadati, dimensioni, symlink e sha256 con un manifesto prodotto sull'host.

## Kernel di debug
`<progetto>/kdebug/build-debug-kernel.sh` costruisce il 6.18.32 con KASAN, lockdep e DEBUG_ATOMIC_SLEEP
(sorgenti linux-6.18 + patch-6.18.32, senza genpatches). Prova F2 superata anche lì: nessun
KASAN/lockdep/BUG/WARNING nel dmesg (modulo compilato contro quel kernel in `kdebug/kmod-debug`).

## F3: scrittura (fatto)

### Come funziona (`kmod/`)
- **B+tree copy-on-write** (`btree.c`): ogni modifica copia i nodi del percorso (`cow_seek`), divide i
  nodi pieni scendendo (così il genitore ha sempre posto) e toglie a cascata i nodi vuoti. Ogni nodo
  toccato viene ricalcolato (crc32c) subito, quindi un nodo in cache o su disco ha sempre un checksum valido.
- **Allocatore e commit** (`balloc.c`): mappa dei blocchi in uso in memoria, ricostruita al montaggio
  visitando l'albero (costo proporzionale al volume; la persistenza è lavoro futuro). I blocchi liberati
  restano "in attesa" fino al commit, così lo stato su disco non viene mai toccato. Commit = attesa dei
  bio di dati, scrittura dei nodi, flush, superblocco con FUA (due slot alternati per generazione),
  rilascio dei blocchi in attesa. Parte da `sync_fs`, `fsync`, dal lavoro differito (5 s) e, a spazio basso,
  da `hfs_begin`.
- **Regola di coerenza:** ogni operazione aggiorna nello stesso tratto di lock tutti gli elementi che
  tocca (inode compresi), quindi l'albero è coerente ogni volta che il lock viene rilasciato e il commit
  può avvenire in qualunque momento.
- **Dati** (`file.c`, `extent.c`): restano nella page cache; al writeback ogni blocco sporco va **sempre**
  in un blocco nuovo con il proprio checksum (copy-on-write dei dati), e solo allora la mappa viene
  aggiornata. File inline → normale alla prima scrittura o truncate.
- **Nomi** (`namei.c`): create, mkdir, mknod, symlink, link, unlink, rmdir, rename (senza `EXCHANGE`
  né `WHITEOUT`). **Attributi** (`inode.c`): setattr con truncate, fsync, eliminazione degli inode in `evict`.
- Le cancellazioni possono usare la riserva di blocchi: un volume pieno si può sempre svuotare.
- Se una modifica fallisce a metà, il volume passa in sola lettura (`hfs_abort`) e il disco resta
  all'ultimo commit valido.

### Prove (tutte in VM, mai sull'host)
| Script | Cosa verifica |
|---|---|
| `tools/vm/run-vm-write-test.sh` | Carico deterministico (`workload.sh`) eseguito nella VM e sull'host su una copia; poi `fsck` e confronto byte per byte con l'export. Include letture da cache, a freddo e dopo rimontaggio. |
| `tools/vm/run-vm-crash-test.sh` | La VM viene uccisa a tempi casuali durante un carico di scrittura; ogni volta `fsck` pulito e i file confermati da `sync` esistono con lo sha256 annunciato. |
| `tools/vm/run-vm-stress-test.sh` | Volume pieno (ENOSPC) e svuotamento con recupero dello spazio; 4 scrittori paralleli con rilettura verificata. |

Risultati su 6.18.32 dist **e** sul kernel di debug (KASAN, lockdep, `DEBUG_ATOMIC_SLEEP`): tutte superate,
nessun BUG/WARNING/KASAN/lockdep. Il crash test ha fatto 12 giri (4144 file durevoli verificati) sul kernel
dist e 8 su quello di debug.

### Chiusura di F3 (20/12/2026)
- **xattr** `user.*`, `trusted.*`, `security.*`: item `XATTR` (chiave = hash del nome completo), voci
  impacchettate, limite v0 ~1 KiB per nome+valore (`ENOSPC` oltre). Eliminati con l'inode (evict e recupero
  orfani). `fsck` valida gli item; `hyperfs-import`/`export` li copiano (non le ACL `system.*`).
- **Checksum dei dati verificati in lettura** dal kernel: un blocco alterato dà `EIO` e un avviso nel log,
  i blocchi sani restano leggibili (`run-vm-corrupt-test.sh`).
- **Finestre chiuse:** conversione inline → normale in una sola transazione; i bio di dati tengono un
  riferimento a `struct hfs_io`, sicuro anche con smontaggio concorrente; `hfs_kill_sb` evita la perdita di
  memoria su montaggio fallito.
- **Sostituti di fsx/fsstress/attr** (`tools/test/hfstest.c`, nessuna dipendenza): `fsx` (letture, scritture,
  truncate, mmap, fsync, riaperture contro un modello in memoria), `diff` (stesse operazioni casuali su
  HyperFS e su tmpfs, confronto di errno e albero finale) e `xattr`. Script: `run-vm-posix-test.sh`.
- **Crash con riordino delle scritture:** `run-vm-reorder-test.sh` registra tutte le scritture con
  `dm-log-writes` (kernel dist), poi `tools/test/replay_log.py` ricostruisce l'immagine in punti di crash
  campionati, persistendo solo le scritture protette da flush/FUA piu' un sottoinsieme casuale in ordine
  casuale delle altre; ogni punto: `fsck` pulito e file durevoli presenti con lo sha atteso.
  Risultato: 23 punti (seme 1) e 120 punti (seme 7, 3060 scritture) tutti consistenti.
- Tutte le prove (write, crash, stress, posix, corrupt, F2) superate sul kernel dist e sul kernel di debug
  (KASAN/lockdep): nessun BUG/WARNING.

### Cosa NON è stato fatto o verificato (onestà)
- **xfstests/fsx/fsstress originali** non sono stati eseguiti (non pacchettizzati): i sostituti sopra sono
  piu' semplici. Non c'e' copertura di hole punching, `fallocate`, `O_DIRECT`, ACL POSIX, quote.
- **xattr:** limite ~1 KiB per voce; nessuna ACL (`system.posix_acl_*`).
- **Modello di riordino** del replay: assume che FUA/flush siano rispettati dal dispositivo; non simula
  scritture parziali di un singolo blocco (torn write).
- **ENOSPC sulle pagine sporche:** non c'e' prenotazione dello spazio; se il writeback trova il volume pieno
  la scrittura fallisce (EIO/ENOSPC al `fsync`). `write_begin` rifiuta solo sotto la riserva.
- **Collisioni di hash nelle directory:** con nomi che collidono `readdir` puo' ripetere nomi se il buffer
  finisce a meta' elemento (probabilita' trascurabile con 62 bit).
- Prestazioni: nessuna misura; il montaggio in scrittura visita l'intero albero.


## F4: telemetria e interfaccia per l'orchestratore (fatto, con limiti dichiarati)

Header condiviso `include/hyperfs_ioctl.h`; modulo `kmod/telemetry.c`; client C++23 `user/lib/hyperfs_ctl.hpp`
(classe `hfs::Control`) e riga di comando `hyperfs-ctl`. Gli ioctl si emettono su un descrittore qualsiasi del
volume; quelli che modificano richiedono `CAP_SYS_ADMIN` (verificato: un utente senza privilegi ottiene `EPERM`).

| ioctl | Cosa fa |
|---|---|
| `INFO` | generazione, blocchi totali/liberi/in attesa/usati, stato della telemetria, profilo del supporto |
| `SET_TELEMETRY` | accende/spegne l'anello (spento: nessun costo oltre ai contatori) |
| `EVENTS` | legge dall'anello (4096 voci) a partire da un numero progressivo; dichiara le voci perse |
| `GET_STATS` | contatori per inode, generazione, tipo di foglia, classe, aperture correnti |
| `SET_CLASS` | assegna un numero di classe a un inode (campo `class_id` dell'inode) |
| `SWAP_LEAF` | scambio verificato (vedi sotto) |
| `PROMOTE` | riporta un file INLINE alla foglia di riserva PLAIN |
| `DROP_CACHED` | scrive e scarta la page cache di un inode |

**Eventi:** `OPEN`, `OPEN_EXEC`, `MMAP_EXEC`, `READ` e `WRITE` (con intervallo), `READAHEAD` (pagina letta dal
disco, non dalla cache), `CLOSE`; ognuno con ns monotonico, inode, generazione, pid e hash FNV del nome del processo.

**Contatori persistenti:** nuovo item `STATS` (tipo 6, chiave `(ino, STATS, 0)`) con letture, scritture, aperture,
esecuzioni, byte, letture da disco, ultimo accesso/scrittura. Si scrivono quando l'inode viene salvato (writeback,
`sync`, smontaggio): un inode solo letto viene segnato sporco, quindi **una lettura può causare una scrittura**.
Eliminati con l'inode. `fsck` li valida. Il formato guadagna anche `class_id` nell'inode (era padding).

**`SWAP_LEAF`:** il file di appoggio contiene, scritto con scritture normali, una nuova disposizione dello stesso
contenuto. Il kernel richiede stessa dimensione, generazione attesa uguale (`ESTALE`), nessuno dei due aperto
(`EBUSY`), poi **confronta il contenuto byte per byte** leggendo dalla page cache (quindi con i checksum verificati;
`EILSEQ` se differisce) e scambia estensioni, checksum, tipo di foglia e `nbytes` in UNA transazione, seguita da commit.
Il file di appoggio conserva le vecchie estensioni. Limite: 8192 elementi per file (~2 GiB di estensioni).

### Prove F4
| Script | Cosa verifica |
|---|---|
| `tools/vm/run-vm-ctl-test.sh` | Client C++ statico nella VM (`tools/test/ctltest.cpp`): eventi con offset/lunghezza/pid/comm corretti, `READAHEAD` dopo `DROP_CACHED`, `OPEN_EXEC` eseguendo un programma da HyperFS, `MMAP_EXEC`, anello che si sovrascrive con perdite dichiarate e sequenza contigua, telemetria spenta, contatori, persistenza dei contatori dopo rimontaggio, scambio file frammentato↔contiguo (blocchi fisici verificati con `FIBMAP`, contenuto a caldo e a freddo), scambio inline, scambio buco↔zeri, tutti i rifiuti (`EILSEQ`, `EINVAL`, `ESTALE`, `EBUSY`, `ENOENT`, `EPERM`), promozione, poi `fsck` pulito. |
| `tools/vm/run-vm-reorder-test.sh` | Ora include 60–80 scambi verificati dentro il carico: a ogni punto di crash campionato (100 punti, riordino delle scritture) il file scambiato ha ancora lo sha annunciato e `fsck` è pulito. |

Tutte le prove di F2/F3 sono state rieseguite dopo F4 (dist e debug, KASAN/lockdep): superate.

### Cosa NON è stato fatto in F4 (onestà)
- **Classi di spazio con riserva e limite:** c'è solo l'etichetta `class_id` per inode; la tabella nel superblocco e
  l'applicazione dei limiti non esistono (richiedono contabilità dei blocchi per classe).
- **`SET_LAUNCH_AREA`:** richiede l'item `LAUNCH_AREA` e la regione fisica; rimandato a F5.
- **Foglie specializzate:** il kernel conosce solo PLAIN e INLINE. `SWAP_LEAF` scambia già con verifica, ma la
  decompressione e la ricetta (PACKED, CHUNK, DICT, DB) non esistono: arriveranno con l'orchestratore.
  Per questo oggi lo scambio è fra due disposizioni dello stesso tipo, non una vera archiviazione.
- **Area di appoggio `/.hyperfs/staging/`:** non è creata dal kernel; l'orchestratore può usare qualunque file.
- **Anello mappabile in memoria:** solo lettura via ioctl, niente `mmap`.
- Il kernel crea INLINE solo i symlink (i file INLINE nascono da `hyperfs-import`); `PROMOTE` quindi agisce solo su quelli.
- La generazione `gen` di un inode non cambia a ogni scrittura nella stessa transazione: la sicurezza dello
  scambio poggia sul confronto dei byte, non sulla sola generazione.


## F5: orchestratore `hyperfsd` (C++23, `user/daemon/`)

Ogni funzione ha il suo flag (`--archive`, `--restore`, `--groups`, `--launch`: `off|sim|apply`), predefinito **sim**
(riporta le decisioni senza applicarle). `archive/restore=apply` sono rifiutati con un messaggio: il kernel non ha foglie PACKED.
**Solo `--launch apply` modifica il volume** (ridisposizione dei blocchi di un file tramite file di appoggio + `SWAP_LEAF`).

| Funzione | Stato |
|---|---|
| Eventi e stato per file | Legge l'anello via ioctl, ignora gli eventi del demone stesso, mappa inode→percorso con una scansione (al piu' una al secondo), salva lo stato in un file di testo. |
| Classificazione | SQLite (intestazione, `-wal/-shm/-journal`), ELF, posta (Maildir + intestazioni RFC 5322), altro. |
| Inattivita' con isteresi | `end_period`: archivia dopo N periodi inattivi; ripristina solo con K accessi nella finestra o una scrittura; dopo un ripristino parte una tregua di 2N periodi. DB, ELF e file piccoli non si archiviano mai. |
| Archiviazione (**simulata**) | FastCDC 512 B/4 KiB/32 KiB (normalizzazione 2), BLAKE3 (1.5.5, FetchContent), zstd livello 3, dati grezzi se il guadagno e' sotto il 10%, deduplica per hash, ricette. |
| Ripristino (**simulato**) | Ricostruisce dalla ricetta verificando hash di ogni chunk e dell'intero file; confronta con il file attuale. |
| Gruppi e dizionari (**simulati**) | Ipergrafo da sketch bottom-64 di sequenze di 8 byte (iperarchi troppo comuni scartati), **Mt-KaHyPar** (`sci-libs/mt-kahypar` 1.7.1, preset DETERMINISTIC, obiettivo km1, 4 thread, seme fisso) con ricaduta su un partizionatore interno (greedy con semi lontani + raffinamento) se la libreria manca o l'ipergrafo e' troppo piccolo, ZDICT addestrato sui file di posto pari e valutato su quelli di posto dispari; dizionario accettato solo con guadagno >= 5% sul campione di valutazione. |
| Aree di lancio (**apply**) | Raccoglie i `READAHEAD` dei primi 3 s dopo ogni `OPEN_EXEC` dello stesso pid, calcola l'ordine **mediano** (solo pagine viste in almeno meta' dei lanci), scrive un file di appoggio con le pagine in quell'ordine (`sync_file_range` pagina per pagina, cosi' l'allocatore le mette in sequenza), `SWAP_LEAF`, verifica con `FIBMAP`. Ripianifica solo quando i lanci osservati raddoppiano. |

`hyperfsd analyze <cartella>` esegue classificazione, archiviazione simulata con prova di ripristino byte per byte e
gruppi/dizionari su una cartella qualsiasi, senza modificarla.

### Prove F5
- `hyperfd-unittest` (`tools/test/daemon_unittest.cpp`, sull'host, nessun volume): limiti di dimensione e determinismo di FastCDC, resistenza
  all'inserimento (>= 95% di chunk condivisi), dedup/dati grezzi/ripristino/rilascio dell'archivio, classificazione, tempi esatti e isteresi
  della politica, qualita' del partizionamento (taglio migliore di una ripartizione non correlata, equilibrio, purezza >= 80%), dizionario
  utile su posta simile e scartato su dati casuali o con pochi campioni, ordine mediano e finestra delle aree di lancio.
- `tools/vm/run-vm-daemon-test.sh`: nella VM il demone gira su un volume vero; un programma eseguito 5 volte legge 150 pagine di un file
  in ordine sparso; il demone ridispone il file (contenuto verificato dal kernel, ordine fisico verificato con `FIBMAP`), il contenuto
  resta identico a caldo e a freddo, l'applicazione riparte, nessun file di appoggio resta; la posta inattiva viene "archiviata" in
  simulazione e riportata in uso dopo tre letture; il database SQLite e il programma non vengono mai archiviati; `fsck` pulito.

### Cosa NON c'e' in F5 (onesta')
- **Mt-KaHyPar e' integrato** (inizialmente l'avevo dichiarato non disponibile: avevo cercato solo nel repository `gentoo`, ma il pacchetto e' installato
  dall'overlay `gentoo-mcp-lab`). Su 240 messaggi sintetici in 3 famiglie: costo di taglio 19 con Mt-KaHyPar, 42 con il partizionatore interno, 209 con una
  ripartizione a rotazione; guadagno dei dizionari sul campione di valutazione 19-47%. Nella VM raggruppa 40 messaggi di 2 famiglie esattamente (20+20).
  Mai provato su posta reale.
- **Archiviazione e ripristino NON modificano il volume:** il kernel non ha le foglie PACKED/CHUNK/DICT, quindi i file non occupano
  meno spazio. I numeri (spazio risparmiato, guadagno dei dizionari) sono stime su dati letti, non misure su disco.
- **Aree di lancio per singolo file:** niente regione fisica comune a piu' file; l'ordine e' ricavato dai soli eventi di `READAHEAD`
  (se la pagina era gia' in cache non compare). Sul disco di prova (immagine su file, KVM) non e' stato misurato alcun guadagno di tempo.
- Il demone non e' un servizio (nessun unit file); lo stato salvato non conserva l'archivio simulato (e' in memoria).
- Nessuna prova su posta reale e nessuna misura di prestazioni: i criteri della fase F6 restano da soddisfare.

## F6: prove A-F (eseguite, verdetto: dati reali NO; aggiornato dopo F7 in docs/05)

Rapporto completo in `docs/05-rapporto-prove-F6.md`, numeri grezzi in `docs/f6-risultati/`, ripetibile con `tools/f6/run-f6.sh`.
Corpus sintetico (`tools/f6/gen_corpus.py`); analizzatore offline `hyperfs-f6` (B-E); `tools/vm/run-vm-f6-test.sh` (prova F, traffico `tools/test/mailload.c`).
- Mt-KaHyPar e' integrato nel demone (partizionatore interno come ripiego).
- Demone: `--throttle on|off` (predefinito on): priorita' minima e sospensione quando altri processi usano il volume (da telemetria); `hyperfsd analyze ... --throttle <dir> --loop`.
- Risultati sul corpus sintetico: B 18,6 %, D 14,9 %, C +0,3 % (non conviene), E non meglio di D per tipo (meglio del raggruppamento per dominio: -7,8 %).
- NON fatto: foglia PACKED, contatori dei chunk, persistenza dei dizionari, confini fra utenti, energia/usura, prova del demone sotto pressione di memoria; cortesia con reazione di secondi, non millisecondi.

## F7: foglia PACKED (fatto, con limiti dichiarati)

Dettagli e numeri in `docs/06-foglia-packed.md`. Il kernel conserva file come sequenze di chunk zstd con conteggio dei riferimenti (elementi CHUNK e SEGMENT, bit di feature incompatibile),
legge con decompressione e crc32c per chunk, **verifica byte per byte ogni chunk contro il file** anche quando deduplica, e ripristina da solo (scrittura, truncate, mmap scrivibile, `HYPERFS_IOC_UNPACK`).
`fsck` verifica contatori, segmenti e BLAKE3 di ogni chunk; `libhyperfs`/`hyperfs-export` leggono i file PACKED. `hyperfsd --archive apply --restore apply` archivia e ripristina davvero.
Prove: packed, daemon-pack, packcorpus (corpus sintetico 98 MB), reorder con PACK/UNPACK, regressione completa, kernel di debug; correzione preesistente `migrate_folio`.
- NON fatto: compattamento dei segmenti, dizionari zstd persistiti, cache di chunk nel kernel, confini di condivisione fra utenti, misure di energia/usura, demone sotto pressione di memoria.
- `hyperfs-ctl` e' ora dinamico (dipende da zstd/BLAKE3 tramite libhyperfs): gli initramfs copiano le librerie con `ldd` (anche piatte in `/lib64`).

## F8: dizionari zstd persistiti e `hyperfs-dictstat` (fatto)
Dettagli in `docs/06-foglia-packed.md` (sezione F8). Elemento DICT immutabile con contatore dei riferimenti, ioctl DICT_*/CHUNK_*, ricompressione verificata dei chunk (`CHUNK_RECOMP`), `hyperfs-ctl dict-*`/`recompress`, `hyperfs-dictstat` (offline e a volume montato), uso dei dizionari in `hyperfsd`.
Misura: corpus sintetico 17,19 -> 14,5 MB di chunk con un dizionario. Prove: dict (dist e debug), crash con riordino (63 punti), regressione.
- NON fatto: compattamento dei segmenti (prossimo), politica "tutto PACKED tranne database/incomprimibili" nel demone, creazione automatica dei dizionari da parte del demone, snapshot, fase PLAIN di osservazione come criterio esplicito (oggi: isteresi sull'inattivita').

## F9: compattamento dei segmenti (fatto, da automatizzare)
Vedi `docs/06-foglia-packed.md` (sezione F9). `SEG_LIST`/`CHUNK_MOVE` nel kernel, `hyperfs-ctl compact`. Spazio morto 41 % -> 3,8 % nella prova di cancellazione; verde su dist, debug e crash con riordino.
- NON fatto: compattamento lanciato dal demone, politica "tutto PACKED tranne database/incomprimibili", ordinamento dei chunk per localita' di lettura.

## F10: politica del demone (fatto)
Tutto PACKED tranne database, contenuti incomprimibili (intestazione + campionamento) e file attivi (ripristinati ripetutamente); eseguibili compresi; compattamento a fine periodo (`--compact`). Vedi `docs/06-foglia-packed.md` (F10).
- Prova in VM di eseguibile archiviato + ridisposizione per lancio: fatta (21/12); i programmi lanciati spesso restano PLAIN (vedi docs/06).
- NON fatto: taratura delle soglie su dati reali, ordinamento per localita' di lettura, misure di lettura a freddo su SSD/HDD.

## F11 - parametri di risorsa

Parametri del modulo `cache_kb`, `max_dict_bytes`, `numa_replicas`; flag del demone `--idle-hours`, `--max-mem`, `--numa`; `dict-train --partitions/--size`. Dettagli e limiti in `docs/06-foglia-packed.md` (sezione F11). Prova: `tools/vm/run-vm-params-test.sh`.

## F12 - addestramento automatico dei dizionari

Il demone addestra un dizionario per partizione sui file prossimi all'archiviazione (`--dict-train off|sim|apply`, `--dict-partitions`, `--dict-max`, `--dict-min-kb`, `--dict-retrain-mb`, `--dict-min-gain`), li verifica su campioni esclusi e li crea nel volume. Prova: `tools/vm/run-vm-daemon-train-test.sh`. Dettagli in `docs/06-foglia-packed.md`.

## F13 - decompressione parallela

Pool di spazi di lavoro zstd (`zstd_workers`) al posto del mutex unico `zlock`. Prova: `tools/vm/run-vm-zpool-test.sh`. Dettagli in `docs/06-foglia-packed.md`.

## F14 - NUMA spento di default, cache dei chunk decompressi

`numa_replicas` unico interruttore NUMA (0 di default, inerte con un solo nodo); nuova cache LRU dei chunk decompressi (`chunk_cache_kb`). Prova: `tools/vm/run-vm-ccache-test.sh`. Dettagli in `docs/06-foglia-packed.md`.

## F15 - prenotazione dello spazio per le pagine sporche

Un blocco prenotato per ogni pagina sporca: `write()`/mmap falliscono subito a volume pieno invece di perdere i dati al writeback. Prova: `tools/vm/run-vm-fullvol-test.sh`. Dettagli e limiti in `docs/06-foglia-packed.md`.

## F16 — limite di 16 MiB rimosso
Archiviazione a campate con stato STAGE (docs/06, sezione F16). Prove: bigpack e daemon-big (dist, debug), packed, ctl.

## F17 — HDD/SSD
Tipo di supporto, lettura PACKED a richieste fuse (4601->785), readahead 1 MiB su HDD, discard a ogni commit e FITRIM su SSD (docs/06, sezione F17).

## F18 — riordino fisico per localita'
FILE_CHUNKS, riordino per gruppo nel demone (--relayout) e ctl layout/relayout; salti di lettura -77%, distanza -72% in VM (docs/06, sezione F18).

## F19 — dedup incomprimibili
hyperfsd --dedup: chunk RAW per file incomprimibili con duplicati (docs/06, sezione F19). Prova daemon-dedup su dist e debug.
- F20 snapshot: tabella COW, snap_map, mount -o snapshot=, ctl snap-*, fsck/export/rollback offline (vedi 06).
- F21 dedup gerarchica ricorsiva: sequenze condivise annidate (SEQ_ITEM), FILE_REFS/SEQ_APPLY, planner Re-Pair nel demone (vedi 06).
- F22 Re-Pair incrementale: lotti con tetto di memoria (--seq-mem-mb), min-hash, passate ripetute, nessun lavoro se invariato; F23 riuso sequenze esistenti (SEQ_READ).
- F24 NUMA gerarchico: nodo d'origine per dizionario (campo home, suggerimento), demone --numa-dicts, prima copia sul nodo d'origine.
- F25 prenotazione dinamica dei metadati: riserva in funzione di pagine sporche, altezza e nodi dell'albero; corregge writeback bloccato e rm falliti a volume pieno (run-vm-metafull-test.sh).
- F26 disposizione fisica del B-tree: ioctl TREE_LAYOUT (misura/riordino a passi, idempotente), demone --treelayout (solo HDD), corretto used_blocks stale dopo snap-delete.
- F27 quote utenti/gruppi: uso ricostruito al montaggio, limiti in item QUOTA (bit incompatibile), EDQUOT, soft con grazia, ioctl 28-30, hyperfs-ctl quota-*.
- F28 scrubbing: ioctl SCRUB (rilettura dal disco di nodi, dati, chunk, dizionari, superblocchi), hyperfs-ctl scrub, demone --scrub; rileva, non ripara.
- F29 metadati doppi (un solo disco): `--dup-meta` in mkfs/import; due copie di ogni nodo e della tabella snapshot, riparazione in lettura e con lo scrub. I dati si rilevano soltanto; il guasto del disco non è coperto.

## Roadmap F28–F52 (docs/07-roadmap-F28-F52.md)

La roadmap riusa i numeri F28 e F29 con un altro significato rispetto alle fasi qui sopra: le sue voci si citano come **R-F28**, ecc.

| Voce | Stato nel repository |
|---|---|
| R-F28 doppio conteggio di Re-Pair in simulazione | **Fatto** (sotto) |
| R-F29 RAM e ripresa del demone | **Fatto** (sotto) |
| R-F30 scrubbing online | Coperto in parte dalla nostra F28: niente controllo di coerenza logica (riferimenti), ripresa non persistita |
| R-F31 regressioni e benchmark | In parte: suite in VM, volume pieno, crash con riordino; mancano modello esterno, prova di 72 ore, misure PLAIN/PACKED |
| R-F44 ridondanza | In parte, dalla nostra F29 (solo metadati, stesso disco) |
| R-F31 Regressioni e misure iniziali | **Suite e misure fatte** (sotto); prova di 72 ore avviata, esito da raccogliere |
| R-F32a classificatore e costo delle conversioni | **Fatto in simulazione** (sotto): modello e prove a tempo simulato; non collegato al demone, nessuna telemetria dal kernel |
| R-F32 mappa delle regioni | **Progetto e misura** (`docs/08-regioni-R-F32.md`); nessuna modifica al formato |
| R-F33 – R-F43, R-F45 – R-F52 | Da verificare o fare (la roadmap consiglia il prototipo R-F46 dopo la base di R-F31) |

### R-F28
In simulazione il file a cavallo fra due lotti veniva riletto invariato e contato due volte: con tre file uguali da 80 riferimenti e
lotti da 160 il rapporto dava 18.446.744.073.709.551.540 riferimenti finali e 1.744 byte invece di 3 e 1.820. Nessun effetto sul
volume. Ora `SeqSim` (`seqdedup.hpp`) tiene i file già pianificati e le sequenze nuove con identificativi temporanei (bit 63), e la
simulazione fa le stesse passate dell'applicazione. Se lo stato simulato supera `--seq-mem-mb`, il risultato è dichiarato PARZIALE.
In applicazione guadagno e riuso contano solo le operazioni riuscite; il registro riporta anche quelle pianificate.
Prove: `hyperfd-unittest` (`test_seqrun_dryrun`, con un volume finto: il caso della roadmap, file unici, copie parziali, sequenze
esistenti, file troppo grande, fallimento parziale, lotti da un file, stato oltre il tetto) e `run-vm-daemon-seq-test.sh`
(simulazione e applicazione a lotti di 1300 riferimenti: 2826→538, 26 operazioni, 19.532 byte in entrambe).
**Limite:** con un file per lotto la dedup fra file nuovi non nasce (vale anche in applicazione, ed è invariato).

### Riordino di lancio: SWAP_LEAF occupato
`run-vm-daemon-launch-test.sh` falliva a caso (2 volte su 5) con `SWAP_LEAF: Device or resource busy`: il programma veniva
rilanciato mentre il demone preparava la copia d'appoggio, e il kernel giustamente rifiutava lo scambio. Il difetto era nel
demone, che lo registrava come fallimento. Ora `EBUSY` ed `ESTALE` sono un rinvio («rinviata, file in uso o cambiato») e si
riprova al periodo successivo. Prove: `test_layout_deferred` in `hyperfd-unittest`; 20 prove in VM consecutive superate, con il
rinvio scattato in 9.

### R-F29: memoria dell'intero demone
**Un tetto solo** (`--max-mem`, ora **512 MiB** di default, 0 = nessuno), misurato sull'RSS vero (`membudget.hpp`): ogni attività
dimensiona finestre e cache su ciò che resta. Non è un limite imposto dal kernel: lo stato per file è irriducibile, e se da solo
supera il tetto il demone lo dice e rinvia le attività.

- **Re-Pair:** riferimenti letti a pagine; un file oltre il lotto si lavora a finestre consecutive (che riusano le sequenze delle
  precedenti), controllando la generazione fra l'una e l'altra; cache delle sequenze e loro elenco limitati.
- **Archivio simulato** (predefinito): contenuti tenuti entro una quota, oltre restano solo le impronte (i conti non cambiano, ma
  per quei file non si prova il ripristino); un file oltre un quarto della memoria libera non si simula.
- **Altro:** gruppi della posta su messaggi letti uno alla volta (a campione se non stanno); ridisposizione di lancio una pagina
  alla volta; riordino fisico a finestre; compattamento con gli id dei soli segmenti lavorati; impronte degli incomprimibili
  limitate; `deque` e percorsi duplicati tolti; lo stato dei file cancellati si elimina (prima restava per sempre).
- **Rinvii:** riga `RINVIATO attività di file: motivo e quando riprende`, una volta per esecuzione. A fine corsa: picco RSS.

**Misure** (`run-vm-daemon-mem-test.sh`: 40 041 file, ~160 MiB di contenuti, archivio simulato, 45 s):

| Demone | Picco RSS | File simulati |
|---|---:|---:|
| precedente, nessun tetto | 276 MiB | 40 041 |
| nuovo, 512 MiB | 247 MiB | 40 041 |
| nuovo, 128 MiB | 118 MiB | 40 023 |
| nuovo, 64 MiB | 53 MiB | 40 007 |

File oltre soglia (53 MiB, lotti di 1000 riferimenti): 13 finestre, contenuto identico. Il solo planner (`test_seqdedup_scale`):
494 588 riferimenti in 0,3 s, +27 MiB.

**Ripresa dopo una passata incompleta.** Il demone salvava la firma anche quando la simulazione finiva PARZIALE, e non
riprovava più, nemmeno con più memoria (riprodotto in `test_seq_resume`: 4 controlli falliti sul comportamento precedente). Ora
`SeqSchedule` considera chiusa solo una passata completa; una incompleta (parziale, rinvii, operazioni rifiutate, memoria
insufficiente) si riprova dopo 1, 2, 4 … 64 periodi, prima se la memoria disponibile cresce o i file cambiano. Il tetto si può
cambiare a demone acceso con `--max-mem-file`. A fine corsa il registro riporta il picco di memoria per attività.

**Stato per inode oltre il tetto** (`user/daemon/filetable.hpp`). La tabella dei file ha una quota di un quarto del tetto
(almeno 4 MiB). Oltre, va su disco a fette di inode vicini e se ne tiene in memoria una alla volta; gli eventi di uso si
accumulano a parte e si applicano quando la fetta viene caricata, quindi ogni file è valutato a ogni periodo come prima
(`test_filetable`: stato identico con e senza fette, con file cancellati e aggiunti). Le fette stanno in una cartella privata
sotto `--state-dir` (predefinito `/var/tmp`), mai sul volume seguito, e si cancellano all'uscita.

Misure in VM (40.041 file): tetto 24 MiB → 5 fette, picco 19 MiB, 40.040 file simulati, 2 rinvii. Con 16 MiB e archiviazione
reale: 300 file archiviati, ripristino di un file riletto, file creati e cancellati a demone acceso, `--state` completo,
contenuti identici e fsck pulito.

Costi delle fette: ogni attività che visita i file rilegge e riscrive le fette (I/O in più a ogni periodo); l'archivio
*simulato* non conta i duplicati fra file e non prova il ripristino; il riordino fisico può spezzare una cartella fra più
passate; l'elenco dei candidati all'addestramento dei dizionari è limitato.

**Limiti.** Con pochi file grandi e tetto basso la copertura scende (rinvii). La ripetizione di una parte fra finestre diverse si
coglie solo tramite le sequenze già create. In simulazione un file oltre soglia deve stare intero nel tetto, altrimenti è rinviato.
`hyperfsd analyze` (strumento offline) non ha tetto. Il modulo è invariato.

### R-F31: stress con modello esterno e misure di base

**Strumenti.** `hfs-torture` (`tools/test/torture.cpp`) è un carico deterministico (seme) che tiene un modello di ciò che le
chiamate hanno davvero accettato: creazione, riscrittura, append, scrittura in mezzo, mmap, truncate, unlink, rename, fsync,
pack/unpack/compact, snapshot, quota, riempimento al livello scelto. Ogni chiamata fallita è controllata subito: non deve aver
cambiato nulla. `torture_replay.py` costruisce i crash con riordino delle scritture e per ognuno fa fsck, export e confronto:
ciò che non è stato toccato dopo l'ultimo `syncfs` dev'essere identico, snapshot compresi. Alcune immagini di crash si montano
poi nel kernel, si confrontano, si scrivono e si ricontrollano. Ogni corsa salva `meta.txt` (commit, kernel, modulo, seme).

```bash
FILL=95 SEED=2 tools/vm/run-vm-torture-test.sh crash <cartella>
tools/vm/run-vm-torture-test.sh durata <cartella>          # 72 ore
tools/vm/run-vm-baseline-test.sh <cartella> <corpus>
```

**Difetti trovati e corretti (cinque).**
1. A volume quasi pieno `truncate()` e `open(O_TRUNC)` potevano rispondere `ENOSPC` **dopo** aver già troncato il file
   (`hfs_setattr`): il chiamante crede fallita un'operazione che ha perso il contenuto. Riprodotto a 95, 99 e 100%.
2. Un crash subito dopo l'eliminazione di uno snapshot lasciava `used_blocks` nel superblocco più alto del vero fino al commit
   successivo (fsck: 935 blocchi referenziati contro 1456). Nessun dato perso: il montaggio rw ricalcola la mappa.
3. Con snapshot e volume quasi pieno `fsync`/`msync` potevano rispondere `ENOSPC` su pagine già accettate: `truncate`,
   `unlink` e gli aggiornamenti di inode consumavano i blocchi prenotati (23 liberi contro un minimo di 24). Ora li lasciano,
   e la scrittura differita chiede solo lo spazio del suo percorso nell'albero.
4. Demone: segmentation fault nella dedup gerarchica se un file veniva troncato fra la scansione e il caricamento del lotto
   (lista vuota in `seq_plan`). Regressione della lettura a pagine di R-F29; coperta da `test_seq_emptied`.

5. Con snapshot e volume pieno la cancellazione di un inode (e di conseguenza `truncate` e il ripristino di un file PACKED) poteva
   finire i blocchi a metà di una transazione e il modulo abortiva (volume in sola lettura, stato su disco intatto). La causa:
   con uno snapshot nulla si libera, e i blocchi liberati nella transazione restano «in attesa» fino al commit (nei tre casi
   riprodotti: 0 liberi e 105–492 in attesa). Ora la cancellazione procede a passi dall'ultimo elemento al primo, con
   `hfs_make_room()` che fa un commit fra un passo e l'altro; se lo spazio non basta l'inode resta orfano (prefisso valido del
   file) e viene eliminato al montaggio successivo, senza abort. `truncate` a 0 e ripristino PACKED verificano lo spazio prima
   di toccare qualcosa e rispondono `ENOSPC` senza modifiche. `fsck` non segnala più come errore il prefisso di un orfano.
   Riprodotto con `SEED=11|21|22|25 FILL=97 DAEMON=1 SECONDS_RUN=200 EVERY=15 tools/vm/run-vm-torture-test.sh durata <cartella>`
   (l'ABORT in 3 semi su 6 prima, 0 su 4 dopo). La prova mirata `tools/vm/run-vm-snapdel-test.sh` passa ma **non** riproduce
   il difetto (file troppo compressibili): resta come prova di non regressione.
   Limiti: dentro un elemento con più riferimenti la transazione resta unica (budget stimato, massimo 32 riferimenti per volta);
   un orfano lasciato per mancanza di spazio tiene occupato lo spazio fino al montaggio successivo.

**Un caso non spiegato:** alla prima prova di durata il demone è terminato senza messaggio di chiusura, prima che lo script
registrasse il codice di uscita; forse è il difetto 4, non è dimostrato.

****Crash, 25 epoche e 1500 operazioni per riga** e 1500 operazioni per riga** (tutte: 0 punti incoerenti, recupero nel kernel e fsck riusciti):
0% · 95% · 99% · 100% · demone in parallelo a 0% e 95% (semi 1–6; 63–66 punti di crash ciascuna).

**Misure di base** (VM 4 CPU e 1 GiB, volume su disco rotante dell'host senza cache, mediana di 3 letture a freddo;
3.376 file piccoli per 98 MB, un file da 256 MiB comprimibile senza duplicati, 16 MiB per il casuale):

| Prova | PLAIN | PACKED |
|---|---:|---:|
| Spazio usato | 375 MiB | 243 MiB |
| File piccoli, sequenza di lettura | 19,9 MB/s | 7,4 MB/s |
| File grande, lettura sequenziale | 45,8 MB/s | 13,1 MB/s |
| Casuale 4 KiB (16 MiB) | 2,3 MB/s | 2,0 MB/s |
| CPU per leggere il file grande | 2,5 s | 5,0 s |

Scrittura iniziale PLAIN: 394 MB sul disco in 10,3 s (37 MB/s logici). Archiviazione di tutto: 37 s, 24 s di CPU.
**La lettura PACKED è 3 volte più lenta di PLAIN pur leggendo meno dal disco**: è il punto di partenza di R-F46.
Limiti: disco virtuale su HDD, una sola macchina, tempi presi nel guest; il casuale PLAIN varia molto (1,9–3,4 MB/s).

**Prova di 72 ore: difetto trovato e corretto.** La corsa del 2026-12-21 (commit 648d3ec, seed 2026, riempimento 80%, demone)
è fallita dopo circa 27 minuti con `ABORT (mappatura blocco, errore -117)`; una corsa del 22/12 con diagnostica aggiunta è
fallita allo stesso modo a 1526 s (writeback di una pagina di un file diventato PACKED).

- **Causa:** `page_mkwrite` non era escluso dalle conversioni di foglia. L'archiviazione controllava che nessuno avesse il
  file aperto, ma chi lo apriva dopo e scriveva via `mmap` sporcava una pagina di un file che stava diventando PACKED. Stesso
  buco in `SWAP_LEAF`. Oltre all'ABORT si potevano perdere scritture.
- **Correzione:** `invalidate_lock` condiviso in `page_mkwrite`, esclusivo in archiviazione e scambio, con lo svuotamento delle
  pagine sporche dentro il lock; il writeback ricontrolla il tipo sotto `tree_lock`.
- **Gara in lettura (stesso percorso):** un ripristino fra il controllo del tipo e la ricerca dei chunk dava `I/O error`. Ora si
  ricontrolla sotto `tree_lock` e si ripiega sulla lettura PLAIN. Riprodotta solo con un ritardo iniettato nel modulo.
- **ENOSPC spurio:** il ripristino PACKED rifiutava con il volume quasi vuoto perché i blocchi liberati aspettavano il commit.
  Ora forza il commit prima di rifiutare. La `write_begin` ha un controllo simile sulla riserva minima, non toccato.
- **Prova:** `tools/vm/run-vm-mmaprace-test.sh` (riproduceva l'ABORT in 3,7 s). Dopo: passa anche con KASAN/lockdep; regressioni
  e matrice dei crash (6 configurazioni, 0 inconsistenze) passate.

La corsa di 72 ore è ripartita il 2026-12-22 con il modulo corretto, in `<progetto>/durata-72h/run`; **esito da raccogliere**.

### R-F32a: classificatore e costo delle conversioni

Ipotesi verificata: una decisione per inode si può prendere con un costo a decadimento e un rischio di modifica di Poisson,
senza oscillare, e si può provare con tempo simulato prima di toccare il demone.

- `user/daemon/classifier.hpp` (solo logica, il tempo è sempre un parametro): telemetria per inode (conteggi e byte per tipo di
  operazione e origine: domanda, lettura anticipata, backup, scrubbing, demone), istogramma delle distanze per flusso (una classe
  sequenziale più classi logaritmiche), tre componenti a decadimento con emivite 15 minuti / 24 ore / 7 giorni
  (`P = P_prec * 2^(-dt/emivita) + costo`, orologio all'indietro senza effetto, salti in avanti limitati), costo iniziale assegnato
  una volta per identità `(inode, generazione)`, `V = spazio + risparmio letture − conversione − p·ripristino − penalità` con
  `p = 1 − exp(−λH)`, ingresso con margine, uscita sotto soglia, fascia intermedia che conserva lo stato, vincolo P99 a parte,
  attesa dopo conversioni annullate presto (1, 4, 16, 64 ore, tetto 30 giorni; scende solo se una conversione sopravvive alla
  finestra di prematurità), esclusioni dell'amministratore, finestre di inattività per VM (45 giorni) e database (14 giorni), stato
  `open_write` non osservabile = incerto. Stato salvabile e ricaricabile.
- `tools/test/classifier_test.cpp` (`hyperfd-classifier-test`, esito `CLASSIFIER_OK`): esempio numerico del documento (−70 e +70),
  decadimento, file comune, database attivo / chiuso per 90 giorni / incerto, VM aperta inattiva / spenta / singola riaccensione /
  riaccensioni giornaliere, carico alternato lungo e a ciclo corto (le conversioni si fermano), due lettori sequenziali intercalati
  (restano sequenziali per flusso, casuali se visti come uno solo), lettura anticipata fuori dall'istogramma, scritture
  concentrate con fsync, append, amplificazione, ripresa dopo riavvio, inode riusato, esclusioni, P99, scala dell'attesa,
  fallimento locale contro diffuso (regioni).
- Durante la scrittura delle prove ho corretto tre difetti del mio primo modello: le scritture della finestra aperta non contavano
  nella valutazione, la scala dell'attesa partiva dal gradino sbagliato, e la penalità era troppo piccola rispetto al costo di
  una conversione (ora proporzionale a conversione + ripristino) e scendeva troppo presto (ora serve una conversione sopravvissuta).
- **Non fatto:** nessuna telemetria dal kernel (i contatori di cache miss e decompressioni sono campi della struttura, non ancora
  alimentati); il demone non usa il classificatore; la tabella dei segnali è implementata come funzione (`read_signal`) ma le azioni
  sono solo registrate; i costi (GiB·ora, ms per MiB) sono valori di partenza ricavati dalle misure di R-F31, **non calibrati**; il
  controllo di calibrazione del modello di Poisson su carichi a raffiche non è stato eseguito. Il filtro dei tipi ammessi in `policy.hpp`
  e quello di `maybe_train()` non sono stati riesaminati.

### R-F32: mappa delle regioni

Progetto in `docs/08-regioni-R-F32.md` (voce di mappa, invarianti, bit `HFS_INCOMPAT_REGION`, volumi vecchi, recupero, fsck, export) e
misura della perdita di deduplica con `tools/test/region_dedup.cpp` (64 MiB di corpus, 24 posizioni): con regioni a offset fissi
un inserimento di 1 byte costa 5,5% del file con regioni da 64 KiB e 0,10% con 4 MiB, e cambia metà delle regioni; con confini decisi
dal contenuto costa come il taglio continuo (0,009%) e cambia 1–2 regioni. Conclusione: la mappa ha offset e lunghezza espliciti.
Non misurato: latenza P99 della prima modifica e lettura parallela (R-F33, R-F46). Nessuna modifica al formato o al modulo.

### R-F46: dove va il tempo leggendo un file PACKED, e lettura anticipata

**Fase e partenza.** R-F46, da bc9e91d. Ipotesi: con un solo lettore conviene distribuire la decompressione su più CPU.

**Misura (file PACKED da 128 MiB, 29499 chunk da circa 4,5 KiB, disco rotante, VM, prova di 72 ore in corso sullo stesso disco,
contatori di tempo temporanei non salvati nel codice).** Su 14,2 s di lettura anticipata: I/O dei dati 5,7–7,0 s, ricerca delle
voci dei chunk nel B-tree 5,0–6,2 s, risoluzione dell'intervallo (`packed_locate`) 1,4–1,6 s, decompressione 0,44–0,50 s (circa
3%), copia 0,03 s. **Su questa macchina l'ipotesi non è confermata:** decomprimere in parallelo darebbe quasi nulla, il tempo è
I/O sincrono di un chunk per volta. Su NVMe e con il decoder alimentato da RAM non ho misurato.

**Intervento.** `packed_prefetch_window()` in `kmod/packed.c` e `hfs_leaf_readahead()` in `kmod/btree.c`: per le finestre di
almeno 64 KiB raccoglie gli identificatori dei chunk (al massimo 1024), li ordina, richiede in anticipo le foglie del B-tree e poi
i blocchi dati. Sono solo `sb_breadahead`: gli errori si ignorano, il percorso sincrono resta quello che verifica tutto. Nessun
cambiamento di formato. Si spegne con `/sys/module/hyperfs/parameters/packed_prefetch` (acceso di default).

**Prima e dopo** (mediane di 4 giri alternati nella stessa VM, cache svuotate, contenuti confrontati, fsck pulito):

| Lettura | Spenta | Accesa |
|---|---|---|
| File grande, 128 MiB | 15,8 s | 12,7 s |
| 3376 file piccoli | 13,9 s | 12,7 s |
| Casuale 4 KiB (4 MiB) | 2,0 s | 2,8 s |

I singoli giri oscillano molto (casuale: 1,0–4,2 s): considero dimostrato solo il guadagno sul file grande. Senza la soglia di
64 KiB i file piccoli peggioravano (8,4 → 11,3 s).

**Verifiche.** Kernel normale: posix, stress, seq, packed, ctl, corrupt, fullvol, scrub, dup, snap, daemon-pack, daemon, daemon-seq
e mmaprace superate. Kernel di debug (KASAN, lockdep): packed, snap, seq, daemon-pack, mmaprace superate. Matrice dei crash: 6
configurazioni, 0 stati incoerenti. `posix` al primo giro ha superato il limite di 900 s dello script (log perso); rilanciata con
limite 1800 s è passata in 931 s. Non ho misurato quanto durava senza la prova di 72 ore.

**Limiti.** Il criterio di accettazione di R-F46 (due decodifiche sovrapposte per un solo lettore) non è soddisfatto né tentato.
Le referenze a sequenze non vengono anticipate. `packed_locate` resta una scansione lineare. Misure da ripetere a macchina ferma.

**Prossimo passo consigliato.** Ripetere la misura dopo la prova di 72 ore; poi ridurre il costo di ricerca nel B-tree e di
`packed_locate`.

## Limiti noti: funzioni mancanti

ACL, export NFS, `fallocate`, `O_DIRECT`, ridimensionamento, reflink, scrittura parziale nei file PACKED, codec a moduli,
nuovi predefiniti per il lock e verifica su 6.18: vedi [`17-limiti-risolti.md`](17-limiti-risolti.md).

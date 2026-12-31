# Limiti noti: cosa è stato fatto e cosa resta

Tutte le prove del modulo girano in una macchina virtuale su file immagine; ognuna si chiude con `fsck` sull'host e con il
confronto byte per byte del contenuto (dentro la VM o sull'immagine esportata). Dati solo sintetici.

## Funzioni del VFS

| Funzione | Come | Prova |
|---|---|---|
| ACL POSIX | attributi `system.posix_acl_*`; ereditarietà, `chmod`, import ed export; `HFS_INCOMPAT_ACL` | `ext` |
| Esportazione NFS | handle con numero di inode a 64 bit; i genitori si ricavano dall'albero al primo bisogno | `ext`, `nfs` |
| `fallocate` | modo 0, `KEEP_SIZE`, `PUNCH_HOLE`, `ZERO_RANGE`; estensioni `PREALLOC` scrivibili sul posto | `ext` |
| `O_DIRECT` | pagine di appoggio, checksum verificati in lettura; scritture allineate in copia | `ext` |
| Ridimensionamento a caldo | `HYPERFS_IOC_RESIZE`, `hyperfs-ctl … resize [MiB]` | `ext` |
| Reflink e deduplica | estensioni `PLAIN` condivise; riferimenti solo in memoria, ricostruiti al montaggio; `HFS_INCOMPAT_REFLINK` | `reflink`, `ext`, `nfs` |

Limiti dichiarati:

- **Riduzione a caldo solo se la coda del volume è libera.** Non si spostano dati; l'allocatore procede in avanti, quindi
  dopo una crescita e nuove scritture la coda è spesso occupata. Spostare blocchi a volume montato è un lavoro a sé.
- `fallocate`: niente `COLLAPSE_RANGE` né `INSERT_RANGE`. La preallocazione garantisce i blocchi dei dati, non i nodi
  dell'albero che servono a dividere le estensioni. Con le quote attive `KEEP_SIZE` oltre la fine del file è rifiutato.
- ACL: al massimo il contenuto di un attributo esteso (circa 1 KiB, un centinaio di voci).
- NFS: i numeri di inode non si riusano e non c'è un numero di generazione; un montaggio di snapshot ha lo stesso UUID
  del volume, quindi va esportato con `fsid=` esplicito.
- `O_DIRECT` non allineato e file `INLINE` o `PACKED` passano dalla cache delle pagine.
- Deduplica su richiesta rifiutata (`EOPNOTSUPP`) per i file `INLINE`, `PACKED` e con base: sono già deduplicati o troppo piccoli.
- Il clone di un file `PACKED` resta `PACKED` solo se è l'intero file in un file vuoto; un intervallo lo ripristina.

## Lock unico sul B-tree: ridotto, non tolto

Il volume ha ancora un solo `tree_lock`. Si è ridotto il lavoro fatto sotto di esso accendendo di default tre meccanismi
già presenti e spenti: `wb_batch=256` (una transazione per molte pagine, blocchi contigui), `group_commit` (gli `fsync`
concorrenti condividono un commit) e `lazy_seal` (checksum dei nodi una volta al commit). Mediane di 3 esecuzioni in VM
(32 vCPU, immagine su file, 2 GiB e 32000 file), tutte con `fsck` pulito:

| fase (op/s o MiB/s) | thread | prima | `group_commit` + `wb_batch=256` | + `lazy_seal` (nuovo predefinito) |
|---|---|---|---|---|
| scrittura sequenziale | 1 / 32 | 241 / 178 | 441 / 412 | 483 / 510 |
| scrittura casuale | 1 / 32 | 18636 / 3488 | 21149 / 14941 | 29366 / 24880 |
| creazione | 1 / 32 | 24842 / 12216 | 24926 / 13168 | 37419 / 18390 |
| cancellazione | 1 / 32 | 31992 / 29294 | 31471 / 30679 | 59999 / 52257 |
| `append` + `fdatasync` | 1 / 32 | 288 / 196 | 312 / 317 | 314 / 280 |
| lettura sequenziale dei file scritti | 8 / 32 | 538 / 430 | 3997 / 4042 | 4090 / 4497 |

Resta da fare, e non è stato fatto:

- **Commit fuori dal lock.** `fdatasync` non scala perché il commit tiene il lock mentre aspetta il disco. Toglierlo richiede
  due transazioni vive insieme (mappe dei blocchi liberati, attesa dei dati e spazio disponibile separati): è il cuore
  della consistenza ai crash e va fatto a parte, con la sua matrice di crash.
- **Lock per nodo** o gruppi di allocazione: riscrittura di `btree.c` e dell'allocatore. btrfs, che li ha, sulle
  cancellazioni concorrenti non scala comunque (vedi `14-misure-prestazioni.md`).
- `verify_once` rende molto ma resta spento: una corruzione in RAM di un nodo già letto non si vedrebbe.
- `lazy_delete` e' acceso di default dal 28-12-2026: lo spazio dei file cancellati torna libero con un ritardo.

## Scrittura parziale nei file PACKED

La prima scrittura trasforma gli elementi del file in una **base** (`HFS_BASE_ITEM`, stesso formato, stessi riferimenti ai
chunk) sotto un file `PLAIN` senza estensioni (`HFS_INO_OVERLAY`, `HFS_INCOMPAT_OVERLAY`). Un blocco scritto copre la base;
gli altri si leggono ancora dai chunk. Il costo della prima scrittura dipende dall'indice, non dalla dimensione del file.
Allungare il file non lo ripristina; accorciarlo (non a zero), `fallocate`, clonarne un intervallo, `unpack` e una nuova
archiviazione sì. Prova: `overlay` (scritture da 1 byte, casuali, `mmap`, `O_DIRECT`, snapshot, rimontaggio, ripristino).

Limiti: la lettura della base va un blocco alla volta, senza l'anticipo dei file `PACKED`; i file con base non entrano
nello scambio di foglia (`EBUSY`); il demone li vede come `PLAIN`.

## Codec come moduli

`kmod/hyperfs_codec.h` espone `hfs_codec_register`. Il superblocco elenca i codec usati (`codecs`,
`HFS_INCOMPAT_CODEC_EXT`) e il montaggio li richiede. `hyperfs_codec_hex.ko` è il codec di esempio. Prova: `codec`
(rifiuto senza modulo, caricamento automatico alla prima archiviazione e al montaggio, modulo in uso non scaricabile).

Limiti: l'interfaccia copre i codec "contenuto decodificato + ricetta (larghezza, fine riga)". JPEG XL e simili
richiedono un decodificatore grande nel kernel e una ricetta diversa: non fatti. Il nodo resta limitato a 128 KiB.
La prova usa il `modprobe` di kmod: quello ridotto di BusyBox non legge gli alias dei moduli.

## Verifiche

| Ambiente | Prove | Esito |
|---|---|---|
| Linux 6.19.9 | tutte le prove in VM tranne `baseline` e `f6`, comprese le nuove | superate tranne `treelay` |
| Linux 6.18.32 (`defconfig` della VM) | le stesse tranne `nfs`, `bigpack`, `torture` | 48 superate, fallisce `treelay` |
| Linux 6.19.9 con KASAN e lockdep | 22 prove: scrittura, archiviazione, snapshot, crash, demone e le nuove | superate, nessun messaggio del kernel |
| crash | `torture crash` (65 punti, 0 stati incoerenti), `reorder`, `newcrash` (40 uccisioni) | superate |

`treelay` falliva già prima di queste modifiche, con gli stessi numeri (`702 -> 702`): non è stata analizzata.

Attese aggiornate in prove esistenti, perché scrivere in un file `PACKED` non lo ripristina più: `seq`, `daemon-seq` e
`bigpack` ora chiamano `unpack`. In `daemon-identify` la riga del primo plugin usciva dal log troncato.

Le prove vogliono un corpus: la maggior parte `tools/gen_corpus.py` (cartella `rappresentativo`), `bigpack` una cartella con
un `big.bin` di almeno 200 MB. `nfs` richiede un kernel con `CONFIG_NFSD`; `reorder` e `torture` il modulo `dm-log-writes`.

Non provato:

- ordine delle scritture sul supporto (`dm-log-writes`) per reflink, base dei file `PACKED`, codec e ridimensionamento:
  `newcrash` controlla l'atomicità delle transazioni, non l'ordine dei flush;
- uso concorrente delle funzioni nuove da molti thread;
- NFS su 6.18, e KASAN su 6.18;
- guadagno dei nuovi predefiniti su disco reale: le misure sopra sono su immagine su file.

## Licenza

`GPL-2.0-or-later` per il repository (`LICENSE`, righe SPDX dei sorgenti). Il modulo dichiara `MODULE_LICENSE("GPL")`, che il
kernel intende come GPL versione 2 compatibile.

## Lettura a tratti (`read_runs`)

Di default l'anticipo di lettura cercava nell'albero e inviava un bio per ogni blocco da 4 KiB. Il percorso a tratti
(una ricerca e un bio per ogni tratto contiguo) c'era già, ma solo con `adaptive_window`. Ora è il predefinito, con la
quantità di anticipo decisa dal kernel; `read_runs=0` torna come prima. I file con base restano sulla via vecchia. La
telemetria continua a dare un evento per pagina.

| MiB/s (VM 32 vCPU, mediane di 3) | prima | dopo | ext4 |
|---|---:|---:|---:|
| lettura sequenziale, 1 thread | 856 | 1.696 | 1.791 |
| lettura sequenziale, 32 thread | 2.258 | 9.476 | 5.929 |
| rilettura dopo scritture casuali, 32 thread | 1.322 | 1.426 | 3.980 |

La rilettura resta lontana: con la copia in scrittura le riscritture casuali spezzano il file in molti tratti, mentre
ext4 riscrive sul posto.

## Discard spento di default

Il discard a ogni commit era la causa principale del distacco in scrittura casuale: ogni blocco riscritto ne libera uno
isolato, quindi circa una richiesta di discard per blocco (108.000 su 128.000 scritture), inviate una alla volta sotto il
`tree_lock`. Ora il predefinito e' `discard=0`, come in ext4 e XFS: lo spazio si scarta con `fstrim` (da pianificare,
per esempio una volta la settimana). `discard=1` torna come prima.

| scrittura casuale 4K, op/s (VM 32 vCPU, mediane di 3) | discard=1 | discard=0 |
|---|---:|---:|
| 1 thread | 37.113 | 71.920 |
| 32 thread | 40.928 | 80.692 |

Nel benchmark completo alternato a 32 thread (5 corse) anche l'append con `fdatasync` sale, da 3.669 a 4.605 op/s; le altre
fasi restano entro la dispersione.

Misure su file immagine: qemu ignora il discard, quindi qui si paga solo il giro della richiesta. Su un SSD vero il costo
e' diverso e non e' stato misurato.

## Rilettura di file riscritti a caso (`read_gap`)

Dopo riscritture casuali i blocchi vecchi di un file restano separati da piccoli buchi e quelli nuovi sono contigui fra
loro ma sparsi nel file. Leggendo i tratti nell'ordine del file, per 4 GiB partivano circa 224.000 richieste da 19 KiB
(ext4, che riscrive sul posto: 4.100 da 1 MiB). Ora i tratti di ogni finestra di anticipo si ordinano per posizione su
disco, e quelli separati al piu' da `read_gap` blocchi (predefinito 4) si leggono con un bio solo, scartando il resto.
Le richieste scendono a circa 20.000 e i byte letti salgono dell'11%.

| rilettura, MiB/s (VM 32 vCPU, mediane di 3 corse alternate) | prima | dopo |
|---|---:|---:|
| 32 thread | 1.378 | 7.212 |

A 1 thread l'esito non e' stabile: in due serie di benchmark completi e' peggiorato (468 -> 361, 5 corse), in una terza
e' migliorato (478 -> 520, 3 corse). La causa non e' stata trovata. Il confronto con ext4 non e' conclusivo: nello stesso
giorno ext4 ha dato da 1.912 a 11.418 MiB/s a 32 thread.

## Creazione e cancellazione: tempo di ritorno a 32 thread

Cancellazione: il limite dei nomi annotati (16.384) e quello degli inode differiti (65.536) si riempivano, e da li' in poi
ogni unlink ripiegava sul lock esclusivo, scaricando tutta la coda dentro la chiamata. Ora i limiti sono 131.072 e
262.144, e unlink prende il lock esclusivo solo se la coda ha al piu' 64 voci. Costo: al commit lo scarico, sotto lock,
puo' essere piu' lungo (non misurato).

Creazione: l'inode in memoria si prepara prima di prendere tree_lock. Resta una sezione esclusiva per file (inserimento
dell'inode e della voce di cartella): a 32 thread e' il limite.

| 32 thread, op/s (VM 32 vCPU, mediane di 3 corse alternate) | prima | dopo | ext4 |
|---|---:|---:|---:|
| cancellazione, solo ritorno | 298.000 | 497.000 | 447.000 |
| creazione, solo ritorno | 156.000 | 175.000 | 384.000 |
| cancellazione con syncfs | 173.000 | 188.000 | 307.000 |
| creazione con syncfs | 70.000 | 75.000 | 63.000 |

La scrittura casuale a 1 thread ha dato 82.000 prima e 78.000 dopo, con intervalli sovrapposti: non conclusivo.

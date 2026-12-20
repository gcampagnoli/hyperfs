# HyperFS — stato dello sviluppo (server di prova, 20/12/2026)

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

### Cosa NON è stato fatto o verificato (onestà)
- **xattr:** non implementati (né lettura né scrittura). La spunta «scrittura degli xattr» di F3 resta aperta.
- **fsx, fsstress, xfstests «quick»:** non installati; il criterio di uscita di F3 chiede di farli passare.
  Al loro posto ci sono le tre prove sopra, che sono più deboli.
- **Il crash test non riordina le scritture:** uccidere QEMU con `kill -9` conserva tutto ciò che il guest
  ha inviato al disco; prova la logica di recupero a punti di commit arbitrari, non la tenuta ai riordini
  sotto una barriera di flush. Per quello serve `dm-log-writes` (da installare e provare).
- **Checksum dei dati in lettura:** il kernel ancora non li verifica (lo fanno `fsck` ed `export`).
- **ENOSPC sulle pagine sporche:** non c'è prenotazione dello spazio; se il writeback trova il volume
  pieno la scrittura fallisce (EIO/ENOSPC al `fsync`). `write_begin` rifiuta solo sotto la riserva.
- **Conversione inline → normale:** fra la conversione e il writeback della prima pagina c'è una piccola
  finestra in cui un commit potrebbe fissare un file senza dati; da chiudere scrivendo subito il blocco.
- **Bio di dati:** `hfs_end_write_bio` chiama `wake_up_all` dopo il decremento; in teoria uno smontaggio
  concorrente potrebbe liberare `sbi` prima. Da rendere sicuro con un riferimento al superblocco.
- **Collisioni di hash nelle directory:** se piu' nomi collidono (probabilità trascurabile con 62 bit)
  `readdir` può ripetere dei nomi quando il buffer finisce a metà elemento.
- Prestazioni: nessuna misura; ogni blocco scritto costa alcune operazioni sull'albero, e il montaggio
  in scrittura visita l'intero albero.

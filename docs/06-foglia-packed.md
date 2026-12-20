# Foglia PACKED (F7, 20/12/2026)

La foglia PACKED conserva un file come sequenza di **chunk** compressi (zstd) e condivisi fra file con conteggio dei riferimenti.
Chiude il punto che il rapporto F6 indicava come primo ostacolo ai dati reali: archiviazione e ripristino ora **modificano davvero il volume**
(`hyperfsd --archive apply --restore apply`).

## Formato (include/hyperfs_format.h)

- Inode con `leaf_type = 2`. Un file e' tutto PLAIN o tutto PACKED; i chunk coprono `[0, dimensione)` senza buchi (un file con buchi diventa denso).
- `FILE_EXTENT` PACKED: chiave `(ino, FILE_EXTENT, offset del primo chunk dell'elemento)` — **non allineato**; dati: `hfs_packed_extent` + fino a 90 `hfs_packed_ref {id, len}`.
  Ogni elemento inizia dove finisce il precedente. Nessun elemento CSUM.
- `CHUNK`: chiave `(HFS_CHUNK_OBJ = 2^62, CHUNK, id)`, `id` = primi 8 byte dell'impronta BLAKE3. Dati (64 byte): impronta completa, raw_len, comp_len,
  codec (0 grezzo, 1 zstd), `dict_id` (riservato, 0), `refs`, posizione (segmento + offset), `crc32c` dei byte memorizzati.
- `SEGMENT`: chiave `(HFS_CHUNK_OBJ, SEGMENT, blocco iniziale)`: run contigua di 1..16 blocchi che ospita i chunk impilati senza padding; `live` = chunk vivi, `used`.
- Bit di feature incompatibile `HFS_INCOMPAT_PACKED`: impostato al primo file archiviato; un kernel senza supporto rifiuta il montaggio.

## Principi

- **Il kernel non si fida di cio' che riceve.** `HYPERFS_IOC_PACK` riceve dall'orchestratore i chunk (impronta, byte compressi) gia' calcolati. Per ogni chunk il kernel lo decomprime
  e lo confronta byte per byte con il file letto dalla page cache (checksum dei blocchi verificati) — **anche quando il chunk esiste gia'**: la deduplicazione e' verificata, non presunta.
  BLAKE3 non e' mai calcolata nel kernel, serve solo come chiave. Un errore dell'orchestratore puo' far rifiutare l'operazione (EILSEQ), mai corrompere un file.
- **Una transazione.** Verifica (nessuna modifica all'albero), poi piano di allocazione (le run si prendono tutte prima: un fallimento non lascia nulla a meta'), poi tutte le modifiche
  in un'unica transazione. Fino al commit resta valido lo stato vecchio (blocchi PLAIN ancora in uso). Pack e unpack **non forzano il commit**: archiviazioni ravvicinate condividono il segmento aperto.
- **Segmento aperto solo dentro una transazione.** I chunk nuovi si accodano in un segmento; al commit la coda non usata viene restituita. Cosi' non si riscrive mai un blocco gia' committato.
- **Ogni foglia supporta ogni operazione.** Scrittura, `truncate`, `mmap` scrivibile su un file PACKED lo riportano PLAIN (decompressione, blocchi nuovi con checksum, tutto in una transazione) e poi proseguono normalmente.
  `truncate(0)` e la cancellazione eliminano direttamente i riferimenti.
- **Contatori esatti.** `fsck` ricalcola i riferimenti di ogni chunk dagli elementi PACKED di tutti i file e li confronta con `refs`; controlla `live` dei segmenti, sovrapposizioni, blocchi usati due volte,
  `nbytes` degli inode, copertura densa, e **decomprime ogni chunk verificando crc32c, lunghezza e BLAKE3**.

## Interfaccia

- `HYPERFS_IOC_PACK` (ino, expect_gen, chunk, dati): errori ESTALE, EBUSY (file aperto), EINVAL (inline, vuoto, > 16 MiB, non PLAIN), EILSEQ (contenuto diverso), EEXIST (stesso id con impronta diversa), ENOSPC.
- `HYPERFS_IOC_UNPACK` (ino, expect_gen). `HYPERFS_IOC_INFO` riporta file, chunk, riferimenti, byte decompressi/memorizzati (valori nulli se il volume e' montato in sola lettura: il conteggio si fa alla scansione del montaggio in scrittura).
- `hyperfs-ctl pack|unpack <file>`; `hyperfsd run ... --archive apply --restore apply`: archivia i file inattivi, ripristina quelli tornati in uso (isteresi invariata), nota i file che il kernel ha gia' riportato PLAIN per una scrittura.

## Verifiche eseguite (tutte in VM, file immagine, kernel dist 6.18.32 e kernel di debug con KASAN/lockdep)

| Prova | Esito |
|---|---|
| `run-vm-packed-test.sh`: 12 file archiviati (dedup anche fra file e dentro lo stesso file, chunk grezzi, file di 3 MB), lettura da freddo, letture a offset non allineati, rimontaggio, piano falso (EILSEQ su chunk nuovi **e** su chunk esistenti), append/sovrascrittura/truncate parziale/mmap scrivibile/`unpack`, cancellazione di file con chunk condivisi, `fsck` host, byte alterato in un segmento (fsck lo trova, il kernel risponde EIO solo per quel file e non va in errore) | PASS su dist e su kernel di debug |
| `run-vm-daemon-pack-test.sh`: `hyperfsd` archivia 40 messaggi, non tocca database ed eseguibile, il kernel ripristina un file scritto, il demone ripristina un file tornato in uso e poi lo riarchivia, contenuti identici, `fsck` pulito | PASS su dist e su debug |
| `run-vm-reorder-test.sh` (dm-log-writes, scritture riordinate) con PACK/UNPACK dentro il carico, 64 e 80 punti di crash | tutti consistenti (fsck con verifica BLAKE3 su ogni immagine) |
| `run-vm-packcorpus-test.sh`: corpus sintetico `rappresentativo` (3376 file, 98,4 MB) | 3056 archiviati (i 320 saltati sono tutti file inline <= 1021 byte, EINVAL); contenuto identico a freddo e dopo rimontaggio; `hyperfs-export` dall'immagine ricostruisce il corpus byte per byte; fsck pulito (anche in VM da 256 MB e sul kernel di debug) |
| Regressione: scrittura, stress, posix (fsx e confronto con tmpfs), corruzione, ctl, daemon, crash, F2 sola lettura | PASS |

Pressione di memoria: la prova PACKED in VM da 128 MB ha rivelato un difetto **preesistente** (non legato a PACKED): senza `migrate_folio` nelle `address_space_operations`, `kcompactd` usa il ripiego e il kernel 6.18 emette un
WARNING. Corretto con `filemap_migrate_folio`.

## Spazio reale contro le stime di F6 (corpus `rappresentativo`)

| | MB |
|---|---:|
| Byte logici | 98,4 |
| Occupato da HyperFS senza archiviazione | 105,5 |
| Stima F6, prova B (payload + metadati ipotizzati) | 18,3 |
| **Occupato davvero dopo l'archiviazione** (blocchi usati x 4096, tutto compreso: 3376 inode, directory, 320 file inline non archiviati, indici dei chunk, segmenti) | **21,6** |
| di cui byte memorizzati dei chunk (9144 chunk distinti) | 17,2 |

La stima F6 era ottimista del 15 % circa: mancavano i 4,4 MB di metadati reali (chunk, riferimenti, inode, tratti di segmento chiusi a ogni commit) e i file inline. Tempo di archiviazione: 10-11 s per 98 MB (processo `hyperfs-ctl` per file, VM a 2 vCPU); lettura a freddo di tutti i file: 1 s.

## Limiti dichiarati (non risolti)

- **Nessun compattamento dei segmenti.** Un chunk morto libera spazio solo quando muore l'intero segmento (fino a 64 KiB): dopo molte cancellazioni il volume si frammenta. Servono un contatore di byte vivi e una compattazione in background.
- **Servono run contigue** (fino a 16 blocchi) per i chunk nuovi: su un volume molto frammentato PACK puo' dare ENOSPC anche con spazio libero.
- **Dizionari zstd non persistiti** (`dict_id` riservato): l'archiviazione usa zstd senza dizionario. Il guadagno misurato in F6 (D: -20 %) non e' ancora realizzato sul volume.
- Limiti: file da 1 byte a 16 MiB, 16384 chunk per file, niente file inline; chunk <= 64 KiB; la decompressione e' serializzata da un mutex per volume; ogni lettura di pagina decomprime il chunk (una cache degli ultimi chunk nel kernel non c'e').
- Conflitto sull'id a 64 bit (impronta diversa): rifiutato con EEXIST, quindi quel file non si puo' archiviare (probabilita' ~2^-64 per coppia).
- **Deduplicazione globale**: nessun confine fra utenti, caselle o domini (criterio ancora aperto).
- `fsync` di un file PACKED forza il commit (come per ogni file): il segmento aperto viene chiuso e puo' lasciare fino a un blocco inutilizzato.
- Volume montato in sola lettura: i contatori di `INFO` sono zero.
- Il formato PACKED e' v0: nessuna migrazione prevista, il bit di feature impedisce l'uso con moduli senza supporto.

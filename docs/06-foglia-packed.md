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

- `HYPERFS_IOC_PACK` (ino, expect_gen, chunk, dati): errori ESTALE, EBUSY (file aperto), EINVAL (inline, vuoto, non PLAIN, campata fuori limite), EILSEQ (contenuto diverso), EEXIST (stesso id con impronta diversa), ENOSPC.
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

- ~~Nessun compattamento dei segmenti~~: risolto in F9 (vedi sotto). Resta da automatizzarlo nel demone.
- **Servono run contigue** (fino a 16 blocchi) per i chunk nuovi: su un volume molto frammentato PACK puo' dare ENOSPC anche con spazio libero.
- ~~Dizionari zstd non persistiti~~: risolto in F8 (vedi sotto).
- Limiti: nessun limite alla dimensione del file (vedi F16); niente file inline; chunk <= 64 KiB; la decompressione e' serializzata da un mutex per volume; ogni lettura di pagina decomprime il chunk (una cache degli ultimi chunk nel kernel non c'e').
- Conflitto sull'id a 64 bit (impronta diversa): rifiutato con EEXIST, quindi quel file non si puo' archiviare (probabilita' ~2^-64 per coppia).
- **Deduplicazione globale**: nessun confine fra utenti, caselle o domini (criterio ancora aperto).
- `fsync` di un file PACKED forza il commit (come per ogni file): il segmento aperto viene chiuso e puo' lasciare fino a un blocco inutilizzato.
- Volume montato in sola lettura: i contatori di `INFO` (anche dei dizionari) sono zero.
- `nbytes`/`st_blocks` di un file PACKED e' informativo: fotografa lo spazio memorizzato all'archiviazione e non segue la ricompressione dei chunk condivisi; `fsck` ne controlla solo la plausibilita'.
- Il formato PACKED e' v0: nessuna migrazione prevista, il bit di feature impedisce l'uso con moduli senza supporto.

# F8: dizionari zstd persistiti (20/12/2026)

## Formato
- Elemento `DICT` `(HFS_CHUNK_OBJ, 9, dict_id)`, `dict_id` 1..65535, **immutabile**: un id non cambia mai contenuto. Dati (64 byte): dimensione, crc32c, `refs` (chunk che lo usano), DictID zstd, data di creazione, posizione (run contigua di blocchi fuori dall'albero), etichetta di 24 byte.
- Solo dizionari **formattati** (magic ZDICT) fino a 32 KiB. Il kernel li carica in cache con `zstd_create_ddict_byreference` alla prima lettura di un chunk che li usa; dimensione e crc32c sono verificati al caricamento.
- `hfs_chunk_item.dict_id` e' ora usato (0 = nessuno). Il contatore `refs` del dizionario e' mantenuto nella stessa transazione che crea/elimina i chunk; un dizionario con `refs > 0` non si elimina (EBUSY). `fsck` ricalcola i contatori dai chunk, controlla crc32c, magic, DictID e blocchi.

## Interfaccia (CAP_SYS_ADMIN)
`DICT_ADD` (idempotente: stessi byte -> stesso id), `DICT_LIST`, `DICT_READ`, `DICT_DEL`, `CHUNK_LIST` (iterazione per id), `CHUNK_READ` (contenuto decompresso verificato), `CHUNK_RECOMP`.
`CHUNK_RECOMP` cambia solo la rappresentazione di un chunk: il kernel decomprime i byte ricevuti con il dizionario indicato e li confronta con il contenuto attuale (EILSEQ se diverso), poi in una transazione scrive i nuovi byte in un segmento, sposta i riferimenti dei dizionari e aggiorna chunk e segmenti. Nessun file e nessun inode cambia: **e' questa la migrazione verificata** (nessuno stato intermedio visibile a chi legge, nessun merge).
Il kernel non decide quando creare, usare o eliminare dizionari: e' politica dell'orchestratore.

## Strumenti
- `hyperfs-ctl <mnt> dict-train <etichetta> <file...>` (campioni a misura di chunk con FastCDC), `dict-add`, `dict-list`, `dict-get`, `dict-del`, `recompress [--dict id|0] [--max n] [--min-gain %] [--force]`, `pack [--no-dict]`.
- `hyperfs-dictstat <immagine|punto-di-montaggio> [--sample N] [--suggest] [--json]`: sull'immagine legge il volume senza il modulo; su un volume montato usa gli ioctl. Per ogni dizionario: dimensione, DictID, eta', chunk, riferimenti (con il contatore del volume), byte memorizzati contro decompressi, **risparmio misurato** ricomprimendo senza dizionario un campione dei suoi chunk, avviso per dizionari inutilizzati o con guadagno < 3 %, risparmio netto al netto della dimensione dei dizionari. Con `--suggest` addestra un dizionario di prova sui chunk senza dizionario e ne valuta il guadagno su campioni **non usati per l'addestramento**.
- `hyperfsd` carica i dizionari del volume e li usa in archiviazione: per ogni chunk sceglie il dizionario che comprime meglio (serve almeno il 3 % in piu' rispetto a zstd semplice); si ricarica se l'elenco cambia. Il demone non crea ancora dizionari da solo (usare `dict-train`): decisione di politica da prendere con i dati reali.

## Verifiche (VM, kernel dist e kernel di debug con KASAN/lockdep)
`run-vm-dict-test.sh` sul corpus `rappresentativo` (3376 file): meta' dei file archiviata senza dizionario, addestramento su 1/7 di quella meta', seconda meta' archiviata con il dizionario, eliminazione di un dizionario in uso rifiutata, ricompressione con contenuto falso rifiutata (EILSEQ), `recompress` dei chunk gia' presenti, `hyperfs-dictstat` a caldo e a volume smontato, contenuto identico dopo ogni passo e dopo il rimontaggio, ritorno a zstd semplice di tutti i chunk, eliminazione del dizionario, nuovo dizionario; `fsck` pulito. Dopo, sull'immagine: un byte alterato nel dizionario viene trovato da `fsck` e da `hyperfs-dictstat`.
Crash: la prova con scritture riordinate (63 punti) include creazione del dizionario, archiviazioni con dizionario, `recompress` a blocchi, ritorno a zstd semplice ed eliminazione: tutti i punti consistenti (fsck con BLAKE3 di ogni chunk).

| corpus `rappresentativo` (9144 chunk distinti, 35,6 MB decompressi) | byte memorizzati dei chunk |
|---|---:|
| zstd livello 3 senza dizionario (F7) | 17,19 MB |
| con un dizionario da 32 KiB addestrato su 1/14 dei file e ricompressione di tutti i chunk | **14,5 MB (-15,6 %)** |

Il dizionario e' stato addestrato sul corpus stesso (sintetico): il -20 % di F6 era misurato su campioni di valutazione separati e qui si ottiene -18 % sui chunk campionati del dizionario, ma il guadagno **su posta reale non e' misurato**. `--suggest` dopo la ricompressione dice onestamente che un secondo dizionario sui chunk rimasti darebbe solo +3,8 % (non conviene).

## Limiti nuovi
- Un solo dizionario per chunk e nessuna gerarchia: l'assegnazione ai gruppi dell'ipergrafo e' ancora manuale (`dict-train` sui file di un gruppo).
- La ricompressione lascia byte morti nei segmenti: si recuperano con `hyperfs-ctl compact` (F9).
- Il kernel non e' provato in VM con un dizionario corrotto (solo `fsck`/`dictstat` offline): il percorso di lettura verifica il crc32c e risponde EIO, ma non l'ho esercitato.
- Id dizionari a 16 bit; `dict-del` non e' atomico rispetto a un `pack` concorrente che sceglie quel dizionario (il pack fallisce con ENOENT).
- ~~Politica "tutto PACKED tranne database e incomprimibili" non applicata~~: applicata in F10.

# F9: compattamento dei segmenti (20/12/2026)

I file puntano ai chunk per **id** e non per posizione; i chunk puntano al segmento. Spostare i byte di un chunk tocca quindi solo il secondo livello (elemento CHUNK e contatori dei segmenti): nessun file, inode o elemento PACKED cambia.

- **Meccanismo (kernel):** `HYPERFS_IOC_SEG_LIST` (segmenti con blocchi, chunk vivi, byte usati) e `HYPERFS_IOC_CHUNK_MOVE` (fino a 1024 id per chiamata). Per ogni chunk il kernel legge i byte memorizzati verificando il crc32c (se e' errato il chunk e' **saltato**, non toccato), li accoda al segmento aperto, aggiorna l'elemento CHUNK e i contatori dei due segmenti; un segmento senza chunk vivi si libera (blocchi disponibili dopo il commit, come ogni altra liberazione: copy-on-write). Un chunk gia' nel segmento aperto della transazione o senza posto/spazio e' saltato; il resto del gruppo prosegue.
- **Politica (user space):** `hyperfs-ctl <mnt> compact [--min-dead %] [--max-seg n] [--dry-run]`: fa il commit, calcola per segmento i byte vivi (somma dei `comp_len`), seleziona i segmenti con spazio morto >= soglia (25 % predefinito) in ordine di spazio morto, sposta i loro chunk a gruppi di 256, fa `syncfs` ogni 16 segmenti per riavere spazio, ripete fino a 4 passate sui chunk saltati.
- **Costo:** richiede spazio libero per i nuovi segmenti prima di liberare i vecchi; non viene eseguito senza riserva (`HFS_RESERVE_BLOCKS`).

## Misure (corpus `rappresentativo`, VM)
Archiviati tutti i 3376 file, cancellati 2 su 3: spazio dei segmenti 15,6 MB di cui **41,0 % morto** (239 segmenti); dopo `compact`: 149 segmenti, **3,8 % morto**; blocchi usati 4756 -> 3285 (-1471, 2177 chunk e 3,2 MB spostati); un secondo `compact` non trova nulla da fare; contenuto dei file superstiti identico a freddo, dopo rimontaggio e dopo modifica e riarchiviazione; `fsck` pulito. Stesso esito sul kernel di debug (KASAN/lockdep). Crash con riordino (63 punti) con `compact` e cancellazioni nel carico: tutti consistenti.

## Limiti
- Il demone lo lancia a fine periodo (F10), ma soglia e numero di segmenti per periodo sono valori di partenza non tarati.
- Sposta chunk interi; non riordina i chunk di un file per contiguita' (ordine fisico = ordine di arrivo): il compattamento e' la sede naturale del posizionamento per localita' di lettura, ma oggi non lo fa.
- Durante `compact` il modulo tiene il lock dell'albero per ogni gruppo di 256 chunk: latenza visibile per altre scritture (non misurata).

# F10: politica "tutto PACKED tranne database e incomprimibili" nel demone (20/12/2026)

Il tipo di file non decide piu' da solo: la fase PLAIN iniziale (inattivita' per `--idle-periods` periodi) serve a osservare l'uso, poi si archivia tutto cio' che non e' escluso.

**Non si archivia:**
- **Database** (`Kind::Sqlite`): intestazione SQLite, file ausiliari (`-wal`, `-shm`, `-journal`) ed estensioni `.db .sqlite .sqlite3 .mdb .lmdb .ldb .ibd .myd .myi .frm .dbf .kch .rdb .aof`.
- **Contenuti gia' compressi** (`Kind::Compressed`): per intestazione (JPEG, PNG, GIF, ZIP/OOXML, gzip, xz, bzip2, zstd, 7z, RAR, Ogg, MP3, Matroska, MP4/MOV, MPEG, FLAC, WebP) **e per campionamento**: quattro campioni da 16 KiB compressi a livello 1; se il risultato e' >= 95 % del campione il file resta com'e'. Il verdetto resta valido finche' il file non cambia dimensione.
- **File attivi** (`Kind::Hot`): un file ripristinato `--hot-restores` volte (2 predefinito) e' trattato come un database per comportamento e non viene piu' archiviato. Questo e' il modo in cui il comportamento, non il nome, esclude cio' che si usa troppo spesso.
- File sotto `min_size` (1024 byte; il kernel tiene comunque inline quelli fino a 1021).

**Si archivia, e prima non succedeva:** gli **eseguibili** (ELF). Un programma lanciato spesso (`--min-launches`) viene riportato PLAIN dal demone prima della ridisposizione per l'ordine di lancio.

**Compattamento nel demone:** `--compact off|sim|apply` (predefinito sim = solo misura), `--compact-min-dead %` (25), `--compact-max-seg N` (64 per periodo). Gira a fine periodo con la stessa cortesia (nice/SCHED_IDLE/ioprio idle, sospensione sotto carico) delle altre operazioni.

## Verifiche
- Prove unitarie: eseguibili archiviati, database/compressi/attivi/piccoli mai, ripristini ripetuti rendono il file attivo, classificazione per intestazione ed estensione.
- VM (dist; debug per daemon-pack): `hyperfsd` archivia 15 messaggi e l'eseguibile di 2,4 MB (1,12 MB memorizzati), lascia com'e' un file JPEG, un file casuale (rilevato dal campione, nessuna intestazione) e un `.ldb`; dopo aver cancellato 15 messaggi il demone compatta (`COMPATTATO: 32 chunk spostati`); tutti i contenuti identici e dopo il rimontaggio.

## Limiti
- Un file incomprimibile identico a un altro (stessa copia) non viene deduplicato: il campione lo scarta prima. Si perde la dedup di allegati gia' compressi presenti in copie.
- Le soglie (95 %, 2 ripristini, 25 % di spazio morto, 64 segmenti per periodo) sono valori ragionevoli non tarati su dati reali.
- L'esclusione per estensione puo' sbagliare nome (`.db` che non e' un database); l'errore costa solo un file non archiviato.
- L'ordinamento per localita' di lettura dei chunk non e' implementato.

## Aree di lancio e file PACKED (prova in VM, 21/12/2026)
`run-vm-daemon-launch-test.sh`: `prog` (ELF di 2,4 MB) e `data` (1,6 MB, 400 pagine lette in ordine sparso) archiviati in PACKED, poi `hyperfsd --archive apply --restore apply --launch apply` con il programma lanciato 5 volte. Esito (dist e debug): il demone riconosce il lancio ripetuto, **riporta PLAIN** i due file (`RIPRISTINATO ... programma lanciato spesso`), li **ridispone** (587 e 178 pagine in ordine di lancio, contenuto verificato dal kernel, ordine fisico verificato con FIBMAP), i contenuti restano identici a freddo, `fsck` pulito.

**Difetto trovato dalla prova:** senza altro, dopo qualche periodo di inattivita' il demone **riarchiviava** il programma e la disposizione fisica andava persa (in un file PACKED l'ordine dei chunk segue il file, non i lanci). Correzione di politica: un file per cui il demone ha applicato un ordine di lancio diventa `Kind::Hot` e non si archivia piu'. Conseguenza dichiarata: **i programmi lanciati spesso (>= `--min-launches`) restano non compressi**; quelli lanciati poco si comprimono. Un ordine dei chunk per lancio dentro i segmenti consentirebbe di comprimerli comunque: non implementato.
Nella prima esecuzione la ridisposizione di `prog` e' fallita una volta con EBUSY (programma in esecuzione in quel momento) e si e' risolta al giro successivo; la seconda esecuzione e' riuscita al primo tentativo: la ritentativa funziona ma il caso non e' garantito a ogni giro.


## Parametri del modulo e del demone (F11)

Pensati per il caso client: la compressione non deve partire dopo secondi ma dopo ore di inattivita'.

Parametri del modulo, modificabili a caldo in `/sys/module/hyperfs/parameters/`:

| parametro | predefinito | significato |
|---|---|---|
| `cache_kb` | 4096 | tetto alla memoria della cache dei dizionari di decompressione (0 = illimitato). Oltre il tetto si espellono i meno usati (LRU), mai quelli in uso; se tutto e' in uso il tetto si sfora per un momento. Ogni dizionario costa i suoi byte + circa 32 KiB di tabelle zstd (stima). |
| `max_dict_bytes` | 32768 | dimensione massima di un dizionario nuovo; `DICT_ADD` oltre il tetto risponde `EFBIG`. I dizionari gia' presenti restano validi. Il formato resta a 32 KiB. |
| `numa_replicas` | 0 | 0 = nessuna affinita'; N = fino a N copie di ogni dizionario, ciascuna allocata sul nodo NUMA della CPU che la legge per prima; le altre CPU usano la copia piu' vicina disponibile. |

`hyperfs-ctl info` mostra memoria usata dalla cache, dizionari caricati ed espulsi.

Demone: `--idle-hours H` (inattivita' in ore, calcolata sulla durata del periodo: sostituisce `--idle-periods`), `--max-mem MiB` (tetto alla memoria residente: un file si archivia solo se memoria attuale + 3 volte la sua dimensione sta nel tetto, altrimenti si rimanda), `--numa off|auto|NODO` (fissa i thread alle CPU del nodo e preferisce la sua memoria; `auto` usa il nodo del dispositivo di blocchi, o il nodo 0 se il sistema ne ha uno solo). All'avvio il demone registra i parametri in uso, leggendo anche quelli del modulo.

Partizionamento: `hyperfs-ctl dict-train <etichetta> [--size B] [--partitions N] <file...>` divide i campioni in N gruppi (per genere di file: estensione o ELF; si fondono i piu' piccoli o si divide il piu' pesante) e addestra un dizionario per gruppo, ciascuno entro `min(--size, max_dict_bytes)`. E' un'euristica a basso costo: il partizionamento con ipergrafo (Mt-KaHyPar) non e' ancora collegato all'addestramento, e il demone non addestra ancora dizionari da solo.

Prova (`tools/vm/run-vm-params-test.sh`, VM con 2 nodi NUMA emulati): dist e kernel di debug PASS, fsck pulito. Con tetto di 100 KiB e 4 dizionari la cache resta a 96 KiB, ma **si smaglia**: 4825 caricamenti e 4823 espulsioni nella lettura a freddo (ogni lettura rilegge un dizionario dal disco). Il tetto va quindi tenuto almeno a (dizionari in uso insieme) x (dimensione + 32 KiB). Con repliche=2 e letture da due CPU i caricamenti raddoppiano (4 -> 8) e la memoria pure; con repliche=1 restano 4. Non provato: il vantaggio di velocita' delle repliche (il server di prova ha un solo nodo e la VM emula i nodi su memoria uguale), ne' un tetto di memoria per i buffer dei chunk (transitori) e per lo spazio di lavoro zstd (uno solo per volume).


## Addestramento automatico dei dizionari (F12)

Con `--dict-train apply` (predefinito `sim`: calcola e registra senza creare nulla; `off` lo spegne) il demone addestra i dizionari da solo, **prima** di archiviare i file che stanno per diventare inattivi:

1. Candidati: i file che al periodo in corso raggiungono l'inattivita' richiesta (tipi archiviabili, da `--min-size` in su, senza massimo). Servono almeno `--dict-min-kb` (predefinito 1024 KiB).
2. Partizioni: i candidati si dividono in `--dict-partitions` gruppi (predefinito 4) con lo stesso partizionatore euristico di `dict-train --partitions`, entro lo spazio libero per i dizionari.
3. Un dizionario per gruppo, di `max_dict_bytes` byte al massimo, addestrato su campioni a misura di chunk. Un file ogni cinque non si usa per addestrare ma per **verificare**: il dizionario si tiene solo se su quei file comprime almeno `--dict-min-gain` (predefinito 3%) meglio di zstd semplice. Gruppi con meno di 6 file o 128 KiB si saltano; il motivo e' nel log.
4. Quanti dizionari: al massimo `--dict-max` (16) e comunque quanti ne stanno nella cache del kernel (`cache_kb` / (dimensione + 32 KiB)), cosi' non si ricade nel caso che ricarica un dizionario a ogni lettura. Si riaddestra solo dopo `--dict-retrain-mb` (256) MiB archiviati dall'ultimo giro e se c'e' ancora posto.
5. Il lavoro di lettura ha un tetto di 64 MiB (un quarto di `--max-mem`, se dato) ed e' fatto con la stessa cortesia delle altre operazioni.

I dizionari sono immutabili e il kernel li verifica come sempre; quelli inutili non si cancellano da soli (`hyperfs-dictstat` li segnala, `dict-del` li toglie).

Prova (`tools/vm/run-vm-daemon-train-test.sh`, corpus sintetico, volume senza dizionari, `--idle-periods 2`): il demone crea 4 dizionari da 32 KiB (guadagno 7-13% sui file di verifica, esclusi dall'addestramento; `dictstat` misura 17-31% sui soli chunk che usano il dizionario), archivia 3056 file con quei dizionari: byte memorizzati 15,0 MB contro 17,2 MB senza dizionari (-12,7%), `dictstat` stima un risparmio netto di 1,9 MiB, contenuto identico, `fsck` pulito. Il corpus e' sintetico e i dizionari sono stati addestrati sul suo stesso contenuto: il guadagno su posta reale non e' misurato. Il kernel non e' cambiato rispetto a F11. Test unitari su partizioni e addestramento (dati casuali: nessun dizionario).


## Pool di spazi di lavoro zstd (F13)

Le letture PACKED girano con `tree_lock` condiviso, ma lo spazio di lavoro zstd era uno solo per volume dietro un mutex (`zlock`): tutte le decompressioni dello stesso volume si mettevano in fila. Ora c'e' un pool: gli spazi si allocano man mano, solo quando serve una decompressione in piu', fino al tetto `zstd_workers` (parametro del modulo, letto al primo uso, 0 = una per CPU online, massimo 64); chi non ne trova uno libero aspetta. Con `numa_replicas` > 0 si preferisce lo spazio allocato sul nodo della CPU che decomprime. `hyperfs-ctl info` mostra spazi allocati, tetto e attese.

Prova (`tools/vm/run-vm-zpool-test.sh`, VM con 4 vCPU su 4 core del server di prova, 3056 file PACKED, 4 lettori su 4 CPU a freddo): con 1 spazio 510 ms e 17020 attese, con 4 spazi 290 ms e nessuna attesa (circa 1,8x; sul kernel di debug 1170 -> 880 ms). Una sola misura per configurazione, su dati sintetici e dischi in cache dell'host: indica la direzione, non e' un benchmark. Contenuto identico, `fsck` pulito, nessun avviso KASAN/lockdep; ripassano packed, stress, posix, daemon-pack, params.

Restano serializzati: la cache dei dizionari (`dlock`, tenuto per poco sul percorso di successo, ma per tutta la lettura da disco quando il dizionario manca) e la scrittura/verifica sotto `tree_lock` esclusivo. Non provato oltre 4 CPU: il collo di bottiglia con molti thread potrebbe spostarsi altrove.


## NUMA fuori dai default e cache dei chunk decompressi (F14)

**NUMA.** Resta un solo interruttore, il parametro del modulo `numa_replicas`, **spento di default** (0). Vale per le copie dei dizionari e per gli spazi di lavoro zstd, ed e' senza effetto (nessun costo) quando il sistema ha un solo nodo (`nr_node_ids == 1`). Il demone ha `--numa off` di default.

**Cache dei chunk decompressi.** Parametro `chunk_cache_kb` (predefinito 4096 KiB, 0 = disattivata, modificabile a caldo). Cache LRU per id di chunk (l'id e' l'hash del contenuto, quindi immutabile), usata solo dal percorso di lettura: archiviazione, ricompressione e spostamento verificano sempre dal disco. Serve alle letture casuali (senza cache ogni pagina richiesta decomprime di nuovo l'intero chunk) e ai chunk condivisi fra file. `hyperfs-ctl info` mostra decompressioni totali, memoria, successi, mancati, espulsi.

Prova (`tools/vm/run-vm-ccache-test.sh`, 3056 file PACKED, due passate di letture casuali a 4 KiB con la page cache svuotata fra le passate): cache spenta 78299 decompressioni; cache da 64 KiB 65565 (quasi inutile, e un po' piu' lenta: 1270 ms contro 1190 ms per la prima passata, perche' si espelle quasi a ogni inserimento); cache da 64 MiB 9090 (una per chunk), prima passata 830 ms contro 1190, seconda 380 ms contro 1170. Kernel dist e debug PASS, `fsck` pulito, regressioni packed/posix/stress/daemon-pack/zpool/params PASS.

Attenzione a come si legge il risultato: la seconda passata e' veloce perche' la cache dei chunk tiene cio' che la page cache aveva scartato, cioe' **la stessa memoria e' usata due volte**. Il guadagno vero e' sulle letture casuali dentro un chunk e sui chunk condivisi; per letture sequenziali una sola volta la cache e' un costo (copia in piu' e memoria) senza beneficio. Il valore predefinito di 4 MiB e' prudente e non e' tarato su carichi reali; un tetto troppo piccolo rispetto all'insieme di lavoro peggiora, non migliora.


## Prenotazione dello spazio per le pagine sporche (F15)

**Il difetto.** `write()` bufferizzato controllava solo che ci fossero 128 blocchi liberi, ma ogni pagina sporca ha bisogno di un blocco nuovo al writeback (e una riscrittura in posto ne consuma uno in piu' fino al commit, perche' e' COW). Con piu' pagine sporche che spazio libero la scrittura riusciva, i dati restavano solo in memoria e il writeback falliva con ENOSPC: `sync` in errore, pagine ririsporcate all'infinito, dati persi allo spegnimento. Contro il modulo precedente la prova accetta 48 MB su un volume di 24 MiB senza alcun errore.

**La correzione.**
- Un contatore per volume dei blocchi prenotati (`resv_blocks`). `write_begin` e `page_mkwrite` prenotano un blocco per ogni pagina che sta per diventare sporca: se non c'e' spazio (liberi < prenotati + riserva dei metadati) `write()` risponde subito `ENOSPC` e un accesso via mmap riceve `SIGBUS`, invece di accettare dati che non si potranno scrivere. Prima di rifiutare si tenta un commit, che libera i blocchi in attesa della transazione corrente.
- La prenotazione e' un flag sulla pagina (`PG_checked`): una pagina gia' sporca non si prenota due volte. Si rilascia quando il writeback alloca davvero il blocco, quando la pagina viene scartata (`invalidate_folio`: truncate, unlink, evict) o liberata da pulita (`release_folio`), quando `write_end` non ha copiato nulla.
- Il writeback di una pagina prenotata puo' usare la riserva (`hfs_begin_wb`); tutte le altre allocazioni (metadati, `pack`, ricompressione, spostamento, `swap_extents`) e `statfs` vedono solo lo spazio non prenotato (`hfs_avail_blocks`).
- Accorciare un file (azzeramento della coda dell'ultima pagina) prenota in modo forzato: non deve fallire per un volume pieno.
- L'aggiornamento di un inode esistente (`write_inode`) ora usa `hfs_begin_meta`, con soglia 24 blocchi invece di 128: prima `msync`/`fsync` su un volume pieno rispondevano ENOSPC anche senza nulla da scrivere.
- `hyperfs-ctl info` mostra blocchi prenotati e scritture rifiutate.

**Prova** (`tools/vm/run-vm-fullvol-test.sh`, volume di 24 MiB): (1) `dd` di 48 MB riceve ENOSPC dopo 24,6 MB, `sync` riesce, il file e' identico al prefisso scritto e non restano prenotazioni; (2) riscrittura in posto a volume pieno: ENOSPC pulito; (3) pagine sporche eliminate con `rm` o troncate liberano la prenotazione (640 -> 0); (4) quattro scrittori concorrenti: tutto cio' che e' stato accettato e' identico; (5) mmap su volume quasi pieno: 1205 pagine accettate, 6987 SIGBUS, `msync` riesce e dopo il rimontaggio le 1205 pagine accettate ci sono; (6) dopo aver liberato si scrive di nuovo. Kernel dist e di debug (KASAN/lockdep) PASS, `fsck` pulito; regressioni write, stress, posix, corrupt, ctl, packed, daemon-pack PASS. La prova ha trovato nel corso del lavoro due errori miei (prenotazioni non rilasciate da unlink, e un `WARNING` di `try_to_free_buffers` su pagine senza buffer), corretti.

**Limiti.** La prenotazione copre i blocchi di dati, non i blocchi dei metadati: il margine per quelli resta la riserva fissa di 128 blocchi. Una transazione che spezza molti nodi dell'albero a volume quasi pieno potrebbe ancora fallire con ENOSPC al writeback; non e' stata provata con un carico di metadati pesante (molti file piccoli) a volume pieno. Il contatore e' per volume e non per utente: nessuna quota. Il test usa una sola dimensione di volume (24 MiB, 4 KiB di blocco), senza dischi lenti: l'effetto del commit "di salvataggio" sulla latenza di `write()` non e' misurato.

## F16 — nessun limite di dimensione (archiviazione a campate)

Il vecchio tetto (16 MiB, 16384 chunk per file) e' tolto. Il limite per CHIAMATA resta (64 MiB e 262144 chunk: memoria e tempo sotto lock), ma un file di qualsiasi dimensione si archivia in piu' chiamate (campate).

- `HYPERFS_IOC_PACK` ha `offset` e i flag `HFS_PACK_PART` (campata non finale) e `HFS_PACK_ABORT` (scarta lo stato intermedio). Offset 0 senza PART = chiamata unica (percorso precedente).
- Campata non finale: il kernel verifica ogni chunk contro i byte del file come prima, memorizza chunk e riferimenti in elementi `STAGE` (tipo 10, stessa forma degli estensioni PACKED) e imposta il flag `HFS_INO_PACKSTAGE` sull'inode. Il file resta PLAIN e leggibile: la lettura non cambia.
- Campata finale (deve partire dove finisce lo stage e arrivare alla fine del file): in UNA transazione si tolgono estensioni PLAIN e checksum, gli elementi STAGE diventano FILE_EXTENT, la foglia diventa PACKED. Un crash lascia o il file PLAIN con stage (fsck lo accetta) o il file PACKED.
- Qualsiasi scrittura, troncamento, scrittura mmap, cancellazione o rimozione dell'inode scarta lo stage (chunk liberati); una campata successiva da' ESTALE. Ripartire da offset 0 scarta lo stage precedente. Lock: inode_lock, poi `pack_lock`.
- fsck: elementi STAGE contigui da 0, entro la dimensione, flag dell'inode esatto, solo in file PLAIN, riferimenti contati.
- User space: `pack_file()` (packer.hpp) legge una campata alla volta (predefinito 16 MiB, `--pack-span-mb`, ridotta dal tetto `--max-mem`); i confini dei chunk sono forzati ai bordi delle campate (piccola perdita di dedup); l'incomprimibilita' si stima su un campione, non sul file intero. `ctl pack-stage`/`pack-abort` per le prove.
- Limiti noti: ripristino (unpack) ed eviction di un file enorme restano in una sola transazione, con lock tenuto per un tempo proporzionale alla dimensione e circa 12 byte di memoria per blocco; durante lo stage lo spazio dei chunk e' occupato oltre al file PLAIN (serve spazio per ~ la dimensione compressa).
- Prove: `run-vm-bigpack-test.sh` (98 MB, 12 campate, stato intermedio, abort, scarto per scrittura/troncamento/cancellazione, rimontaggio, fsck; dist e kernel di debug PASS), `run-vm-daemon-big-test.sh` (il demone archivia 45 MB a 11 campate e lo ripristina).

## F17 — ottimizzazioni per HDD e SSD

Misurato prima di toccare: nella VM la lettura sequenziale PLAIN (167 richieste per 98 MB) e la scrittura sequenziale (86 richieste per 48 MB) erano GIA' fuse dal block layer; il vero spreco era la lettura PACKED: 4601 richieste per 17 MB memorizzati (un chunk alla volta, un blocco alla volta).

- **Tipo di supporto**: al montaggio il modulo decide HDD/SSD (`bdev_nonrot`); il parametro `media` (0 automatico, 1 HDD, 2 SSD) lo forza. Una VM virtio si dichiara rotante.
- **Lettura PACKED**: ogni chunk letto in anticipo con una richiesta unica sotto plug, piu' la coda del segmento (32 blocchi = 128 KiB su HDD, 8 su SSD): 4601 -> 785 richieste (HDD) / 1056 (SSD). Lo stesso per i dizionari.
- **HDD**: finestra di readahead portata a 1 MiB per i file letti in sequenza (PLAIN e PACKED); plug attorno a readahead e writeback.
- **Scrittura**: i bio di writeback usano `wbc_to_write_flags` (prima sempre REQ_SYNC): la scrittura di sfondo non compete piu' con le letture; plug in `writepages`.
- **SSD, discard**: parametro `discard` (0 predefinito dal 30/12/2026, vedi docs/17; con 1, solo SSD con discard): dopo ogni commit riuscito (superblocco durevole, vecchi nodi non piu' raggiungibili) i blocchi liberati nel commit vengono scartati, sotto il tree_lock e finche' risultano ancora usati, quindi non possono essere riassegnati; run piu' corte della granularita' del supporto escluse. Errore EOPNOTSUPP spegne il discard.
- **FITRIM**: `fstrim` / `hyperfs-ctl <mnt> trim` scarta tutto lo spazio libero a blocchi da 16 MiB (il lock non resta tenuto a lungo); utile anche con `discard=0` o dopo un crash.
- `ctl info` mostra media, run e blocchi scartati, errori, blocchi di fstrim.
- Prova: `run-vm-media-test.sh` (MODARGS="media=1|2"): dopo `rm` di 48 MB 7 run / 12340 blocchi scartati, fstrim 96256 blocchi; l'immagine sull'host scende da 114 MB a 18 MB occupati; fsck pulito. Crash test (dm-log-writes, 52 punti) con `media=2` consistente.
- Non verificato: tempi su HDD e SSD reali (la VM legge da cache dell'host: i tempi non dicono nulla, contano il numero di richieste); se `dm-log-writes` inoltri i discard al replay; effetto del discard sulla latenza di commit su SSD reali (e' sincrono nel commit); allocazione per localita' (HDD) resta next-fit.

## F18 — riordino fisico per località

Scopo: i file che si leggono insieme (una cassetta di posta, un gruppo dell'ipergrafo) devono stare uno dopo l'altro sul disco, per ridurre i seek su HDD e le richieste su SSD. Il kernel resta meccanismo, la politica sta in user space.

- **Kernel**: `HYPERFS_IOC_FILE_CHUNKS` (chunk di un file PACKED in ordine di file, con `seg_start`/`seg_off`); `CHUNK_MOVE` (gia' esistente) copia i chunk, verificati, nel segmento aperto nell'ordine ricevuto. Nessun cambiamento di formato. Metrica in `info`: letture di chunk, salti (un chunk che non segue entro 32 blocchi l'ultimo letto) e distanza totale in blocchi.
- **Politica** (`user/daemon/relayout.hpp`): per ogni gruppo (file in ordine di lettura) si prende la sequenza dei chunk; se almeno `--relayout-min-jump` % (10) dei passaggi fra chunk consecutivi e' un salto (non in avanti entro 128 KiB) e il gruppo ha almeno 8 chunk, tutti i suoi chunk si spostano in ordine, con sync ogni 2048 chunk per liberare i vecchi segmenti. I chunk condivisi (dedup) restano al PRIMO gruppo della passata che li sistema: spostarli per un gruppo successivo rovinerebbe quelli gia' ordinati (misurato: senza questa regola la prima cassetta risaliva da 0,4% a 7,6% di salti).
- **hyperfsd** `--relayout off|sim|apply` (predefinito off) e `--relayout-min-jump`: gruppo = partizione dell'ipergrafo per la posta (con `--groups` attivo), altrimenti la cartella, file in ordine di percorso; rivalutato solo quando cambia l'insieme dei file archiviati. **ctl**: `layout <file>...` (misura) e `relayout [--dry-run] [--min-jump P] <file>... [-- <file>...]` (gruppi separati da `--`).
- **Misure (VM, corpus sintetico, 6 cassette di ~250 mail, archiviate in ordine casuale, lettura a freddo di ogni cassetta)**: salti 2047 -> 465 (-77%), distanza totale percorsa 4,13 M -> 1,14 M blocchi (-72%); salti fra chunk consecutivi per gruppo 20-25% -> 0,1-0,4% subito dopo il riordino. Nel demone con i gruppi di Mt-KaHyPar: 47 gruppi, salti 2915 -> 192. Contenuto identico, fsck pulito; kernel dist e debug.
- **Limiti**: le richieste di I/O NON calano (dominate dai nodi dell'albero e dagli inode, che il riordino non tocca: 3713 -> 3944); i chunk condivisi fra gruppi non possono stare vicini a entrambi (le cassette sistemate dopo restano piu' lontane: 5k blocchi di distanza per la prima, 378k per l'ultima); i nodi del B-tree, gli inode e i file PLAIN non vengono riordinati; il riordino copia i dati (scrittura = byte memorizzati del gruppo) e richiede spazio libero pari al gruppo; su SSD il beneficio e' minore (nessun seek, restano le richieste fuse). Non misurato su HDD reale.

## F19 — dedup dei file incomprimibili

Prima i contenuti gia' compressi (JPEG, MP4, archivi...) non si archiviavano mai: la compressione non guadagna. Ma copie identiche o file quasi uguali (la stessa foto in due cartelle, un video rimontato, lo stesso allegato) si possono deduplicare a chunk RAW senza comprimere. Nessuna modifica al kernel: la foglia PACKED supporta gia' i chunk RAW e il kernel verifica come sempre ogni byte.

- **Politica** (hyperfsd `--dedup off|sim|apply`, predefinito sim; `--dedup-min-share` 25 %, `--dedup-min-kb` 16): un file incomprimibile (intestazione di formato noto o campione) e inattivo diventa candidato. Se ne calcola l'impronta (`chunk_digest`: id BLAKE3 dei chunk senza comprimere, con gli stessi confini di campata di `pack_file`, quindi gli id coincidono con quelli del kernel). Si archivia a chunk RAW solo se almeno il 25 % dei suoi byte e' gia' nel volume (`chunk_list`) o compare in un altro file candidato; altrimenti resta com'e' (nessun costo di lettura PACKED per niente). L'impronta e' in cache finche' dimensione e mtime non cambiano; il verdetto si rivaluta quando cambia l'insieme dei candidati, senza rileggere i file.
- **Ripristino**: invariato (scrittura o letture ripetute riportano il file PLAIN; le altre copie restano archiviate, i chunk condivisi si contano per riferimento).
- **Prova** (`run-vm-daemon-dedup-test.sh`, dati sintetici casuali): foto da 600 KB + copia -> la copia costa 0 byte nuovi (129 chunk gia' presenti); video da 1,5 MB e versione con 120 KB di testa diversa -> 305 chunk su 332 gia' presenti, 125 KB nuovi; file unico (800 KB) e duplicati sotto soglia (8 KB) restano PLAIN; simulazione senza effetti; contenuto identico dopo il rimontaggio; scrittura su una copia la riporta PLAIN senza toccare l'originale; fsck pulito; dist e kernel di debug. Blocchi liberati >= 366.
- **Limiti**: serve rileggere ogni candidato per intero una volta (I/O e CPU di BLAKE3/FastCDC, con la cortesia del throttle); un file quasi uguale ma con contenuto spostato oltre i bordi di campata (16 MiB) puo' perdere dedup fino alla risincronizzazione dei chunk; i chunk RAW dei media grandi frammentano la lettura (il riordino fisico F18 aiuta); non c'e' dedup di file incomprimibili aperti da qualcuno; il database `known_ids_` e' in memoria (8 byte per chunk del volume).

## F20 — Snapshot

Uno snapshot è la radice del B-tree di un commit, tenuta in vita. Il B-tree è COW e i blocchi liberati tornano disponibili
solo dopo il commit: basta non liberare i blocchi raggiungibili da uno snapshot perché il suo stato resti intatto.

- **Tabella**: un blocco proprio fuori dall'albero (`hfs_snap_table`, crc32c, fino a 48 voci: id, nome, radice, generazione,
  data), puntato dal superblocco (`snap_table`, `snap_count`); bit incompat `HFS_INCOMPAT_SNAPSHOT`. Riscritta COW a ogni
  modifica; l'atto atomico è la scrittura del superblocco.
- **snap_map** (solo in memoria): blocchi raggiungibili da qualunque snapshot (nodi, segmenti, dizionari, dati PLAIN). Il
  commit libera un blocco pendente solo se non è in snap_map (anche lo scarto/discard li salta); `used_blocks` conta i
  blocchi davvero rilasciati. Al montaggio rw, dopo la scansione stretta dell'albero vivo, una scansione tollerante
  (sottoalberi condivisi già marcati saltati) ricostruisce snap_map.
- **ioctl**: `SNAP_CREATE` (commit, poi nuova tabella, poi commit), `SNAP_DELETE` (rifiutata con EBUSY se montato; ricalcola le
  mappe prima di cambiare stato), `SNAP_LIST`. Create/delete richiedono CAP_SYS_ADMIN.
- **Accesso**: `mount -o snapshot=<id|nome> /dev/X /punto`: secondo super_block in sola lettura sullo stesso dispositivo
  (s_dev anonimo, dispositivo aperto senza reclamarlo), concorrente col volume vivo. I blocchi di uno snapshot non vengono
  mai riscritti dal volume vivo.
- **Rollback**: offline, `hyperfs rollback <immagine> <id|nome>` (controlla in memoria, poi riscrive il superblocco con la
  radice dello snapshot e generazione+1; gli snapshot restano).
- **Strumenti**: ctl `snap-create/snap-delete/snap-list`; `fsck` controlla l'albero vivo e ogni snapshot e verifica
  l'unione dei blocchi contro `used_blocks`; `hyperfs-export --snapshot`; `dump` elenca gli snapshot.
- **Costi/limiti**: lo spazio dei dati modificati resta occupato finché vive lo snapshot (anche compattazione, relayout,
  unpack lo raddoppiano temporaneamente); l'eliminazione rilegge gli alberi sotto tree_lock; massimo 48 snapshot; rollback
  solo offline.
- **Prove** (`run-vm-snap-test.sh`): contenuto identico di due snapshot dopo cancellazioni/pack/unpack/compattazione sul
  vivo, sola lettura, EBUSY, spazio liberato all'eliminazione, rimontaggio, montaggio dello snapshot prima del vivo, fsck,
  rollback con esportazione identica; kernel dist e debug (KASAN/lockdep).

## F21 — Dedup gerarchica ricorsiva (sequenze condivise)

**Misura preliminare** (2026-12-21, prova C di `hyperfs-f6`, Re-Pair profondità ≤ 4, 12 B per riferimento, 64 B per nodo):

| corpus | riferimenti | dopo i nodi condivisi | nodi | metadati netti risparmiati | volume totale |
|---|---|---|---|---|---|
| rappresentativo | 23253 | 15500 | 1020 | 58,8 KB (0,3 %) | 18,3 MB |
| ripetizioni | 4100 | 414 | 7 | 58,5 KB | 0,30 MB |

Il guadagno è trascurabile sui dati tipici e apprezzabile solo con grandi successioni ripetute (copie di file interi, backup). La
scelta di implementarla comunque, in forma completa e ricorsiva, è dell'utente; il costo sta nella complessità, non nello spazio.

**Formato.** Un riferimento di un elemento PACKED con il bit `HFS_SEQ_FLAG` in `len` non indica un chunk ma una *sequenza*:
`id` = seq_id, `len` (senza il bit) = byte decompressi coperti. Elemento `(HFS_CHUNK_OBJ, HFS_SEQ_ITEM=11, seq_id)`:
`hfs_seq_item {refs, nrefs, len, depth}` + da 2 a 89 riferimenti (chunk o altre sequenze). Bit incompatibile `HFS_INCOMPAT_SEQ`.
- `refs` della sequenza = riferimenti da file e da altre sequenze; a zero la sequenza si elimina e rilascia i figli (ricorsione
  limitata dalla profondità). Ogni chunk figlio conta un riferimento per ciascuna sequenza che lo contiene: i conteggi dei chunk
  non cambiano quando un file passa da riferimenti diretti a una sequenza che li possiede.
- `depth` = 1 + massima profondità dei figli sequenza, al massimo 4: limita la discesa in lettura (una ricerca nell'albero per
  livello, solo al cambio di chunk) e il rilascio. Gli elementi STAGE non contengono sequenze.

**Kernel** (`packed.c`). `packed_locate` scende nelle sequenze; `hfs_packed_drop`/`stage_drop` rilasciano ricorsivamente;
ripristino (`unpack`, scrittura, mmap) e `FILE_CHUNKS` lavorano sull'elenco appiattito. Nuovi ioctl (CAP_SYS_ADMIN):
`FILE_REFS` (riferimenti di primo livello con tipo, profondità e conteggio) e `SEQ_APPLY`: un lotto di operazioni su un file
(non aperto, con `expect_gen`), ciascuna sostituisce `refs[start, start+count)` con un riferimento a una sequenza — nuova
(`seq_id = 0`, i figli passano dal file alla sequenza) oppure esistente: in tal caso **il kernel verifica con un confronto a
flussi che la successione appiattita di chunk (id e lunghezza) sia identica**, mai fidandosi dello spazio utente. Alla fine gli
elementi del file si riscrivono una volta sola, ricompattati a 90 riferimenti. Un'operazione rifiutata prima di toccare l'albero
(indici, conteggi, successione diversa, profondità) non annulla le precedenti e non è un guasto; un errore dopo una modifica
parziale mette il volume in sola lettura come per le altre transazioni.

**Politica** (`user/daemon/seqdedup.hpp`, `--seqdedup off|sim|apply`, predefinito sim, `--seq-min-gain`). Re-Pair con
estensione di corsa: a ogni giro si contano le coppie adiacenti, per le più frequenti si raccolgono le occorrenze valide, si
estende la corsa a destra e a sinistra finché il guadagno cresce (tetto 89 figli e profondità 4), si scelgono occorrenze non
sovrapposte e si crea il nodo se il guadagno netto basta (12 B per riferimento risparmiato, 64 + 12 per figlio il costo del nodo).
I nodi creati diventano simboli dei giri successivi: da lì i livelli superiori. Il piano è una lista di operazioni con indici
relativi allo stato di quel momento, rigiocabile; per ogni nodo la prima operazione (in ordine di file) lo crea, le altre lo riusano.
Un file cambiato o aperto si salta; il primo file successivo che usa un nodo non creato lo crea.

**Strumenti.** ctl `refs <file>`, `seq-factor <file> <inizio> <n> [seq]`, riga «sequenze condivise» in `info`; `fsck` controlla
profondità, lunghezze, conteggi dei riferimenti (da file e da sequenze) e che i chunk figli esistano; `hyperfs-export`/libreria leggono
file con sequenze; `dump` stampa gli elementi SEQ.

**Misure.** `run-vm-seq-test.sh`: due livelli (5 sequenze da 80 chunk + una di secondo livello), riuso verificato in altri file,
rifiuto di successioni diverse, riuso di 400 chunk grezzi contro un nodo di profondità 2, letture casuali, rilascio solo all'ultimo
riferimento, ripristino, scrittura, rimontaggio, fsck e esportazione dell'host. `run-vm-daemon-seq-test.sh`: tre copie, un file
parziale, uno diverso: riferimenti 2826 → 488 con 8 nodi, contenuto identico, nessuna sequenza rimasta dopo la cancellazione.
Test unitario del piano (`hyperfd-unittest`): rigioco delle operazioni, appiattimento uguale all'originale, limiti del formato,
24000 chunk × 4 copie ridotti a ≤ 40 riferimenti.

**Limiti.** Una sequenza
non si scioglie da sola quando il suo ultimo file cambia in parte (il file torna PLAIN e rilascia tutto). Il guadagno resta quello
misurato sopra: da pochi centesimi a una frazione dei metadati, solo con ripetizioni lunghe.

## F23 — Riconoscimento e riutilizzo delle sequenze esistenti

Chiude il limite di F21: una nuova copia (o un file con una successione già fattorizzata) ora si aggancia alle sequenze già nel volume.
- **Kernel:** ioctl `SEQ_READ` (CAP_SYS_ADMIN): figli di una sequenza (id, lunghezza, per le sequenze figlie anche profondità e
  conteggio), più lunghezza, profondità e `refs` della sequenza. Nessun cambio di formato: il riuso passa da `SEQ_APPLY` con
  `seq_id` esistente, che il kernel verifica come prima (successione appiattita identica).
- **Demone:** raccoglie le sequenze di primo livello di *tutti* i file archiviati (anche con un solo riferimento) e, con `SEQ_READ`,
  risale ricorsivamente ai figli (fino a 20000). Il planner (`seq_plan(files, opts, known)`) fa prima una fase di riconoscimento, dal
  livello di profondità più basso: le corse di simboli uguali ai figli diretti di una sequenza nota si sostituiscono con essa, anche
  nel caso nidificato (una copia grezza di un file con una sequenza di profondità 3 diventa un solo riferimento passando per i livelli 1,
  2, 3). Non crea nodi: nessun costo, e `real[nodo]` è già l'id esistente all'applicazione. Soglia `min_reuse_kids` (4) per le sequenze
  di profondità 1; i livelli alti raccolgono simboli già riusati. Poi il Re-Pair di F21 gira sul resto, trattando le sequenze note come
  simboli.
- **Prove:** unitario (rigioco, tre sequenze note, copia grezza → un riferimento, soglia); `run-vm-daemon-seq-test.sh` passo 2b: una nuova
  copia di c1 diventa `SEQ 8` (lo stesso riferimento di c1, refs 3 → 4) con 14 operazioni su sequenze esistenti e 0 nodi creati; `run-vm-seq-test.sh`
  verifica `seq-read` (profondità, figli, sequenza inesistente).
- **Limiti:** si riconoscono solo successioni uguali ai figli *diretti* di una sequenza nota (corse parziali di una sequenza non sono
  riusabili: le sequenze sono immutabili); due sequenze con lo stesso contenuto già presenti non si unificano.

## F22 — Re-Pair incrementale con memoria limitata

Il planner di F21 teneva in memoria le liste di tutti i file (celle, indici di Fenwick, conteggi delle coppie, occorrenze). Misurato:
**58 byte per riferimento** (494588 riferimenti in 0,27 s, +27 MB); stima conservativa usata per il tetto: 96 byte/riferimento.
Ora la passata è incrementale e limitata (`seq_run` in `seqdedup.hpp`):
- **Lotti entro il tetto** `--seq-mem-mb` (predefinito 256 MB ≈ 2,8 M riferimenti per lotto). I file si ordinano per il più piccolo id
  di chunk che contengono (un min-hash: file che condividono contenuto tendono a stare vicini) e si tagliano lotti entro il tetto; l'ultimo
  file di un lotto apre il successivo, così una coppia a cavallo del confine non resta senza controparte. Un file da solo oltre il tetto
  non si pianifica (si segnala).
- **Apprendimento fra lotti attraverso il volume, non la memoria**: ogni lotto applicato lascia sequenze che i lotti successivi
  riconoscono e riusano (F23); le sequenze note sono in una cache (immutabili finché esistono) rinnovata a ogni invocazione.
- **Passate ripetute** (fino a 3) finché una non produce più operazioni: i riferimenti rimasti si consolidano ai livelli superiori.
- **Niente lavoro se non è cambiato nulla**: la firma è (inode, generazione) dei file archiviati; `SEQ_APPLY` non cambia la
  generazione, quindi dopo una passata riuscita i periodi successivi non fanno nulla finché non arriva o cambia un file.
- Memoria di fondo del demone: per ogni file solo (inode, generazione, n, min-hash) e le sequenze di primo livello; le liste intere
  si leggono per lotto.
- Opzioni: `--seq-mem-mb`, e per le prove `--seq-batch-refs N` (lotti piccoli forzati).

**Misure.** `run-vm-daemon-seq-test.sh` con lotti da 1300 riferimenti (2 file per lotto): 4 lotti e 2 passate, 2826 → 538 riferimenti
(a lotto unico erano 488: i lotti costano circa il 10 % del guadagno perché una successione condivisa da tre copie si vede
completa solo in un lotto con tutte e tre); le copie nuove riusano le sequenze del lotto precedente (13 operazioni su esistenti) e
il contenuto è identico. Unitario di scala nel `hyperfd-unittest`.
**Limiti.** Il min-hash raggruppa bene copie e versioni, meno file che condividono solo una porzione (il min-hash cade altrove): lì il
guadagno dipende da quale lotto vede prima la successione; il costo è una perdita di compressione dei metadati, mai di correttezza
(il kernel verifica ogni riuso).

## F24 — Partizionamento gerarchico NUMA

Prima: `numa_replicas` (F14) decideva solo *quante* copie di ogni dizionario, create dal nodo di chi legge per primo. Ora il
partizionamento ha due livelli:
1. **Demone (politica):** con `--numa-dicts on` e più nodi, l'addestramento produce almeno una partizione per nodo
   (`assign_nodes` in `dicttrain.hpp`: greedy sul peso, il dizionario che serve più byte va al nodo meno carico). Ogni dizionario
   porta il suo **nodo d'origine**.
2. **Kernel (meccanismo):** il nodo è un suggerimento di piazzamento nel campo `home` (ex `pad`, nodo+1; 0 = nessuno) dell'item
   DICT; nessun cambio di formato né bit incompatibile, mai verificato né fidato (fuori scala → ignorato/limitato; un
   suggerimento sbagliato costa solo prestazioni). Con `numa_replicas > 0` la **prima copia** nasce sul nodo d'origine invece che su
   quello del primo lettore; le altre CPU creano copie locali fino a `numa_replicas`, poi usano la più vicina. Con
   `numa_replicas = 0` (predefinito) non cambia nulla.
- ioctl `DICT_ADD`: `flags = HFS_DICT_F_NODE | nodo << 8`; `DICT_LIST` restituisce `node` (-1 = nessuno); `hyperfs-ctl dict-add
  <file> [etichetta] [nodo]`, `dict-list` mostra "nodo N".
- Il demone non sa quale nodo leggerà quali file: assegna per bilanciamento del peso e per genere (un dizionario = un genere di
  file), non per accessi osservati. L'affinità vera (processi legati a un nodo che leggono un genere) resta da misurare su hardware
  NUMA reale.

**Prova** (`run-vm-params-test.sh`, VM con 2 nodi emulati): nodo 1 e nodo 0 registrati e letti, gli altri a -1; con repliche=2 il
dizionario con origine sul nodo 1 crea una copia in più letto da CPU 0 (L0+1 caricamenti) e dopo CPU 1 ogni dizionario ha 2 copie;
con repliche=1 una sola copia; contenuto identico, fsck pulito. Unitario: `test_numa_assign`.
**Non verificato:** guadagno di banda/latenza su NUMA fisico (la VM emula i nodi), il piazzamento effettivo delle pagine (non c'è un contatore).

## F25 — Prenotazione dinamica dello spazio dei metadati

**Il difetto (trovato misurando).** F15 prenotava un blocco di dati per pagina sporca, ma i metadati che il writeback produce (copia
dei nodi del B-tree, divisioni) pescavano da una riserva fissa di 128 blocchi. Nuova prova `run-vm-metafull-test.sh` (volume da
16 MiB riempito di file piccoli): le ultime 94 pagine sporche restavano prenotate **dopo `sync`** (dati accettati dalla `write()` e
mai scritti: il writeback trovava 23 blocchi liberi, sotto il minimo 24) e **tutte le 50 `rm` a volume pieno fallivano con ENOSPC**,
anche senza snapshot.

**La correzione.** La riserva dei metadati non è più una costante ma una funzione dello stato (`hfs_meta_resv`):

    riserva(r) = min(r * livelli, nodi_albero) + 6,4% * r + 2 * livelli        con r = pagine sporche prenotate

- `r * livelli`: ogni pagina può toccare al massimo un percorso di nodi da copiare; mai più dei nodi che l'albero ha (`nodi_albero`).
- `6,4% * r`: nodi nuovi per le divisioni (un nodo ogni ~16 item inseriti in nodi pieni a metà).
- `2 * livelli`: il percorso dell'operazione in corso.
`nodi_albero` e `livelli` si ricavano alla scansione del montaggio e si tengono aggiornati in `new_node`/`free_node`, alla crescita e
al collasso della radice. La riserva entra in `hfs_resv_folio` (una `write()` che non ci sta riceve ENOSPC subito) e in
`hfs_avail_blocks` (quindi `statfs`, `pack`, ricompressione, spostamento, ...). Il minimo per le operazioni che liberano spazio
(unlink, truncate, rmdir, rimozione xattr) segue l'altezza: `max(24, 4 * livelli + 8)`. `hyperfs-ctl info` mostra nodi, livelli,
riserva corrente e massimo. Nessun cambio di formato su disco.

**Misure** (volume 16 MiB, solo file piccoli): prima 3630 file creati, 50/50 `rm` fallite, 94 prenotazioni orfane; dopo 3166 file
creati (il 13 % in meno: a volume così piccolo la riserva massima, 504 blocchi, è il 12 % del volume), 0 `rm` fallite, 0
prenotazioni dopo `sync`, rimozione delle prime 5000 voci e di 10000 directory a volume pieno riuscite, fsck pulito.
Con uno snapshot che trattiene i blocchi le `rm` riescono ugualmente.
**Limiti.** Il costo è una stima per eccesso (il caso peggiore: ogni pagina tocca un percorso diverso): su volumi piccoli o quasi
pieni toglie spazio utilizzabile, su volumi grandi pesa solo quando i blocchi liberi sono comparabili alle pagine sporche. Un
fattore misurato (nodi effettivamente copiati per pagina scritta) potrebbe stringerla senza perdere la garanzia solo se la
garanzia fosse statistica: per ora si preferisce il limite sicuro.

## F26 — Ottimizzazione della disposizione fisica del B-tree

**Il problema.** Il B-tree è COW: ogni modifica porta la foglia in un blocco nuovo (allocazione next-fit), quindi dopo molte
transazioni l'ordine delle chiavi non segue più l'ordine dei blocchi e ogni scansione (lookup di directory, `readdir`, fsck, montaggio
rw) è una sequenza di salti: su disco rotante, una ricerca ciascuno. Misurato (64 MiB, 6000 file, 12 giri di modifiche sparse):
**839 foglie in 811 sequenze contigue (96,5 % di frammentazione), distanza media fra foglie consecutive 1582 blocchi**.

**Meccanismo (kernel, `kmod/treelay.c`).** ioctl `TREE_LAYOUT` (#27, `CAP_SYS_ADMIN`):
- `HFS_TREE_MEASURE`: percorre tutte le foglie in ordine di chiave e riporta foglie, sequenze contigue (blocco = precedente + 1),
  somma delle distanze, nodi dell'albero.
- Riordino a passi limitati (`max_moves` foglie, ripresa da `next`): trova una zona libera contigua, vi porta l'allocatore e copia
  le foglie in ordine di chiave con la normale copia di nodi (`cow_seek`): finiscono una dopo l'altra, con i nodi interni dei
  percorsi davanti al primo figlio che li tocca. Tutto in una transazione ordinaria + commit a fine passo: un arresto lascia
  l'ultimo commit. Nessun cambio di formato. Le foglie già copiate in questa generazione, o già di seguito alla precedente, o che
  iniziano una sequenza contigua, restano dove sono: **il riordino è idempotente** (secondo passaggio: 0 spostate) e non riscrive
  ciò che è già a posto. Con snapshot le foglie vecchie restano all'istantanea (si copia, non si sposta).
- Il kernel non decide quando: soglia, ora e ritmo sono del demone.

**Politica (demone).** `--treelayout off|sim|apply` (predefinito `sim`), `--tree-frag PCT` (30), `--tree-batch N` (5000). A ogni
periodo misura; sopra soglia e con almeno 64 foglie, su **supporto rotante** riordina a passi (con le pause di cortesia verso le
applicazioni); su SSD, dove un salto costa poco, riferisce soltanto. `hyperfs-ctl tree-layout [--apply [--batch N]]` fa lo stesso a mano.

**Risultati** (`run-vm-treelay-test.sh`): frammentazione 96,5 % → 8,8 %, distanza media 1582 → 212 blocchi, 783 foglie spostate su
839 in 0,25 s, contenuto e struttura identici, secondo passaggio 0 spostate, rimontaggio e fsck puliti, anche con uno snapshot
(80 % → 2 % dopo un riordino) e col demone che lo fa da solo. Il test dei crash con riordino delle scritture include due passi
`tree-layout` (n45, n85).
**Trovato per strada (F20).** `snap-delete` committava il superblocco con `used_blocks` ancora comprensivo dei blocchi
dell'istantanea e non lo riscriveva se non arrivava un'altra scrittura: un volume smontato subito dopo risultava per `fsck`
"blocchi referenziati diversi da used_blocks" (contatore, non perdita). Ora si marca la transazione sporca e il prossimo commit lo corregge.
**Limiti.** Si riordinano le foglie, non i nodi interni (≈1/80, restano in cache); la qualità finale dipende dalla zona libera
disponibile (se è spezzata, più sequenze); il guadagno in tempo reale su HDD fisico non è misurato (la VM non ha ricerche vere): si
misurano le distanze in blocchi, non i millisecondi.

## F27 — Quote utenti e gruppi

**Cosa si conta.** Per ogni utente e gruppo: **blocchi logici** (dimensione dei file regolari arrotondata a 4 KiB, i buchi contano) e
**numero di inode** (file, directory, link simbolici...). Si conta la dimensione logica, non lo spazio fisico: compressione, deduplica e
foglie PACKED non regalano quota e un `pack` non cambia l'uso. Un file cancellato ma aperto conta finché resta aperto.

**L'uso non si salva su disco.** Si ricostruisce al montaggio rw dalla scansione che già visita ogni elemento: non può divergere e non
costa scritture. Su disco ci sono solo i **limiti**: item `(CHUNK_OBJ, QUOTA=12, tipo<<32|id)` di 32 byte, bit incompatibile
`QUOTA`. Controllati da `fsck` e mostrati da `dump`.

**Dove si controlla** (`kmod/quota.c`): creazione (inode, prima di toccare l'albero), crescita della dimensione (`write_begin`,
`truncate`), `chown`/`chgrp` (il nuovo proprietario deve avere posto, il vecchio restituisce), rimozione finale (evict). L'addebito è
anticipato e si riconcilia con la dimensione vera in `write_end`, negli errori e in ogni aggiornamento dell'inode: ciò che non è
stato scritto non resta addebitato. Errore: `EDQUOT`. Gli utenti con `CAP_SYS_RESOURCE` (root) non sono limitati, ma sono contati.
**Soft**: superabile per `quota_grace_s` (parametro del modulo, predefinito 7 giorni), poi rifiutato.

**Interfaccia.** ioctl `QUOTA_SET` (#28, `CAP_SYS_ADMIN`), `QUOTA_GET` (#29, anche l'utente per se stesso e per i propri gruppi),
`QUOTA_LIST` (#30). `hyperfs-ctl quota-set user|group <id> <blk-soft> <blk-hard> <ino-soft> <ino-hard>` (0 = illimitato, blocchi
anche come byte con K/M/G), `quota-get`, `quota-report`.

**Prova** (`run-vm-quota-test.sh`): utenti veri (`su`) con dd, truncate, rm, limiti di inode e di gruppo, chgrp rifiutato, grazia
scaduta, privilegi, rimontaggio (report identico), file aperto e cancellato; fsck pulito.
**Limiti.** Non è l'interfaccia `quotactl`/`repquota` di Linux (strumenti propri); il periodo di grazia riparte al rimontaggio
(non è persistito); i montaggi di snapshot (sola lettura) non applicano quote; l'uso si calcola solo su montaggio rw.

## F28 — Scrubbing periodico e verifica integrità

**Cosa verifica.** Rilegge **dal disco, non dalla cache** (bio proprie, `kmod/scrub.c`) tutto ciò che ha un checksum: i due slot del
superblocco, la tabella snapshot, ogni nodo del B-tree (magic, posizione, crc, livello), i blocchi delle estensioni PLAIN contro i
loro item CSUM, i chunk PACKED (crc dei byte memorizzati), i dizionari; con `snap_id` l'albero di uno snapshot (i blocchi
trattenuti solo dagli snapshot non si vedono dall'albero vivo). Le estensioni INLINE stanno nei nodi. Non si verificano i nodi
creati dopo l'ultimo commit (contati come saltati, al giro dopo); prima di ogni passo si fa un commit.

**Meccanismo.** ioctl `SCRUB` (#31, `CAP_SYS_ADMIN`): passo con budget di blocchi e ripresa per chiave, sotto `tree_lock` in
lettura (i blocchi verificati non possono essere liberati e riusati durante il passo). Restituisce contatori ed errori precisi (tipo,
blocco, inode o id, offset logico). `hyperfs-ctl scrub [--snapshot id] [--step N]` fa una passata intera ed esce con 1 se trova
errori.
**Demone (politica).** `--scrub on` (predefinito off), `--scrub-hours H` (168), `--scrub-mbps` (20): quando è scaduto
l'intervallo avanza a passi, al più `mbps × periodo` byte per periodo, con le pause di cortesia; registra ogni errore.

**Prova** (`run-vm-scrub-test.sh`): volume sano 0 errori (anche a passi piccoli, stessi blocchi dati); 60 scrub mentre si scrive,
cancella e archivia senza falsi positivi; corruzioni iniettate su dati PLAIN (inode e offset giusti), chunk, nodo dell'albero e
superblocco tutte trovate; il demone le registra; il file system continua a rispondere.
**Limiti.** Si rileva e si riferisce, **non si ripara** (serve una seconda copia: F29). Non si ricalcola l'impronta BLAKE3 dei chunk
decompressi (lo fa `fsck`): il crc copre i byte sul disco. Il verificato nella cache dei dati (pagine pulite) non è un problema di
integrità su disco e non si tocca. L'intervallo non è persistito: dopo il riavvio del demone parte subito una passata.

## F29 — Replicazione dei metadati e autoriparazione

**Scelta dell'utente:** due copie dei nodi del B-tree **sullo stesso disco**. Ripara i metadati; i dati si rilevano soltanto
(F28); il guasto del disco non è coperto. È un'eccezione voluta al principio "una sola istanza canonica".

**Formato.** Bit incompatibile `DUPMETA` (1<<4), scelto alla creazione (`mkfs.hyperfs --dup-meta`, `hyperfs-import --dup-meta`);
non si attiva su un volume esistente. Nessuna struttura cambia: ogni riferimento a un nodo (`ptr.blocknr`, radice nel
superblocco e negli snapshot, `snap_table`) diventa un *bref* = primario (32 bit bassi) | copia (32 bit alti). Quindi al massimo
2^32 blocchi (16 TiB). Le copie sono identiche byte per byte (l'header porta il blocco primario). La copia si alloca lontano
(circa mezzo volume).

**Kernel** (`kmod/dup.c`). Mappa primario→copia in memoria, riempita leggendo e allocando i nodi; al commit le copie dei nodi
nuovi sono scritte prima di `sync_blockdev`, quindi prima del superblocco. Lettura: primario non leggibile o non valido → copia,
che viene riscritta sul primario (in sola lettura si corregge solo in memoria). Lo scrub rilegge entrambe e ripara quella rovinata;
`hyperfs-ctl info` conta i nodi riparati dal montaggio. La riserva dinamica dei metadati raddoppia.
**User space.** La libreria usa la copia se il primario è rovinato; `fsck` esige due copie valide e identiche.

**Prova** (`run-vm-dup-test.sh`): tutti i primari rovinati → il volume si monta, contenuto identico, snapshot compreso; tutte le
copie rovinate → lo scrub le trova e le riscrive, seconda passata pulita; scritture, tree-layout e snap-delete successivi restano
doppi; entrambe le copie di un nodo rovinate → montaggio rifiutato senza crash; `fsck` pulito sul volume finale.

**Costi.** Spazio: un blocco in più per nodo (sul corpus importato 342 blocchi su 26 103, circa 1,3%). Scritture dei metadati
raddoppiate (tempi non misurati). Il superblocco era già doppio.
**Limiti.** Una sola copia in più sullo stesso disco: non copre il guasto del disco né i blocchi dati. Un nodo mai riletto resta
rovinato su disco finché non passa lo scrub. Non si converte un volume esistente (si reimporta).

## Taglio medio di 8 KiB (23 dicembre 2026)

FastCDC ora usa 1 KiB / 8 KiB / 64 KiB (minimo, medio, massimo; prima 512 B / 4 KiB / 32 KiB). Il formato non cambia: i
file archiviati col taglio vecchio si leggono, ma i loro chunk non si deduplicano con quelli nuovi. Sulla posta sintetica
(20 000 messaggi, senza dizionari) la lettura a 8 thread passa da 78 a 69 centesimi e a 1 thread da 583 a 507, con spazio
occupato quasi uguale. Le misure di questo documento e il raggruppamento dei dizionari (`PROTOTIPO-ottimizzazione.md`)
precedenti a questa data usano 4 KiB e non sono state rifatte.

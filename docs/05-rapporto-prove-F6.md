# Rapporto prove F6 (20/12/2026)

Tutte le prove usano un corpus **sintetico** (`tools/f6/gen_corpus.py`, seme fisso) in file immagine e VM QEMU/KVM sul server di prova.
Nessun dato reale, nessun modulo caricato sull'host. Ripetibile con `tools/f6/run-f6.sh <cartella> [ripetizioni]`.
I risultati grezzi sono in `docs/f6-risultati/`.

## Limiti di questa misura (da leggere prima dei numeri)

- Il corpus e' sintetico: i risparmi (B 18,6 %, D 14,9 %) dipendono da come l'ho generato (conversazioni con citazioni, allegati condivisi,
  newsletter). **Non dicono nulla sulla posta reale**; dicono solo che il meccanismo funziona e che il confronto fra metodi e' misurabile.
- B-E sono stime offline di byte fisici (payload + metadati con costi ipotizzati), non un volume HyperFS che contiene davvero i dati compressi:
  il kernel non ha ancora la foglia PACKED, quindi archiviazione/ripristino reali non esistono (`archive/restore=apply` e' rifiutato).
- Prova F: VM con disco su file, `fsync` che costa ~55 ms (cache dell'host), 12 s per fase, 3 ripetizioni. La variabilita' fra ripetizioni
  (p99 da 80 a 870 ms nella stessa fase P0) e' piu' grande delle differenze fra fasi: **non dimostra ne' escludi un impatto**.
- Energia, usura del disco e latenza su hardware reale: **non misurate**.

## Risultati

### Prova A: riferimento (Maildir su ext4; HyperFS senza ottimizzazioni)

| Insieme | File | Byte logici (MB) | ext4 occupato (MB) | ext4 netto del volume vuoto (MB) | HyperFS occupato (MB) | Popolamento ext4 (s) | Import HyperFS (s) |
|---|---:|---:|---:|---:|---:|---:|---:|
| rappresentativo | 3376 | 98.42 | 136.79 | 105.71 | 105.52 | 1.52 | 1.71 |
| ripetizioni | 100 | 20.54 | 33.13 | 20.91 | 20.96 | 0.39 | 0.39 |
| incomprimibile | 100 | 15.42 | 27.41 | 15.58 | 15.63 | 0.31 | 0.33 |

### Prove B, C, D, E: byte fisici stimati (payload + metadati + dizionari)

Metadati: 16 byte per riferimento, 64 per voce d'indice di chunk univoco, 64 per nodo condiviso (ipotesi del documento di progetto). I dizionari sono 32 KiB al massimo per gruppo.

| Insieme | Logico (MB) | B: dedup+zstd | C: B + sottoalberi | D: B + diz. per tipo | E: B + diz. ipergrafo (K = tipi) | E2: diz. ipergrafo K=domini | D2: diz. per dominio |
|---|---:|---:|---:|---:|---:|---:|---:|
| rappresentativo | 98.42 | 18.31 (18.6%) | 18.25 (18.5%) | 14.63 (14.9%) | 14.70 (14.9%) | 14.18 (14.4%) | 15.38 (15.6%) |
| ripetizioni | 20.54 | 0.36 (1.7%) | 0.30 (1.5%) | 0.15 (0.7%) | 0.16 (0.8%) | 0.31 (1.5%) | 0.36 (1.7%) |
| incomprimibile | 15.42 | 15.69 (101.8%) | 15.69 (101.8%) | 15.67 (101.6%) | 15.67 (101.6%) | 15.67 (101.6%) | 15.67 (101.6%) |

**Dettaglio per categoria (insieme rappresentativo, prova B):**

| Content-Type | File | Logico (MB) | Payload nuovo (MB) | Byte evitati dalla dedup (MB) |
|---|---:|---:|---:|---:|
| multipart/mixed | 332 | 78.38 | 11.55 | 59.37 |
| text/plain | 2360 | 11.94 | 4.07 | 0.95 |
| text/html | 684 | 8.09 | 1.70 | 2.27 |

B: 23253 chunk, 9468 univoci, 13785 duplicati (62.59 MB evitati), 63 conservati grezzi. Payload 17.33 MB + metadati 0.98 MB.
C: 1020 nodi condivisi, riferimenti 23253 -> 15500; metadati risparmiati 124048 B, costo dei nodi 65280 B, **netto 58768 B** (0.3% di B); profondita' massima 4, media per riferimento 0.213.
D: 3/3 dizionari accettati (guadagno >= 5% sul campione di VALUTAZIONE, separato da quello di addestramento); risparmio su B 3.68 MB.
E (K = 3 come i tipi di contenuto): partizionatore Mt-KaHyPar; taglio dell'ipergrafo 1912 contro 437 del raggruppamento per tipo; totale E 14.70 MB contro D 14.63 MB (differenza -0.07 MB a favore di E se positiva); partizionatore interno: 15.50 MB.
E2 (K = 13 come i domini dei mittenti): ipergrafo 14.18 MB contro dominio 15.38 MB: **risparmio dell'ipergrafo sul raggruppamento semplice 1.20 MB** (7.8%); taglio 9383 contro 17858.
E con C: 14.64 MB.
Ricostruzione integrale: 3576 file ricostruiti dai chunk, 0 diversi.

**Risorse dell'analizzatore (insieme rappresentativo):**

| Prova | CPU (s) | Durata (s) |
|---|---:|---:|
| B | 0.92 | 0.92 |
| C | 1.05 | 1.05 |
| D | 1.78 | 1.79 |
| E | 8.65 | 5.48 |

RAM massima del processo: 244 MB. Energia incrementale: **non misurata** (VM senza contatori).

### Prova F: traffico di posta durante l'ottimizzazione (VM, kernel dist, immagine su file)

Traffico: consegna con `fsync` + rinomina in `cur/` + lettura, ~3 ms di pausa fra messaggi; 12 s per fase. P0 = solo traffico; P1 = traffico + ottimizzatore (`hyperfsd analyze --loop`) senza cortesia; P2 = come P1 con cortesia (priorita' CPU/I/O minima + sospensione quando altri processi usano il volume). Mediana delle ripetizioni; fra parentesi il minimo-massimo.

**1 vCPU, 3 ripetizioni**

| Fase | Operazione | Messaggi/s | p50 (ms) | p99 (ms) | max (ms) |
|---|---|---:|---:|---:|---:|
| P0 | consegna | 14.6 (14.1-16.9) | 54.9 (54.9-55.0) | 639.0 (113.3-871.9) | 895.0 (343.1-976.8) |
| P0 | sposta | 14.6 (14.1-16.9) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) |
| P0 | leggi | 14.5 (14.1-16.8) | 0.0 (0.0-0.0) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) |
| P1 | consegna | 17.1 (16.9-18.0) | 52.5 (47.0-55.2) | 112.4 (97.0-113.5) | 129.9 (121.8-230.4) |
| P1 | sposta | 17.1 (16.9-18.0) | 0.0 (0.0-0.0) | 0.0 (0.0-0.0) | 0.1 (0.0-0.1) |
| P1 | leggi | 17.0 (16.8-17.9) | 0.0 (0.0-0.0) | 0.0 (0.0-0.0) | 0.0 (0.0-0.0) |
| P2 | consegna | 16.8 (16.4-17.6) | 54.9 (54.8-55.0) | 146.0 (112.5-152.9) | 388.5 (155.1-530.1) |
| P2 | sposta | 16.8 (16.4-17.6) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) |
| P2 | leggi | 16.7 (16.3-17.5) | 0.0 (0.0-0.0) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) |


**2 vCPU, 3 ripetizioni**

| Fase | Operazione | Messaggi/s | p50 (ms) | p99 (ms) | max (ms) |
|---|---|---:|---:|---:|---:|
| P0 | consegna | 17.2 (14.9-17.9) | 54.9 (54.8-55.0) | 91.9 (80.4-569.9) | 105.0 (104.9-833.3) |
| P0 | sposta | 17.2 (14.9-17.9) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) |
| P0 | leggi | 17.1 (14.8-17.8) | 0.0 (0.0-0.0) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) |
| P1 | consegna | 17.9 (15.3-18.2) | 47.0 (46.9-55.1) | 106.8 (96.7-397.5) | 199.8 (97.8-920.8) |
| P1 | sposta | 17.9 (15.3-18.2) | 0.0 (0.0-0.0) | 0.1 (0.1-0.1) | 0.3 (0.1-3.6) |
| P1 | leggi | 17.8 (15.2-18.1) | 0.0 (0.0-0.0) | 0.0 (0.0-0.0) | 0.1 (0.0-0.1) |
| P2 | consegna | 17.0 (16.7-18.2) | 54.8 (47.0-55.0) | 96.7 (88.5-113.5) | 113.3 (113.3-554.5) |
| P2 | sposta | 17.0 (16.7-18.2) | 0.1 (0.1-0.1) | 0.2 (0.1-2.1) | 0.2 (0.2-2.2) |
| P2 | leggi | 16.9 (16.7-18.1) | 0.0 (0.0-0.0) | 0.1 (0.1-0.2) | 0.1 (0.1-0.2) |



## Osservazioni

- **A.** Su ext4 il corpus occupa 105,7 MB netti (volume vuoto escluso), su HyperFS senza ottimizzazioni 105,5 MB: nessun vantaggio o svantaggio di base, come atteso.
- **B (dedup + zstd).** 98,4 MB -> 18,3 MB (18,6 %). Il risparmio viene quasi tutto dagli allegati condivisi (multipart/mixed: 59 MB evitati dalla dedup). Sull'insieme incomprimibile B costa **+1,8 %** (metadati + chunk grezzi): il caso in cui l'archivio e' una perdita e la politica deve lasciare il file com'e'.
- **C (sottoalberi condivisi).** Netto 58,8 KB, lo 0,3 % di B, con profondita' 4 e 1020 nodi da mantenere (contatori, cancellazione, verifica). **Non conviene** con questi parametri: complessita' alta, risparmio trascurabile.
- **D (dizionari per tipo).** 18,3 -> 14,6 MB (-20 % su B), 3/3 dizionari accettati con valutazione separata. E' la voce piu' utile dopo B.
- **E vs D con K = numero di tipi (3).** L'ipergrafo e' **peggiore** del raggruppamento per tipo (14,70 contro 14,63 MB): con K cosi' piccolo il tipo e' gia' un ottimo raggruppamento.
  Con K = 13 (domini dei mittenti, un raggruppamento semplice "debole") l'ipergrafo con Mt-KaHyPar risparmia 1,20 MB (7,8 %) sul raggruppamento per dominio, riproducibile (due esecuzioni identiche). Criterio "risparmio netto riproducibile rispetto al raggruppamento semplice": **soddisfatto solo contro un raggruppamento semplice debole, non contro quello per tipo**. Costo: 8,7 s CPU (5,5 s di durata) contro 1,8 s di D.
  Su `ripetizioni` l'ipergrafo e' peggiore del semplice per tipo (0,16 contro 0,15 MB).
- **Ricostruzione byte per byte:** 3576 file, 0 diversi.
- **RAM:** 244 MB di picco dell'analizzatore su 98 MB di dati. Prova con memoria scarsa: stress e scrittura del file system in VM da **160 MB** di RAM superate (fsck pulito); l'analizzatore non e' stato provato sotto pressione di memoria, ne' ha un tetto di RAM.
- **F (cortesia del demone).** Il demone lavora con priorita' CPU/I/O minima (nice 19, SCHED_IDLE, ioprio idle) e si sospende fra un lotto e l'altro quando altri processi fanno >= 10 operazioni in 500 ms sul volume (letto dalla telemetria, senza scrivere nulla). Una prima versione con sonda di latenza scritta sul volume **peggiorava** la posta (p99 1 s) ed e' stata scartata. Il tempo dall'avvio del traffico alla prima sospensione e' ~3,6 s: il demone controlla solo fra un lotto e l'altro e non dentro l'addestramento dei dizionari o il partizionatore, quindi **cede le risorse con ritardi di alcuni secondi, non di millisecondi**. Differenze di latenza fra P0, P1 e P2 non distinguibili dal rumore in questa configurazione.

## Criteri prima di usare dati reali (docs/00)

| Criterio | Stato |
|---|---|
| Ricostruzione byte per byte | Fatta in simulazione (3576 file) e per scrittura/swap nel file system (fsx, diff con tmpfs, confronto contenuto). **Non** su archivio reale (manca la foglia PACKED). |
| Interruzione durante scrittura / scambio | Fatta: crash, riordino con dm-log-writes (fino a 120 punti) e kernel di debug. **Non applicabile** a cambio dizionario/pubblicazione archivio: non implementati. |
| Verifica contatori da radici vive | Non fatta: i contatori di riferimento dei chunk non esistono; `fsck` verifica solo i blocchi usati. |
| Disco pieno / blocco corrotto | Fatta (ENOSPC, prova corrupt: EIO su checksum). |
| Dizionario mancante | Non applicabile (dizionari non ancora persistiti nel formato). |
| Pressione di memoria | Parziale: file system a 160 MB in VM; demone non provato e senza tetto di RAM. |
| Confini di condivisione fra caselle/domini | Non definiti (la dedup attuale e' globale: nessuna politica di isolamento). |
| Soglie di latenza/energia/usura | Latenza: misura iniziale e rumorosa; energia e usura: non misurate; soglie non fissate. |

## Verdetto

**I dati reali NON vanno usati.** Mancano la foglia PACKED nel kernel (archiviazione e ripristino reali), il ciclo di vita dei chunk (contatori, cancellazione), la persistenza dei dizionari, i confini fra utenti e le soglie misurate su hardware reale.
Le stime offline giustificano di proseguire con B e D (risparmio ~85 % sul corpus sintetico), non con C; E (ipergrafo) va tenuta come opzione e non e' dimostrata migliore del raggruppamento per tipo.

## Aggiornamento dopo F7 (foglia PACKED)

La foglia PACKED (docs/06) cambia lo stato di alcuni criteri; il verdetto resta **no ai dati reali**.

| Criterio | Stato dopo F7 |
|---|---|
| Ricostruzione byte per byte | **Fatta su archivio reale**: 3056 file del corpus sintetico archiviati nel volume; letti a freddo dal kernel, dopo rimontaggio e ricostruiti da `hyperfs-export` (decompressione + BLAKE3 + crc32c) identici. |
| Interruzione durante archiviazione/ripristino | **Fatta**: 64 e 80 punti di crash con scritture riordinate, PACK/UNPACK e scritture su file PACKED dentro il carico; `fsck` (con verifica BLAKE3 di ogni chunk) pulito in tutti. Non fatta: cambio di dizionario (non implementato). |
| Verifica dei contatori dalle radici vive | **Fatta**: `fsck` ricalcola `refs` di ogni chunk da tutti gli elementi PACKED e verifica `live` dei segmenti. |
| Blocco corrotto | Fatta anche per i chunk: crc32c per chunk, EIO solo per i file coinvolti. |
| Pressione di memoria | Fatta per il kernel (VM da 128 MB: ha trovato e corretto un difetto di `migrate_folio`); **non** per il demone. |
| Dizionario mancante o corrotto | `fsck`/`hyperfs-dictstat` lo trovano (crc32c); eliminazione di un dizionario in uso rifiutata (EBUSY). Percorso di lettura del kernel con dizionario corrotto non esercitato in VM. |
| Confini di condivisione, soglie di latenza/energia/usura | Invariati: non definiti / non misurati. |

Nuovi limiti da tenere presenti: nessun compattamento dei segmenti (spazio recuperato solo a segmento intero morto), run contigue richieste, dizionari non persistiti.
Lo spazio reale (21,6 MB per il corpus rappresentativo) e' circa il 15 % sopra la stima di F6 (18,3 MB): vedi docs/06.

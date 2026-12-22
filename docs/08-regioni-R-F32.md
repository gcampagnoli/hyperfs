# R-F32 — Mappa delle regioni (progetto e misura)

Stato: **progetto e misura, nessuna modifica al formato su disco.** La roadmap chiede di definire prima invarianti, flag
di incompatibilità, lettura dei vecchi volumi, recupero, fsck ed export, e di misurare la perdita di deduplica. Il formato
si cambia solo dopo la decisione su DUPMETA oltre i 16 TiB (R-F44). Per R-F33 (ripristino parziale) serve solo quanto
descritto qui; per misurare la decompressione parallela (R-F46) non serve nessun cambiamento di formato.

## 1. Punto di partenza (F27, commit 648d3ec)

- L'inode ha un solo `leaf_type`: PLAIN, INLINE o PACKED. Un file PACKED è una sequenza di elementi `FILE_EXTENT` contigui
  (offset 0, poi la somma delle lunghezze), ognuno con fino a 90 riferimenti a chunk o a sequenze condivise
  (`hfs_packed_extent`, `hfs_packed_ref`).
- La prima scrittura su un file PACKED lo ripristina **per intero** (`hfs_unpack_inode`): tutto il file viene decompresso e
  riscritto in blocchi PLAIN. Su un file da 10 GiB questo vuol dire 10 GiB letti, decompressi e scritti per modificare 4 KiB.
- Il codec RAW esiste già nel chunk (`comp_len == raw_len`): un chunk incomprimibile è deduplicabile senza essere compresso.

## 2. Mappa proposta

Nuovo tipo di voce `HFS_REGION_ITEM`, chiave `(ino, REGION, offset_iniziale)`, ordinata per offset come ogni altra voce.

| Campo | Significato |
|---|---|
| `len` | lunghezza logica in byte (multipla di 4 KiB tranne l'ultima) |
| `repr` | `HOLE`, `PLAIN`, `PACKED` (chunk compressi) o `RAWREF` (chunk non compressi deduplicati) |
| `gen` | generazione dell'ultima modifica della regione (serve a R-F33/R-F34 e allo scambio condizionato) |
| payload | `HOLE`: nulla. `PLAIN`: intervallo fisico + checksum, come l'estensione PLAIN di oggi. `PACKED`/`RAWREF`: riferimenti a chunk o sequenze, come `hfs_packed_extent` |

Un file con mappa regioni ha `leaf_type = HFS_LEAF_REGIONS` (nuovo); i tre tipi esistenti restano validi e invariati.

**Invarianti.**
1. Le regioni di un inode coprono `[0, size)` senza sovrapposizioni e senza vuoti: un buco è una regione `HOLE`, mai un'assenza.
2. Le regioni adiacenti dello stesso `repr` possono restare separate (la fusione è una scelta di R-F34, non un obbligo).
3. Ogni riferimento a chunk di una regione è contato come oggi: eliminare o sostituire una regione rilascia solo i suoi.
4. Una regione cambia solo con una transazione che sostituisce la voce intera: non esistono regioni scritte a metà.
5. `size` dell'inode è la fine dell'ultima regione, salvo troncamento nella stessa transazione.
6. Il contenuto logico non dipende dalla rappresentazione: ogni operazione POSIX è valida su ogni regione.

**Compatibilità e recupero.**
- Nuovo bit `HFS_INCOMPAT_REGION` (bit 5). Si accende alla prima regione creata, come SEQ e QUOTA: un volume che non ne ha mai
  create resta leggibile da un modulo vecchio. Un modulo che non conosce il bit rifiuta il montaggio (comportamento già in vigore).
- I volumi esistenti non si convertono da soli. La conversione di un file PACKED in mappa regioni è un'azione del demone e si
  può sempre invertire: `regioni → PLAIN` e `regioni → PACKED intero` (ripiegamento) sono due percorsi da prevedere prima
  di ammettere la conversione (nessuna conversione implicita e irreversibile).
- Recupero dopo crash: la mappa vive nell'albero COW, quindi eredita il commit atomico. Una regione non è mai visibile a metà.
  I blocchi di dati PLAIN di una regione nuova si allocano prima della transazione, come oggi in `hfs_unpack_inode`.
- Snapshot: come per ogni voce, la mappa dello snapshot resta quella del momento; i riferimenti condivisi impediscono di liberare
  chunk e blocchi.
- `fsck`: controlla copertura senza vuoti né sovrapposizioni, somma delle lunghezze uguale alla dimensione, checksum delle regioni
  PLAIN, conteggi dei riferimenti, `HOLE` senza payload. Regole di tolleranza per un orfano (nlink 0) analoghe a quelle introdotte
  per l'eliminazione a passi (un orfano può essere un prefisso valido).
- `export`: espande ogni regione nel suo contenuto; un `HOLE` diventa zeri o un buco del file di destinazione.
- DUPMETA: la voce di regione è una voce comune dell'albero e quindi è già coperta dalla copia dei nodi. Va comunque decisa
  prima con R-F44 la questione dei puntatori oltre 16 TiB, perché una regione `PLAIN` porta un riferimento fisico.

## 3. Dimensione iniziale della regione

Si parte dai valori della roadmap e si misura. La tabella è il punto di partenza, non un risultato.

| Supporto | Dimensione iniziale |
|---|---:|
| HDD | 4 MiB |
| HDD SAS | 1–2 MiB |
| SSD SATA | 512 KiB |
| NVMe | 256 KiB |
| RAM disk | 64 KiB |

Il profilo del supporto è già misurato alla creazione (`hfs_device_profile`), quindi il valore si può scegliere al montaggio
senza nuovi campi; la dimensione effettiva di ogni regione è però scritta nella voce, e non si deduce dal supporto.

## 4. Misura: perdita di deduplica dopo una modifica piccola

Strumento: `tools/test/region_dedup.cpp` (FastCDC con i parametri del demone: 512 B / 4 KiB / 32 KiB). 64 MiB presi dal corpus
rappresentativo, 24 posizioni casuali per modifica. «Da riscrivere» = byte del file nuovo coperti da chunk assenti nel file
vecchio. «Regioni» = regioni cambiate / regioni totali. Misura del pianificatore, non di un volume.

Varianti di confine:
- **A** taglio continuo su tutto il file (riferimento, nessuna regione);
- **B** regioni a offset fissi, il taglio riparte a ogni confine;
- **C** una regione si chiude al primo confine di chunk dopo R byte dalla precedente;
- **D** una regione si chiude su un chunk il cui hash ha i bit bassi a zero (minimo R/2, massimo 2R): confini decisi dal contenuto.

Inserimento di 1 byte (con 16 byte il risultato è identico entro l'1%):

| Var | R | Da riscrivere | % del file | Regioni cambiate / totali |
|---|---:|---:|---:|---:|
| A | – | 5.765 B | 0,009% | – |
| B | 64 KiB | 3,69 MB | 5,50% | 512 / 1025 |
| B | 256 KiB | 930 KB | 1,39% | 129 / 257 |
| B | 1 MiB | 234 KB | 0,35% | 33 / 65 |
| B | 4 MiB | 64 KB | 0,10% | 9 / 17 |
| C | 64 KiB … 4 MiB | 5.765 B | 0,009% | 1,0 / 986 … 16 |
| D | 64 KiB … 4 MiB | 5.765 B | 0,009% | 1,0–1,2 / 755 … 9 |

Inserimento di 4 KiB: B perde da 7,5% (64 KiB) a 0,13% (4 MiB) del file; C e D restano a 12.256 B (0,018%), con 4–21 regioni cambiate per C e 1,3–1,9 per D.
Sovrascrittura di 4 KiB sul posto: tutte le varianti riscrivono 13–16 KB (0,02%) e cambiano una regione (C da 1 a 2,3 con R piccolo).

**Cosa ne segue.**
1. Con confini a offset fissi (B) un inserimento sposta il contenuto di **metà delle regioni** (in media quelle dopo il punto
   di modifica) e la deduplica per regione si perde; il costo scende solo ingrandendo R. Questo non si vede nelle sovrascritture sul posto.
2. I confini decisi dal contenuto (D) tengono la perdita al livello del taglio continuo e cambiano 1–2 regioni anche per inserimenti
   di 4 KiB. C è quasi altrettanto buono per 1–16 byte ma con 4 KiB cambia da 4 a 21 regioni, perché la catena «primo confine dopo R byte» si
   risincronizza in modo meno prevedibile.
3. Conseguenza di progetto: la mappa **non deve assumere regioni a offset multipli di R**. Le voci hanno offset e lunghezza espliciti
   (come sopra) così il demone può usare D. Una mappa a indice implicito `offset / R` renderebbe permanente la perdita di B.
4. Limite della misura: i file reali di solito non ricevono inserimenti nel mezzo, ma vengono riscritti per intero tramite un file
   temporaneo e poi rinominati (sul punto ha insistito l'utente). Il caso che la mappa deve proteggere è la sovrascrittura sul posto di
   database e immagini VM, dove tutte le varianti sono uguali; D costa solo la complessità di calcolare i confini.

## 5. RAW basta per gli incomprimibili?

Sì per la deduplica: un chunk RAW si condivide come uno compresso e non richiede nuovi tipi. Ha però un costo per chunk (voce
nell'albero e riferimento da 12 byte ogni ~4 KiB) che per dati incomprimibili e non duplicati non rende nulla. Proposta: la
regione `RAWREF` solo se la deduplica ha trovato duplicati; altrimenti la regione resta `PLAIN`. La scelta spetta al demone,
non al kernel.

## 6. Decisioni aperte (da chiudere prima di R-F33)

- Valore di R per supporto: la tabella sopra va verificata con la latenza P99 della prima modifica (R-F33) e con la lettura
  parallela (R-F46); la misura qui sopra non dice nulla sulla latenza.
- Se la conversione `PACKED intero → regioni` si fa con il confine D (rimappando i chunk esistenti) o riscrivendo; la prima evita
  di toccare i dati.
- Interazione con le campate dell'archiviazione in corso (elementi STAGE): si propone che finiscano come regioni `PACKED`.
- Chi riduce la regione dopo modifiche frequenti (R-F34) e con quale isteresi: usa il classificatore di R-F32a, con la
  regione come unità del segnale e il costo del ripristino proporzionale alla regione e non al file.

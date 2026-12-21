# HyperFS | Roadmap tecnica F28–F45 per Claude Code

**Base di riferimento** — F27, archivio `hiper(3).zip`, 21 dicembre 2026. La numerazione delle release seguenti è proposta. Se il repository è più avanti, verifica quali obiettivi sono già coperti e conserva le modifiche locali.

## Primo incarico

Parti dalla F28. Leggi `CLAUDE.md`, `docs/04-stato-sviluppo.md` e `docs/06-foglia-packed.md` nella radice di HyperFS. Individua il percorso di compilazione in `user/CMakeLists.txt`. Riproduci il difetto con un test permanente, correggilo e riesegui la suite. Prima di intervenire sul formato persistente completa la verifica F28–F31. Per ogni fase consegna una modifica isolabile, test, comandi effettivamente eseguiti, risultati e limiti residui. Se il difetto è già corretto, verifica che il test copra anche il caso di confine.

Esegui le prove del modulo su immagini sacrificabili in VM, includendo il kernel di debug con KASAN e lockdep quando disponibile. Mantieni intatti i volumi reali. Distingui sempre test eseguiti, risultati storici, simulazioni e obiettivi.

## Architettura da preservare

- La scrittura ordinaria nasce PLAIN. Il kernel gestisce I/O, checksum, transazioni, quote, snapshot e coerenza dei riferimenti. Il demone propone ottimizzazioni differite entro un budget di risorse.
- Mantieni separati blocchi fisici da 4 KiB, chunk a contenuto variabile FastCDC e regioni logiche modificabili indipendentemente. Il file resta uno spazio continuo di offset. Nessuna copia finale per unire le regioni.
- Conserva un indice globale di contenuti entro il dominio di condivisione autorizzato. Più dizionari Zstd possono coesistere. Un cambio di codifica conserva l'identità logica del chunk.
- Re-Pair condivide sequenze esatte di riferimenti. La clusterizzazione cerca campioni che si comprimono bene insieme. Mt-KaHyPar raggruppa elementi con relazioni di condivisione e coaccesso. Valuta questi obiettivi separatamente.
- Prima della sostituzione atomica, il kernel verifica generazione, copertura e contenuto. Una proposta obsoleta va scartata. Lo stato precedente resta recuperabile fino al commit.

## 0.2 | Stabilità e misure iniziali

### F28 — Correggere il doppio conteggio di Re-Pair in simulazione

In `user/daemon/seqdedup.hpp`, funzione `seq_run()`, l'ultimo file di un lotto può aprire quello successivo. In simulazione si rileggono i riferimenti originali e si sottrae due volte il guadagno sul file condiviso. La sottrazione unsigned può andare sotto zero. Il difetto riprodotto riguarda il rapporto di simulazione. La prova non indica corruzione del volume.

**Regressione da aggiungere a `tools/test/daemon_unittest.cpp`** — Simula tre inode distinti con generazione stabile. Ciascuno espone gli stessi 80 riferimenti diretti, ID da 1 a 80 in ordine, lunghezza 4096 byte. Nessuna sequenza preesistente. Imposta `apply=false` e varia `batch_refs`.

| Riferimenti per lotto | Lotti | Iniziali | Finali osservati in F27 | Guadagno stimato F27 |
|---:|---:|---:|---:|---:|
| 240 | 1 | 240 | 3 | 1.820 B |
| 160 | 2 | 240 | 18.446.744.073.709.551.540 | 1.744 B |

Il risultato precedente è stato riprodotto in user space con un controllo simulato. Per entrambi i casi punta a tre riferimenti finali e un nodo condiviso. Nel modello attuale il risparmio netto è (240 − 3) × 12 − (64 + 80 × 12) = 1.820 B.

Trasferisci al lotto successivo la rappresentazione simulata del file sovrapposto e le definizioni virtuali necessarie al riuso. Separa gli identificativi temporanei da quelli persistenti. Conta ogni nuovo nodo una sola volta. Se il budget impedisce una simulazione fedele, segnala il risultato parziale. Saturare il contatore a zero nasconderebbe il difetto.

**Verifica** — Controlla contenuto espanso, assenza di scritture in simulazione, contatori e costo netto. Aggiungi file unici, copie parziali, sequenze già presenti, file troppo grandi, fallimenti parziali e lotti da un file. Su due immagini identiche confronta simulazione e applicazione a parità di numero di passate. Distingui operazioni pianificate da operazioni riuscite.

### F29 — Limitare la RAM dell'intero demone

Il budget F27 di 256 MiB riguarda il pianificatore per lotto. `file_refs()` in `user/lib/hyperfs_ctl.hpp` accumula pagine da 4096 riferimenti in un vettore. In `seq_run()` crescono anche `ents`, `ent_of`, `top_seqs` e la cache delle sequenze.

Introduci un lettore paginato con controllo di generazione, indici a finestre, cache con espulsione e budget condiviso fra le attività. Prevedi elaborazione a finestre anche per file singoli oltre soglia. Se un file viene rinviato, registra motivo e condizioni di ripresa.

**Verifica** — Misura RSS totale, picco incrementale, riferimenti al secondo e copertura con budget diversi, molti inode e un file oltre soglia. Il test F27 da 494.588 riferimenti ha riportato circa 27 MiB di incremento di picco. Questo dato riguarda una singola esecuzione del pianificatore.

### F30 — Scrubbing online

Scansiona a passi riprendibili metadati, chunk, dizionari, sequenze e riferimenti degli snapshot. Usa una vista coerente o verifica le generazioni prima di segnalare anomalie. Distingui errori di lettura, checksum e incoerenze logiche. In assenza di copia verificata registra il danno e preserva le evidenze.

**Verifica** — Inietta errori noti su copie di immagini. Controlla rilevamento, interruzione, ripresa e assenza di falsi positivi durante modifiche concorrenti.

### F31 — Regressioni e benchmark iniziali

Automatizza prove al 95%, 99% e 100% di occupazione, snapshot, cancellazioni, mmap, quote, compattazione e crash con riordino delle scritture. Dopo il recupero confronta i dati garantiti durevoli con un modello esterno, esegui fsck ed esportazione. Registra semi, commit, versioni, configurazione e log. Avvia un test di durata di 72 ore su VM dedicata. Misura da subito PLAIN e PACKED separatamente.

## 0.3 | Regioni indipendenti

### F32 — Mappa delle regioni

F27 usa campate per costruire PACKED, ma la prima modifica può ancora richiedere il ripristino dell'intero file. Progetta una mappa ordinata per offset con lunghezza, rappresentazione, generazione e riferimenti. Distingui buchi, dati PLAIN e dati PACKED. Valuta se il codec RAW esistente basti per i contenuti incomprimibili.

Definisci prima invarianti, flag di incompatibilità, lettura dei vecchi volumi, recupero, supporto fsck ed export. Evita conversioni implicite irreversibili. Confronta taglio FastCDC ai confini con mantenimento dello stato di scansione e punti di risincronizzazione. Misura la perdita di deduplica dopo inserimenti di pochi byte.

| Supporto | Dimensione iniziale da provare |
|---|---:|
| HDD | 4 MiB |
| HDD SAS | 1–2 MiB |
| SSD SATA | 512 KiB |
| NVMe | 256 KiB |
| RAM disk | 64 KiB |

### F33 — Ripristino parziale

Converti solo le regioni toccate. Gestisci scritture a cavallo dei confini, truncate, estensione con buchi, mmap condiviso, fsync, snapshot ed ENOSPC. Prenota dati e metadati prima di cambiare i riferimenti.

**Verifica** — Modifica 4 KiB interni e poi a cavallo di due regioni in un file PACKED da 10 GiB. Conta byte letti, decompressi e riscritti. Verifica che le regioni estranee conservino i riferimenti e che lo snapshot mantenga il contenuto originale. Ripeti con crash in ogni passaggio.

### F34 — Divisione e fusione adattive

Riduci la dimensione delle regioni modificate spesso. Unisci regioni contigue stabili quando il beneficio supera costo di riscrittura e metadati. Introduci isteresi e intervallo minimo tra conversioni. Verifica l'assenza di oscillazioni con carichi alternati e misura la latenza P99 della prima modifica.

## 0.4 | Esperimento di clusterizzazione

In F27 `user/daemon/groups.cpp` offre Mt-KaHyPar con obiettivo KM1 e un partizionatore interno. Il percorso automatico in `dicttrain.hpp` usa `res::partition()` in `resources.hpp`, basato su tipologia e dimensioni. Conserva questo percorso come riferimento. Registra sempre il motore realmente usato, anche in caso di ripiego.

### F35 — Caratteristiche dei chunk

Campiona chunk univoci e misura separatamente la frequenza di lettura. Prova istogrammi dei byte, n-grammi da 2, 3, 4 e 8 byte con feature hashing, entropia e comprimibilità. Normalizza i vettori e misura il costo per chunk. Confronta con gli sketch già disponibili. Evita di interpretare la distanza numerica tra hash come similarità.

### F36 — MinHash e LSH facoltativi

Usali come preselezione di candidati. Misura quante volte il miglior dizionario, trovato per ricerca esaustiva su un campione, rientra tra i candidati. Mantieni lo stadio solo se il vantaggio in CPU e RAM giustifica il risparmio perso.

### F37 — Confronto tra clusterizzazione e ipergrafo

Implementa MiniBatch Spherical K-Means con centroidi rinormalizzati e similarità coseno. Parti da 16 gruppi, lotti da 8.192 campioni e quattro candidati se il corpus lo permette. Confronta più valori di K e più semi. Per Mt-KaHyPar usa gli stessi campioni, con iperarchi sulle caratteristiche condivise. Varia il vincolo di bilanciamento.

| Variante | Domanda |
|---|---|
| Zstd senza dizionario | Quanto si guadagna già con la sola compressione? |
| Dizionario unico | Quanto vale la specializzazione? |
| Gruppi F27 per tipo e dimensione | Quanto migliora il nuovo metodo sul codice attuale? |
| Mt-KaHyPar | Le caratteristiche condivise predicono una buona compressione? |
| MiniBatch Spherical K-Means | Quanto costa assegnare nuovi chunk ai centroidi? |
| Migliore variante con e senza LSH | La preselezione conviene? |

**Decisione** — A parità di livello Zstd e budget totale per dizionari, scegli sui byte fisici netti a parità di vincoli CPU, RAM e P99. Se il metodo semplice è equivalente, mantienilo. Separa addestramento, selezione e test finale per famiglia di messaggi o periodo. Evita che copie dello stesso allegato compaiano in insiemi diversi.

## 0.5 | Dizionari adattivi

### F38 — Raffinamento tramite compressione reale

Per ogni chunk valuta i dizionari candidati, quello corrente, Zstd semplice e RAW. Scegli la rappresentazione meno costosa includendo i metadati. Riaddestra sui gruppi aggiornati. Mantieni la configurazione migliore e fermati quando il vantaggio marginale è insufficiente. Esegui la prima prova in simulazione.

### F39 — Divisione e fusione dei gruppi

Proponi divisioni per gruppi eterogenei e fusioni per dizionari simili. Calcola il guadagno come byte fisici totali prima meno byte fisici totali dopo, includendo una sola volta chunk univoci, indici, dizionari, spazio morto e blocchi trattenuti dagli snapshot. Registra separatamente lo spazio temporaneo di migrazione. Verifica la stima su immagini reali prima di automatizzare.

### F40 — Ciclo di vita dei dizionari

Usa versioni immutabili, ricompressione progressiva e verifica del contenuto. Rilascia una versione solo quando nessuna vista la usa. Verifica il recupero dopo crash durante creazione, migrazione e rimozione. Misura cache hit, costo di decompressione e degradazione su nuovi dati.

## 0.6 | Località e NUMA

### F41 — Ipergrafo aggregato di coaccesso

Rappresenta regioni o gruppi di chunk come vertici. Pesa gli iperarchi usando byte condivisi e accessi osservati nella stessa finestra temporale. Confronta Mt-KaHyPar con il riordino F18 e con nessun riordino. Usa KM1 come indicatore intermedio. Verifica richieste fisiche, distanza, latenza e byte riscritti anche quando il costo di taglio migliora.

### F42 — Affinità NUMA

Estendi i pool Zstd e le repliche già presenti. Mappa le partizioni sui nodi reali in funzione della topologia rilevata. Confronta affinità disattivata, locale e bilanciata sul server Gentoo EPYC 7543. Misura accessi remoti, attese, RAM delle repliche e throughput con concorrenza crescente. Mantieni un percorso efficiente a nodo singolo.

## 0.7–0.9 | Risorse, integrità e confronto

### F43 — Scheduler adattivo

Definisci profili performance, balanced, archive, mailserver, ssd-endurance e powersave. Limita RAM, CPU, I/O e byte riscritti. Riduci o sospendi le attività quando aumentano la pressione sulla memoria o la latenza delle applicazioni. Riprendi con isteresi. Confronta demone spento, simulazione e applicazione durante lo stesso carico.

### F44 — Ridondanza e riparazione

Proteggi per primi metadati critici, dizionari e chunk ad alta condivisione. Distribuisci le repliche su dispositivi indipendenti quando disponibili. Ripara solo da copie verificate e registra ogni intervento. Prova perdita di un dispositivo, copia danneggiata, copie discordanti e assenza di copie valide. Mantieni backup indipendenti.

### F45 — Benchmark comparativi

Confronta ext4, XFS, Btrfs con Zstd e con deduplicazione differita, OpenZFS con LZ4 e Zstd con e senza deduplica, HyperFS PLAIN e ottimizzato. Tratta NTFS nativo su Windows come confronto separato tra sistemi. Registra hardware, opzioni, cache, RAM, garanzie di durabilità e servizi attivi.

Corpus esteso proposto di 800 GB. Inizia da 100 GB di Maildir reale su copia locale autorizzata. Aggiungi 50 GB di Git, 50 GB di sorgenti kernel, 100 GB di documenti, 100 GB di database, 200 GB di immagini VM, 100 GB di multimedia e 100 GB di dati incomprimibili. Conserva localmente la posta e pubblica soltanto statistiche aggregate.

Misura a T0, 1, 6 e 24 ore e 7 giorni. Ripeti almeno tre volte a cache calda e fredda, distinguendo importazione, fsync, lettura e prima modifica di PACKED. Riporta throughput, IOPS, P50/P95/P99, CPU, picco RSS, energia se misurabile, byte fisici letti e scritti, spazio netto e tempo di recupero. Presenta intervalli e variabilità.

## Traguardi proposti per la 1.0

| Metrica | Obiettivo sperimentale |
|---|---:|
| Throughput sequenziale PLAIN in scrittura rispetto a ext4 | ≥ 90% |
| Throughput sequenziale PLAIN in lettura rispetto a ext4 | ≥ 95% |
| IOPS di scrittura casuale rispetto a ext4 | ≥ 75% |
| Spazio fisico risparmiato su Maildir rispetto a ext4 | ≥ 50% |
| Spazio fisico risparmiato su Maildir rispetto a ZFS Zstd | ≥ 15% |
| Aumento P99 durante ottimizzazione rispetto al demone spento | ≤ 10% |
| Corruzioni o perdite di dati garantiti durevoli nella suite | 0 |

Questi valori sono obiettivi da misurare. Prima della 1.0 documenta compatibilità, migrazione del formato, procedure di recupero e limiti ancora aperti. Il superamento dei test copre soltanto gli scenari eseguiti.

## Formato del rapporto di fine fase

1. Fase, revisione di partenza e ipotesi verificata.
2. File modificati, invarianti e compatibilità.
3. Comandi riproducibili, ambiente e risultati prima e dopo.
4. Test falliti o non eseguiti, motivo e rischio residuo.
5. Aggiornamento di `docs/04-stato-sviluppo.md` e prossimo intervento consigliato.

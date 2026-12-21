# HyperFS | Roadmap tecnica F28–F52 per Claude Code

**Revisione del 21 dicembre 2026 · Base verificata in `hiper(4).zip`**  
Il progetto è arrivato alla fase interna F29. Il prefisso **R-F** distingue le voci di questa roadmap dalle fasi interne. Le due numerazioni coincidono solo in parte. Mantieni i nomi già usati nel repository.

## Stato e priorità per Claude Code

**Primo incarico — R-F29.** Verifica la ripresa della simulazione Re-Pair dopo un risultato parziale per memoria insufficiente. Poi misura la RAM del demone su molti inode e su file singoli oltre il budget. Il difetto di doppio conteggio R-F28 ha già un test permanente superato. Conservane la copertura.

Leggi `CLAUDE.md`, `docs/04-stato-sviluppo.md`, `docs/06-foglia-packed.md` e `docs/07-roadmap-F28-F45.md` nella radice di HyperFS. Confronta il codice con questa revisione prima di intervenire. In particolare, la tabella di stato interna indica ancora R-F29 da fare, mentre il codice ne implementa già una parte. Compila tramite le definizioni in `user/CMakeLists.txt` e separa le modifiche per obiettivo.

| Roadmap | Stato in hiper(4) | Prossima verifica |
|---|---|---|
| R-F28 | Completata in user space | Mantenere il confronto tra simulazione e applicazione |
| R-F29 | Parziale, budget RSS e lettura paginata presenti | Ripresa dopo risultato parziale e consumo massimo con molti inode |
| R-F30 | Scrubbing fisico presente nella F28 interna | Verifica logica e ripresa persistente |
| R-F31 | Suite VM disponibile | Modello esterno, durata di 72 ore e baseline PLAIN/PACKED |
| R-F32a e R-F32–R-F43 | Evoluzioni proposte, alcune primitive già disponibili | Separare politica, regioni, codifica e posizionamento |
| R-F44 | F29 interna con DUPMETA su un dispositivo | Decisione sul formato oltre 16 TiB e protezione dei dati |
| R-F45 | Confronto da eseguire | Misurare prima lo stato attuale e poi ripetere dopo R-F52 |
| R-F46–R-F52 | Percorso PACKED invariato rispetto a F27 | Anticipare il prototipo R-F46 appena disponibile la baseline R-F31 |

**Due percorsi indipendenti.** Sul ramo prestazioni, mantieni invariato il formato PACKED e misura l'effetto del parallelismo intra-file. Sul ramo formato, definisci la compatibilità di DUPMETA prima di introdurre nuovi riferimenti persistenti per le regioni. Un cambiamento di formato non è necessario per misurare la decompressione parallela.

**Provenienza delle verifiche.** La suite `hyperfd-unittest` ricompilata con il partizionatore interno ha restituito `UNITTEST_OK`. Il caso di scala ha prodotto 123.489 riferimenti da 494.588, 4.824 nodi, 1,48 s e circa 27 MiB di incremento del picco RSS. È una misura del pianificatore. I risultati kernel e VM sotto riportati provengono dai rapporti dell'archivio e restano da replicare.

**Altra correzione già presente.** Il demone rinvia il riordino di avvio in caso di `EBUSY` o `ESTALE` durante SWAP_LEAF. Mantieni `test_layout_deferred` e la prova VM di lancio concorrente. Il rapporto indica 20 esecuzioni superate, 9 con rinvio.

Esegui le prove del modulo su immagini sacrificabili in VM, includendo il kernel di debug con KASAN e lockdep quando disponibile. Mantieni intatti i volumi reali. Distingui sempre test eseguiti, risultati storici, simulazioni e obiettivi.

## Architettura da preservare

- La scrittura ordinaria nasce PLAIN. Il kernel gestisce I/O, checksum, transazioni, quote, snapshot e coerenza dei riferimenti. Il demone propone ottimizzazioni differite entro un budget di risorse.
- Mantieni separati blocchi fisici da 4 KiB, chunk a contenuto variabile FastCDC e regioni logiche modificabili indipendentemente. Il file resta uno spazio continuo di offset. Nessuna copia finale per unire le regioni.
- Conserva un indice globale di contenuti entro il dominio di condivisione autorizzato. Più dizionari Zstd possono coesistere. Un cambio di codifica conserva l'identità logica del chunk.
- Re-Pair condivide sequenze esatte di riferimenti. La clusterizzazione cerca campioni che si comprimono bene insieme. Mt-KaHyPar raggruppa elementi con relazioni di condivisione e coaccesso. Valuta questi obiettivi separatamente.
- Prima della sostituzione atomica, il kernel verifica generazione, copertura e contenuto. Una proposta obsoleta va scartata. Lo stato precedente resta recuperabile fino al commit.

## Mappa dei livelli di ottimizzazione

La decisione architetturale centrale è separare quattro domande. Quali byte cambiano insieme? Quali sono identici? Quali si comprimono bene con lo stesso dizionario? Quali vengono letti insieme? Per ciascuna serve una misura diversa.

| Livello | Unità e dato in ingresso | Algoritmo o meccanismo | Risultato da verificare |
|---|---|---|---|
| L0 — Integrità | Blocchi, inode, snapshot | Transazioni, checksum, prenotazioni, verifica generazione | Letture coerenti anche dopo crash |
| L1 — Osservazione | Operazioni applicative per inode e regione | Contatori a finestre, EWMA, istogrammi di distanza | Frequenza, casualità e costo senza contare il demone |
| L2 — Politica | Stato L1 e prezzo delle risorse | Decadimento, isteresi, attesa crescente, beneficio netto | Conservare, convertire, dividere o rinviare |
| L3 — Regioni | Intervalli di offset logici | Mappa ordinata, divisione e fusione | Modifiche locali a costo limitato |
| L4 — Identità | Byte della regione | FastCDC, BLAKE3, confronto dei byte, contatori | Un contenuto condiviso dove consentito |
| L5 — Codifica | Campione di chunk univoci | Sketch, clustering, Zstd oppure RAW | Riduzione netta su dati esclusi dal training |
| L6 — Sequenze | Liste di riferimenti | Re-Pair incrementale, DAG di sequenze | Meno metadati a parità di contenuto espanso |
| L7 — Posizione | Accessi congiunti e dispositivi | Mt-KaHyPar, compattazione, riordino per offset | Meno attese e richieste fisiche |
| L8 — Lettura | Intervallo richiesto e cache | Readahead, I/O asincrono, decompressione parallela, riuso | Più byte utili al secondo anche con un lettore |
| L9 — Risorse | Latenza, RAM, CPU, pressione I/O | Limiti, code prioritarie, regolazione adattiva NUMA | Protezione della latenza applicativa |

**Scrittura normale.** L0 e L3 gestiscono la modifica. L1 registra il costo con lavoro limitato. Una scrittura su PACKED richiede il ripristino necessario alla correttezza, indipendentemente dal punteggio. Il costo decide quanto estendere la conversione e quando riarchiviare.

**Ottimizzazione differita.** L9 concede risorse. L2 seleziona regioni stabili. L4 identifica i duplicati, L5 codifica i nuovi contenuti e L6 comprime le liste di riferimenti. L7 decide eventuali spostamenti separatamente. L0 pubblica solo modifiche verificate.

**Lettura.** L8 consulta mappa, sequenze e indice dei chunk esistenti, carica il dizionario già indicato e ricostruisce i byte richiesti. Addestramento, partizionamento e ricerca del miglior dizionario restano fuori da questo percorso.

### Ordine di lavoro consigliato

| Percorso | Dipendenze | Prima decisione sperimentale |
|---|---|---|
| Stabilità | R-F28–R-F31 | I contatori e la telemetria sono affidabili? |
| Lettura NVMe | R-F31 → R-F46 → R-F47 → R-F48/R-F49 → R-F50 → R-F51 → R-F52 | Un solo lettore satura più core e migliora il throughput? |
| Modifica parziale | R-F31 → R-F32a → R-F32–R-F34 | Quanti byte costa realmente una modifica di 4 KiB? |
| Compressione | R-F35–R-F37 su campioni offline → R-F38–R-F40 sul volume | Quale metodo vince a parità di memoria e CPU? |
| Posizione e risorse | R-F41–R-F43 più misure R-F46–R-F51 | Il riordino vale le scritture aggiuntive? |
| Validazione | R-F44–R-F45, ripetere R-F45 dopo R-F52 | Il guadagno resta con snapshot e traffico concorrente? |

I numeri identificano gli interventi. Dopo R-F31 conviene anticipare il prototipo R-F46 sul formato PACKED già disponibile. Questo isola il vantaggio della decompressione parallela prima di cambiare il formato sul disco. R-F45 fornisce il confronto funzionale, R-F52 misura la saturazione e il costo per core.

## 0.2 | Stabilità e misure iniziali

### R-F28 — Re-Pair in simulazione · completata

Il vecchio errore conteggiava due volte il file condiviso da lotti adiacenti. In `user/daemon/seqdedup.hpp` lo stato `SeqSim` conserva file simulati e sequenze con identificatori temporanei. Mantieni `test_seqrun_dryrun()` in `tools/test/daemon_unittest.cpp`.

| Tre file identici di 80 riferimenti | Prima in F27 | Ora in hiper(4) |
|---|---:|---:|
| Lotto da 240, riferimenti finali | 3 | 3 |
| Lotti da 160 sovrapposti, riferimenti finali | 18.446.744.073.709.551.540 | 3 |
| Guadagno stimato con sovrapposizione | 1.744 B | 1.820 B |

Per entrambe le configurazioni il test verifica un solo nodo nuovo e nessuna scrittura simulata. Il guadagno netto atteso è (240 − 3) × 12 − (64 + 80 × 12) = 1.820 B. Nella prova VM documentata, con lotti da 1.300 riferimenti, simulazione e applicazione concordano su 2.826 → 538 riferimenti, 26 operazioni e 19.532 B. Se in ciascun lotto entra un solo file, il pianificatore non riconosce nuove sequenze comuni fra file distinti. Misura questa perdita di copertura prima di ridurre il budget.

### R-F29 — RAM e ripresa del demone · priorità immediata

**Già presente.** `--max-mem` vale 512 MiB per impostazione iniziale e `--seq-mem-mb` vale 256 MiB. Il demone valuta RSS e memoria disponibile, riduce le campate e può rinviare il lavoro. `file_refs_page()` e le finestre di `seq_run()` riducono la necessità di materializzare le liste complete. In simulazione un file grande può essere rinviato se la sua copia virtuale non entra nel budget. Lo stato permanente degli inode può da solo superare il limite.

**Ipotesi da riprodurre prima della modifica.** In `user/daemon/hyperfsd.cpp`, dentro `maybe_seqdedup()`, la firma viene memorizzata con `seq_sig_ = R.deferred ? 0 : sig;`. Se `R.partial` è vero e `R.deferred` è zero, la scansione successiva può saltare gli stessi inode anche quando torna disponibile memoria. Il test esistente verifica il risultato parziale del pianificatore. Estendi la prova alla decisione del demone nel ciclo successivo.

1. Simula tre copie da 80 riferimenti con `batch_refs=160` e `mem_bytes=64` nel test unitario. Verifica esplicitamente le due flag. Nel test del demone usa un budget controllabile e un corpus che superi la soglia senza attivare il rinvio preliminare.
2. Mantieni costanti inode e generazioni. Aumenta la memoria disponibile senza riavviare il processo. Verifica che il ciclo successivo consentito riparta e termini.
3. Se confermato, memorizza la firma conclusiva soltanto per una scansione completa. Tieni separati lo stato incompleto, il motivo del rinvio e la prossima scadenza. Applica un’attesa crescente con limite massimo e anticipa il nuovo tentativo se cresce il budget.
4. Verifica che una scansione completa invariata sia saltata, un risultato parziale venga ripreso e un budget costantemente insufficiente non provochi tentativi continui. Registra eventuali operazioni fallite separatamente dai guadagni realizzati.

**Memoria.** Estendi `tools/vm/run-vm-daemon-mem-test.sh` con molti inode, un file oltre soglia e pressione variabile. Misura RSS esterna, picco per fase, frazione dei file elaborati e motivi di rinvio. Conta stato per inode, indici, sequenze note, dizionari e copie temporanee. Se lo stato permanente eccede il budget, introduci scansione a finestre e rilascio delle voci inattive. Distingui budget operativo da limite rigido nelle opzioni e nei rapporti.

### R-F30 — Scrubbing online · completare la verifica logica

La F28 interna introduce `kmod/scrub.c`, ioctl SCRUB e `hyperfs-ctl scrub`. Il demone offre `--scrub on`, con controllo disattivato di default, periodo di 168 ore e velocità di 20 MiB/s. Verifica superblocchi, tabella snapshot, nodi, dati PLAIN con checksum, chunk PACKED e dizionari. I blocchi non ancora committati possono essere saltati e devono tornare in una passata successiva.

Estendi il controllo alla coerenza dei riferimenti tra file, sequenze, chunk, segmenti, dizionari e snapshot. Confronta con fsck offline su una vista stabile. Salva il cursore con identità del volume, radice e generazione. Se la vista è scaduta, riparti da un punto sicuro senza dichiarare verificati gli intervalli saltati.

**Accettazione.** Su immagini sacrificabili separa errori fisici, checksum errati ed errori logici con checksum valido. Interrompi e riavvia demone e VM durante lo scrub. Controlla copertura, falsi positivi, contatori e P99 sotto scrittura concorrente. Ripara solo da una copia valida e verificata secondo R-F44.

### R-F31 — Regressioni e benchmark iniziali · parziale

Automatizza prove al 95%, 99% e 100% di occupazione, snapshot, cancellazioni, mmap, quote, compattazione e crash con riordino delle scritture. Dopo il recupero confronta i dati garantiti durevoli con un modello esterno, esegui fsck ed esportazione. Registra semi, commit, versioni, configurazione e log. Avvia un test di durata di 72 ore su VM dedicata. Misura da subito PLAIN e PACKED separatamente.

## 0.3 | Regioni indipendenti

### R-F32a — Classificatore e costo delle conversioni

**Punto di partenza.** In F27 `user/daemon/policy.hpp` usa periodi inattivi, una finestra di accessi, una soglia di ripristino e un intervallo di attesa. Il filtro dei tipi ammessi e quello di `maybe_train()` in `hyperfsd.cpp` vanno riesaminati insieme. Una classificazione persistente come file caldo non deve impedire per sempre la rivalutazione. Prima registra le decisioni in simulazione per inode. Estendi alle regioni appena disponibile R-F32.

**Telemetria.** Registra conteggi e byte di read, write, append, overwrite, fsync, accessi mmap osservabili, cache miss, decompressioni e conversioni. Separa domanda applicativa, letture anticipate, backup identificabili, scrubbing e attività del demone. Un evento di readahead non equivale a una lettura casuale dell'applicazione. Per mmap indica esplicitamente cosa resta invisibile quando la pagina è già residente.

Per ogni flusso di accesso confronta l'offset con la fine della precedente operazione dello stesso tipo. Conserva un istogramma delle distanze con una classe sequenziale e classi logaritmiche per i salti. Distingui thread o flussi intercalati quando possibile. Due scansioni lineari concorrenti possono sembrare casuali se si osserva solo l'ultimo offset globale. Raccogli sia operazioni al secondo sia quote percentuali. Un singolo salto su una singola lettura non basta a classificare il file.

| Segnale | Interpretazione | Azione candidata |
|---|---|---|
| Scritture casuali ripetute e fsync | Elevato rischio di nuova modifica | PLAIN per la zona interessata, estensione all'inode se il fenomeno è diffuso |
| Letture casuali servite dalla cache | Costo di decodifica basso | Conservare PACKED se la latenza lo consente |
| Letture casuali con molti byte decompressi inutilmente | Amplificazione elevata | Ridurre il frame nelle future codifiche o ripristinare la regione |
| Append sequenziale | Crescita in coda | Coda PLAIN e prefisso stabile candidato PACKED |
| Molte letture lineari | Potenziale vantaggio della compressione | Provare L8 prima del ripristino |
| Inattività prolungata | Rischio di modifica in calo | Rivalutare anche database e immagini VM |

**Costo e memoria storica.** Mantieni una componente rapida per il carico recente, una lenta per le conversioni premature e una iniziale legata al tipo. Come esperimento usa emivite di 15 minuti, 24 ore e 7 giorni per la componente iniziale di database e VM. Per ogni componente aggiorna il valore soltanto quando serve con la formula seguente.

```text
P_nuova = P_precedente × 2^(-tempo_trascorso / emivita) + costo_evento
```

Assegna il costo iniziale una volta per identità stabile dell'inode. Non ricaricarlo a ogni scansione o riavvio. Registra il tempo dell'ultimo aggiornamento, distingui inode riutilizzati e limita gli effetti di salti dell'orologio. Aggrega gli eventi frequenti per finestra. Una spesa dieci volte maggiore a parità di numero di operazioni deve pesare di più.

Per confrontare PLAIN e PACKED su un orizzonte H, converti le grandezze in una stessa unità convenzionale, per esempio millisecondi equivalenti. Calibra il valore del GiB occupato per ora e i costi per millisecondo CPU, byte fisico letto o scritto e attesa applicativa. Tieni il limite P99 come vincolo separato. Evita di conteggiare due volte le stesse risorse.

```text
V = valore_spazio_liberato(H) + risparmio_letture_atteso(H)
    − costo_conversione − probabilità_modifica(H) × costo_ripristino
    − penalità_conversioni_premature
```

Stima inizialmente la probabilità di almeno una modifica da frequenza recente e tipo. Per un primo modello di Poisson usa 1 − exp(−λH), con λ e H in unità coerenti. Verifica la calibrazione sui carichi a raffiche. Usa la componente rapida e quella di tipo per stimare il rischio, riservando la penalità lenta agli errori di previsione. Applica la conversione solo se V supera il margine di ingresso. Sotto una soglia inferiore valuta il ritorno PLAIN. Nella fascia intermedia conserva lo stato.

**Esempio puramente illustrativo.** Spazio e letture valgono 150 unità, conversione 40, ripristino 200 e penalità storica 20. Con rischio dell'80% V vale −70. Con rischio del 10% V sale a +70. A parità di contenuto cambia la decisione perché è cambiata la probabilità di riuso in scrittura.

Dopo una conversione annullata troppo presto, aumenta il tempo di attesa con un limite massimo. Prova 1 h, 4 h, 16 h, 64 h, fino a 30 giorni. Riduci la penalità dopo un periodo stabile. Un fallimento locale pesa soprattutto sulla regione. Aumenta il costo per l'intero inode quando le modifiche sono distribuite.

**Database e VM.** Mantieni PLAIN le immagini VM in uso e quelle avviate regolarmente, qualunque sia il filesystem guest. Per le immagini inattive prova una finestra iniziale di 30–60 giorni, configurabile. Un descrittore aperto in scrittura o un mapping scrivibile attivo blocca nuove archiviazioni. In assenza di segnali affidabili considera lo stato incerto. L'host può osservare aperture e I/O, senza dedurre con certezza l'accensione da un solo contatore. Nessun protocollo guest richiesto. Per un database chiuso e inattivo applica lo stesso principio di rivalutazione. Alla riattivazione leggi PACKED su richiesta e ripristina le regioni modificate. Se la scrittura persiste, espandi progressivamente PLAIN. Rispetta eventuali esclusioni esplicite dell'amministratore.

**Test con tempo simulato.** Esegui tracce di database attivo, database chiuso per 90 giorni, VM aperta ma inattiva, VM spenta, singola riaccensione, riaccensioni giornaliere, due lettori sequenziali intercalati e scritture concentrate sull'1% del file. Registra decisione, motivazione, costo previsto e consuntivo. Verifica decadimento dopo riavvio, assenza di oscillazioni e rispetto delle esclusioni.

### R-F32 — Mappa delle regioni

F27 usa campate per costruire PACKED, ma la prima modifica può ancora richiedere il ripristino dell'intero file. Progetta una mappa ordinata per offset con lunghezza, rappresentazione, generazione e riferimenti. Distingui buchi, dati PLAIN e dati PACKED. Valuta se il codec RAW esistente basti per i contenuti incomprimibili.

Definisci prima invarianti, flag di incompatibilità, lettura dei vecchi volumi, recupero, supporto fsck ed export. Evita conversioni implicite irreversibili. Confronta taglio FastCDC ai confini con mantenimento dello stato di scansione e punti di risincronizzazione. Misura la perdita di deduplica dopo inserimenti di pochi byte.

| Supporto | Dimensione iniziale da provare |
|---|---:|
| HDD | 4 MiB |
| HDD SAS | 1–2 MiB |
| SSD SATA | 512 KiB |
| NVMe | 256 KiB |
| RAM disk | 64 KiB |

### R-F33 — Ripristino parziale

Converti solo le regioni toccate. Gestisci scritture a cavallo dei confini, truncate, estensione con buchi, mmap condiviso, fsync, snapshot ed ENOSPC. Prenota dati e metadati prima di cambiare i riferimenti.

**Verifica** — Modifica 4 KiB interni e poi a cavallo di due regioni in un file PACKED da 10 GiB. Conta byte letti, decompressi e riscritti. Verifica che le regioni estranee conservino i riferimenti e che lo snapshot mantenga il contenuto originale. Ripeti con crash in ogni passaggio.

### R-F34 — Divisione e fusione adattive

Riduci la dimensione delle regioni modificate spesso. Unisci regioni contigue stabili quando il beneficio supera costo di riscrittura e metadati. Introduci isteresi e intervallo minimo tra conversioni. Verifica l'assenza di oscillazioni con carichi alternati e misura la latenza P99 della prima modifica.

## 0.4 | Esperimento di clusterizzazione

In F27 `user/daemon/groups.cpp` offre Mt-KaHyPar con obiettivo KM1 e un partizionatore interno. Il percorso automatico in `dicttrain.hpp` usa `res::partition()` in `resources.hpp`, basato su tipologia e dimensioni. Conserva questo percorso come riferimento. Registra sempre il motore realmente usato, anche in caso di ripiego.

### R-F35 — Caratteristiche dei chunk

Campiona chunk univoci e misura separatamente la frequenza di lettura. Prova istogrammi dei byte, n-grammi da 2, 3, 4 e 8 byte con feature hashing, entropia e comprimibilità. Normalizza i vettori e misura il costo per chunk. Confronta con gli sketch già disponibili. Evita di interpretare la distanza numerica tra hash come similarità.

### R-F36 — MinHash e LSH facoltativi

Usali come preselezione di candidati. Misura quante volte il miglior dizionario, trovato per ricerca esaustiva su un campione, rientra tra i candidati. Mantieni lo stadio solo se il vantaggio in CPU e RAM giustifica il risparmio perso.

### R-F37 — Confronto tra clusterizzazione e ipergrafo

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

### R-F38 — Raffinamento tramite compressione reale

Per ogni chunk valuta i dizionari candidati, quello corrente, Zstd semplice e RAW. Scegli la rappresentazione meno costosa includendo i metadati. Riaddestra sui gruppi aggiornati. Mantieni la configurazione migliore e fermati quando il vantaggio marginale è insufficiente. Esegui la prima prova in simulazione.

### R-F39 — Divisione e fusione dei gruppi

Proponi divisioni per gruppi eterogenei e fusioni per dizionari simili. Calcola il guadagno come byte fisici totali prima meno byte fisici totali dopo, includendo una sola volta chunk univoci, indici, dizionari, spazio morto e blocchi trattenuti dagli snapshot. Registra separatamente lo spazio temporaneo di migrazione. Verifica la stima su immagini reali prima di automatizzare.

### R-F40 — Ciclo di vita dei dizionari

Usa versioni immutabili, ricompressione progressiva e verifica del contenuto. Rilascia una versione solo quando nessuna vista la usa. Verifica il recupero dopo crash durante creazione, migrazione e rimozione. Misura cache hit, costo di decompressione e degradazione su nuovi dati.

## 0.6 | Località e NUMA

### R-F41 — Ipergrafo aggregato di coaccesso

Rappresenta regioni o gruppi di chunk come vertici. Pesa gli iperarchi usando byte condivisi e accessi osservati nella stessa finestra temporale. Confronta Mt-KaHyPar con il riordino F18 e con nessun riordino. Usa KM1 come indicatore intermedio. Verifica richieste fisiche, distanza, latenza e byte riscritti anche quando il costo di taglio migliora.

### R-F42 — Affinità NUMA

Estendi i pool Zstd e le repliche già presenti. Mappa le partizioni sui nodi reali in funzione della topologia rilevata. Confronta affinità disattivata, locale e bilanciata sul server Gentoo EPYC 7543. Misura accessi remoti, attese, RAM delle repliche e throughput con concorrenza crescente. Mantieni un percorso efficiente a nodo singolo.

## 0.7–0.9 | Risorse, integrità e confronto

### R-F43 — Scheduler adattivo

Definisci profili performance, balanced, archive, mailserver, ssd-endurance e powersave. Limita RAM, CPU, I/O e byte riscritti. Riduci o sospendi le attività quando aumentano la pressione sulla memoria o la latenza delle applicazioni. Riprendi con isteresi. Confronta demone spento, simulazione e applicazione durante lo stesso carico.

### R-F44 — Ridondanza e riparazione · decisione sul formato

**F29 interna già presente.** `mkfs.hyperfs --dup-meta` e `hyperfs-import --dup-meta` creano due copie dei nodi del B-tree e della tabella snapshot in posizioni distanti dello stesso disco. Il flag incompatibile DUPMETA si seleziona alla creazione. `kmod/dup.c` gestisce la copia secondaria. In sola lettura la correzione resta in memoria. Lo scrub può riparare una copia danneggiata dai metadati validi. I blocchi dati e la perdita del dispositivo restano scoperti.

Il rapporto VM indica 342 blocchi aggiuntivi su 26.103, circa 1,3% per quel corpus. Misura separatamente costo dei commit, scritture fisiche, P99 e spazio a volume quasi pieno. Replica `tools/vm/run-vm-dup-test.sh` con primario guasto, secondario guasto, entrambe le copie danneggiate e snapshot attivi.

**Vincolo.** Il riferimento persistente contiene due indirizzi da 32 bit. Con blocchi da 4 KiB il limite teorico di DUPMETA è 16 TiB. Verifica il controllo del limite in creazione, importazione e montaggio. Il limite riguarda la codifica dei riferimenti doppi.

| Alternativa da prototipare | Vantaggio | Costo da misurare |
|---|---|---|
| Coppia da 48 bit per indirizzo | 12 byte senza padding, indirizzamento teorico di 1 EiB per copia | Serializzazione, allineamento e minore numero di figli per nodo |
| Coppia da 64 bit per indirizzo | Formato diretto e facilmente estensibile | 16 byte per riferimento e impatto sull’altezza del B-tree |
| Indirizzo primario e mappa separata | Limita i cambiamenti ai puntatori dell’albero | Lookup, protezione della mappa e recupero della radice |

Prima di scegliere, prova codifica e decodifica ai confini di 2^32 blocchi, con immagini sparse ove possibile. Documenta bit incompatibile, lettura dei vecchi volumi, migrazione mediante copia verificata, fsck, export e rollback. Non convertire implicitamente i volumi esistenti.

**Estensione successiva.**

Proteggi per primi metadati critici, dizionari e chunk ad alta condivisione. Distribuisci le repliche su dispositivi indipendenti quando disponibili. Ripara solo da copie verificate e registra ogni intervento. Prova perdita di un dispositivo, copia danneggiata, copie discordanti e assenza di copie valide. Mantieni backup indipendenti.

### R-F45 — Benchmark comparativi

Confronta ext4, XFS, Btrfs con Zstd e con deduplicazione differita, OpenZFS con LZ4 e Zstd con e senza deduplica, HyperFS PLAIN e ottimizzato. Tratta NTFS nativo su Windows come confronto separato tra sistemi. Registra hardware, opzioni, cache, RAM, garanzie di durabilità e servizi attivi.

Corpus esteso proposto di 800 GB. Inizia da 100 GB di Maildir reale su copia locale autorizzata. Aggiungi 50 GB di Git, 50 GB di sorgenti kernel, 100 GB di documenti, 100 GB di database, 200 GB di immagini VM, 100 GB di multimedia e 100 GB di dati incomprimibili. Conserva localmente la posta e pubblica soltanto statistiche aggregate.

Misura a T0, 1, 6 e 24 ore e 7 giorni. Ripeti almeno tre volte a cache calda e fredda, distinguendo importazione, fsync, lettura e prima modifica di PACKED. Riporta throughput, IOPS, P50/P95/P99, CPU, picco RSS, energia se misurabile, byte fisici letti e scritti, spazio netto e tempo di recupero. Presenta intervalli e variabilità.

## R-F46–R-F52 | Lettura parallela di un singolo file

**Ipotesi da verificare.** Un lettore sequenziale può consumare più byte logici di quanti l'NVMe ne trasferisca fisicamente se le letture risparmiate compensano decompressione, metadati, copie e attese. Isola tre misure distinte. La prima è il limite del dispositivo, la seconda è il limite del decoder su input residente e la terza è il throughput visto dall'applicazione.

In `hiper(4).zip`, `kmod/packed.c` è invariato rispetto a F27 e dispone di più workspace Zstd. `hfs_packed_readahead()` crea però una sola `pcache` e chiama `packed_fill()` in un ciclo sui folio. Il pool permette concorrenza fra chiamanti. Serve distribuire anche il lavoro generato da un unico flusso. Il contatore `ST_DISK_READS` viene incrementato da `packed_fill()` per folio completato. Misura le richieste fisiche anche al livello blocchi.

### Granularità da variare indipendentemente

| Unità | Punto di partenza | Cosa controlla |
|---|---|---|
| Blocco HyperFS | 4 KiB in F27 | Allocazione e contabilità |
| Chunk FastCDC | Media sperimentale 4 KiB, massimo 64 KiB nel formato F27 | Riconoscimento di contenuti duplicati |
| Frame Zstd | Un chunk compresso indipendente nel primo prototipo | Minima unità da decodificare per un cache miss |
| Regione | 64 KiB–4 MiB secondo carico e supporto | Raggio di una modifica |
| Lotto di lavoro | 64, 256, 512 KiB o 1 MiB logici | Costo di accodamento e bilanciamento CPU |
| Finestra di lettura | 1, 4, 8, 16 o 32 MiB logici | Anticipo, parallelismo e memoria impegnata |
| Richiesta al dispositivo | Run fisicamente contigua entro i limiti della coda | Numero di BIO e profondità della coda |

**Esempio.** Una finestra logica da 32 MiB contiene circa 8.192 chunk da 4 KiB medi. Con lotti da 512 KiB genera circa 64 lavori CPU, eseguibili per esempio da 8 worker che prelevano il lotto successivo quando terminano. Con compressione 2:1 si leggono idealmente 16 MiB di payload. La finestra è un massimo e può essere alimentata progressivamente. Non attendere tutti i 32 MiB per consegnare il primo folio. Un unico frame Zstd da 32 MiB impedirebbe questa suddivisione con il decoder ordinario.

### R-F46 — Pianificatore intra-file e prototipo CPU

1. Mantieni il percorso sincrono di riferimento. Aggiungi una modalità sperimentale disattivabile e confronta sempre un singolo lettore.
2. Risolvi intervalli logici in descrittori contenenti generazione, chunk, offset nel chunk, lunghezza e destinazioni. Espandi solo la parte del DAG necessaria. Registra tempi di ricerca nel B-tree separati dalla decompressione.
3. Per il primo prototipo assegna folio disgiunti a ciascun lavoro e una cache temporanea privata. Accetta inizialmente una doppia decodifica ai confini, contabilizzandola. Evita di condividere la `pcache` mutabile fra worker.
4. Metti i dati richiesti immediatamente davanti all'anticipo speculativo. Mantieni un percorso diretto per le richieste piccole. Non trattenere lock dell'albero mentre aspetti la coda.
5. Confronta 1, 2, 4 e 8 worker su dati compressi già disponibili in RAM, con cache dei dati decompressi esclusa dalla prova. Poi ripeti a cache fredda.

**Accettazione** — Con un singolo lettore dimostra la sovrapposizione temporale di almeno due decodifiche, senza differenze di contenuto. Misura il tempo al primo byte. Se domina la ricerca dei metadati, ottimizza prima la risoluzione per intervalli.

### R-F47 — Sovrapporre I/O e decompressione

Progetta una pipeline limitata in memoria. Tieni in volo più finestre parziali, con crediti separati per byte compressi, byte di output e descrittori. Accorpa run fisicamente contigue entro i limiti del dispositivo. Su HDD privilegia l'ordine fisico entro la finestra. Su NVMe confronta profondità di coda diverse.

| Stadio | Attività | Condizione di avanzamento |
|---|---|---|
| 1. Risoluzione | Mappa, sequenze, posizione e dizionario | Vista coerente e risorse prenotate |
| 2. Lettura | Invio asincrono delle richieste | Byte sorgente disponibili |
| 3. Verifica | CRC32C dei byte memorizzati e validità delle lunghezze | Integrità confermata |
| 4. Decodifica | Workspace privato, dizionario immutabile | Lunghezza attesa prodotta |
| 5. Distribuzione | Copia dei tratti nei folio, gestione buchi e fine file | Tutti i tratti del folio completati |
| 6. Pubblicazione | Conferma validità della vista, completamento e rilascio | Una sola conclusione per folio |

Il completamento I/O deve limitarsi a notificare e accodare il lavoro che può dormire. Mantieni validi blocchi, mapping e dizionari fino alla fine delle operazioni, anche con compattazione e snapshot concorrenti. Una generazione ricontrollata a posteriori da sola non impedisce il riuso prematuro dei blocchi. Verifica le regole del kernel di destinazione per readahead, invalidazione e reclaim.

**Accettazione** — Traccia una lettura del lotto successivo mentre il precedente è in decodifica. Forza errore I/O, checksum errato, esaurimento buffer, truncate, cambio mapping e smontaggio. Nessun folio incompleto marcato valido, doppio sblocco o attesa permanente.

### R-F48 — Ridurre le copie verso la page cache

Misura prima i byte copiati per byte logico. Usa l'output diretto solo quando il decoder dispone di memoria contigua valida e il lavoro possiede l'intera destinazione. Per chunk che attraversano più folio non contigui conserva un buffer temporaneo riutilizzabile per worker. Per un folio composto da più chunk usa un proprietario unico o contatori di completamento sincronizzati. Azzera la coda oltre EOF e gestisci separatamente i buchi.

**Accettazione** — Confronta buffer temporaneo e percorso diretto su chunk allineati e disallineati. Valuta banda RAM, cicli per byte e P99. Mantieni il percorso semplice quando il guadagno non copre sincronizzazione e gestione errori.

### R-F49 — Una sola decodifica per contenuto richiesto più volte

Prima elimina i duplicati all'interno di una finestra. Poi valuta una tabella condivisa delle richieste in corso. Usa una chiave che identifichi in modo stabile volume, dominio di condivisione e contenuto verificato. Il primo richiedente carica e decodifica. Gli altri aggiungono destinazioni. Propaga errori a tutti, limita i richiedenti in attesa e rilascia il buffer dopo l'ultimo consumatore. Le posizioni fisiche possono cambiare.

**Accettazione** — Con 100 richieste simultanee dello stesso chunk misura letture, decodifiche, copie e attese. Ripeti senza duplicati per quantificare il costo della tabella. Verifica che il numero di richieste non venga scambiato per il numero di letture reali.

### R-F50 — Finestra adattiva

Usa un algoritmo a incremento additivo e riduzione moltiplicativa. Come parametri iniziali, aumenta di 1 MiB dopo tre finestre con oltre il 90% di byte anticipati poi richiesti e P99 entro budget. Dimezza sotto il 60% di utilizzo o quando aumenta la pressione RAM. Per accesso casuale passa alla sola domanda. Calcola l'utilità dopo aver lasciato tempo al lettore di consumare la finestra. Non forzare la lettura oltre il limite consentito dal VFS.

**Accettazione** — Una traccia alterna scansione, salti casuali e arresto improvviso. Misura byte anticipati inutili, tempo di adattamento, primo byte e memoria al crescere dei lettori.

### R-F51 — Numero di worker e affinità

Prova una scala di 1, 2, 4, 8, 16, 32 e 64 worker entro i limiti della macchina. Valuta core fisici prima dei thread SMT. Parti dal nodo vicino al dispositivo e verifica la posizione reale dei buffer e dell'applicazione. Confronta coda locale e prelievo da altri nodi quando una coda è satura. Usa un limite condiviso per volume e limiti per lettore, così 32 applicazioni non generano 32 pool completi.

Scegli il minor numero di worker che raggiunge almeno il 95% del miglior throughput osservato rispettando il budget P99. Varia un parametro alla volta e ripeti la calibrazione solo se cambia il carico. Se la CPU è già impegnata dall'applicazione, riduci prima il lavoro speculativo.

### R-F52 — Dimostrare o smentire il vantaggio su NVMe

Definisci L come byte logici consegnati, D come byte fisici letti inclusi metadati e anticipo sprecato, U come byte realmente prodotti dal decoder e M come traffico RAM. Usa GB/s decimali per le velocità. Per una pipeline a regime il limite ideale è il minimo dei seguenti termini, ignorando quelli senza lavoro.

- Banda fisica sostenuta × L/D.
- Banda aggregata del decoder × L/U.
- Banda RAM disponibile × L/M.

Il modello ammette riuso di dati e letture parziali. Metadati, attese e sincronizzazione possono abbassare ulteriormente il risultato. Misura il percorso completo fino al processo utente.

**Esempio dimensionale.** Con 7 GB/s fisici e D/L = 0,50 il massimo da I/O è 14 GB/s. Se il decoder sostiene 10 GB/s e U/L = 1, il tetto scende a 10 GB/s. Se D/L sale a 0,65, il limite I/O scende a circa 10,77 GB/s. Il raddoppio non segue automaticamente dal rapporto di occupazione sul disco.

| Prova | Variabile isolata | Misura decisiva |
|---|---|---|
| A | PLAIN, stesso hardware e corpus | Costo base di HyperFS |
| B | PACKED seriale di hiper(4) | Costo attuale di decodifica e lookup |
| C | B con R-F46 | Scalabilità di una singola lettura |
| D | C con R-F47 | Effetto della sovrapposizione I/O e CPU |
| E | D con R-F48 e R-F49 separati e poi insieme | Copie e decodifiche evitate |
| F | E con R-F50 e R-F51 | Vantaggio dell'adattamento rispetto alla migliore impostazione fissa |
| G | NTFS nativo, ext4, XFS e ZFS configurato | Prestazione applicativa a parità di dati |

Usa un lettore sequenziale unico prima delle prove concorrenti. Prova contenuti comprimibili senza duplicati, duplicati poco comprimibili, dati unici incomprimibili e posta reale. Separa lettura di un grande file e attraversamento Maildir. Misura prima il risultato a cache fredda, poi quello a cache calda. Usa corpus più grandi della RAM e controlla i contatori del dispositivo. Mantieni uguali dimensioni delle letture applicative, quantità di dati effettivamente consumata e verifica dei contenuti. Il confronto NTFS nativo include anche le differenze tra Windows e Linux.

**Esito** — Pubblica GB/s logici e fisici, CPU per GiB, P50/P99, tempo al primo byte, utilizzo worker, memoria di picco e risultati per ciascuna ripetizione. Riporta anche il caso peggiore e il punto in cui il guadagno sparisce. L'obiettivo esplorativo di 12–14 GB/s vale solo con dati e hardware compatibili con il modello.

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

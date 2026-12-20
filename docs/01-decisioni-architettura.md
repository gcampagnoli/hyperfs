# HyperFS — decisioni di architettura

**Sessione del 20 dicembre 2026.** Sono idee su cui la discussione è arrivata a
un accordo, non risultati verificati da un prototipo. Le scelte ancora aperte
sono segnate come tali.

## 1. Divisione dei compiti

- **Kernel = meccanismo:** B-tree, foglie, allocatore, transazioni, checksum,
  telemetria, scambio atomico delle foglie, verifica di ciò che propone
  l'orchestratore.
- **User space = politica:** l'orchestratore `hyperfsd` osserva l'uso, classifica,
  partiziona, prepara le nuove rappresentazioni e chiede al kernel di scambiarle.
- Il modulo resta fuori dal kernel ufficiale. Vale comunque la lezione tecnica di
  Reiser4: Jeff Garzik su LKML (28 luglio 2006) avvertiva che nascondere un secondo
  VFS dentro un file system porta a sbagliare lock e concorrenza. Perciò le foglie
  specializzano solo la mappa «offset logico → byte fisici». Lock, transazioni,
  allocatore, checksum e snapshot sono comuni a tutte.
- L'orchestratore non tocca mai strutture vive. Prepara la nuova versione a parte e
  chiede uno scambio valido solo se la generazione del file non è cambiata.
- Il kernel verifica ogni struttura proposta, fino al confronto dei byte, come fa
  `FIDEDUPERANGE`. Un bug in user space non deve poter corrompere il volume.

## 2. Principi

- **Il tipo decide dove un file nasce, il comportamento decide dove resta.**
- **La classe cambia solo le prestazioni, mai la semantica.** Ogni foglia supporta
  ogni operazione, anche lentamente. Una foglia di riserva a estensioni semplici
  rappresenta qualsiasi file. Ogni ottimizzazione si annulla riconvertendo il file in
  quella foglia.
- **Prima misurare, poi ottimizzare.** È il criterio del documento originale.
- **Niente ottimizzazioni «medie».** Si specializza solo dove il segnale è
  affidabile: database riconoscibili, eseguibili segnalati dal kernel, file freddi e
  chiusi. Chi conosce davvero il proprio carico (MySQL sulla sua partizione, Ceph con
  BlueStore) se lo gestisce da sé: in quei casi il file system non deve intralciare.

## 3. Tipi di foglia previsti

| Foglia | Per cosa | Note |
|---|---|---|
| Inline | File minuscoli | Dentro i metadati |
| Estensioni semplici | Qualsiasi file (riserva) | Scritture sul posto |
| Database | SQLite, InnoDB, PostgreSQL | Blocchi grandi quanto la pagina (4/8/16 KiB), scrittura sul posto, scrittura atomica della pagina (`RWF_ATOMIC` dalla 6.11, se il dispositivo la supporta) oppure un piccolo journal per mantenere i checksum, spazio riservato |
| Archivio | File freddi e chiusi | DAG deduplicato (FastCDC) con zstd e dizionario di gruppo, segmenti append-only |
| Log | File in sola aggiunta | Segmenti compressi |
| Grezza | Media già compressi | Nessun tentativo di compressione |
| Area di lancio | Avvio del sistema e delle applicazioni | Copie ordinate delle pagine lette |

Con le scritture sul posto, una pagina scritta a metà da un crash non corrisponde più
al suo checksum (è il motivo per cui btrfs toglie i checksum con `nodatacow`). Servono
quindi scritture atomiche di pagina o un journal.

## 4. Contenuto e istanze fisiche

- Un blocco logico è l'impronta del suo contenuto più una o più istanze fisiche. Ogni
  istanza ha una codifica (grezza, zstd, zstd con il dizionario v) e una posizione
  (archivio, area di lancio, foglia database).
- **Una sola istanza è canonica e durevole,** ed è l'unica che conta nello spazio
  occupato. Le altre sono cache e si possono eliminare in qualsiasi momento.
  Precedente: i puntatori «cached» delle estensioni in bcachefs.
- **Per i blocchi indirizzati dal contenuto la coerenza è automatica:** un file
  modificato punta a blocchi nuovi e le copie vecchie diventano spazzatura.
  Eccezione: la foglia database, scritta sul posto, non ha copie extra, oppure le
  invalida con il numero di generazione.
- Un dizionario resta finché almeno un'istanza compressa lo usa. Una versione di
  dizionario già usata non si modifica più.
- **Valore di una copia** = letture attese × tempo risparmiato / spazio occupato. Il
  demone tiene le copie di valore più alto entro un budget.
- **Lo spazio libero fa da cache.** `statfs` conta le copie di cache come spazio
  disponibile. Eliminarle è solo una modifica ai metadati, e una scrittura
  dell'utente non deve mai aspettarla.
- **Classi di spazio in un pool unico, non partizioni:** ogni classe ha una riserva
  minima e un limite massimo. Ridimensionarla vuol dire cambiare due numeri in una
  transazione.

## 5. Ciclo di vita di un file

1. **Nascita.** La foglia dipende da intestazione (SQLite, ELF/PE, messaggi di posta),
   percorso (Maildir `cur/new`, `/var/lib/mysql`), flag di apertura (`O_APPEND`,
   `O_DIRECT`) e processo che scrive.
2. **Uso.** Il file resta nella foglia adatta.
3. **Dormienza.** Un file inattivo e chiuso da tutti va in archivio. La soglia viene
   dalla storia del file stesso: un file che si risveglia con regolarità non va
   archiviato. Isteresi: scendere piano, risalire subito.
4. **Risveglio.** Le letture vengono servite dall'archivio. La prima scrittura va in
   un overlay sopra l'archivio, e il demone riporta il file nella foglia attiva in
   background (stesso schema della deduplicazione di Windows Server). Se manca lo
   spazio per la riserva, il file resta in archivio con l'overlay: più lento, ma
   corretto.

Un database di un programma disinstallato o non usato da mesi segue lo stesso ciclo:
torna a essere un file archiviato.

## 6. Segnali d'uso

- **L'ultimo accesso (atime) non è affidabile** (`noatime`, `relatime`, Windows con
  DisableLastAccess), come hanno confermato le misure. Il driver registra da sé gli
  accessi, dal momento del montaggio, anche nella prima fase dell'avvio, quando il
  demone non è ancora partito.
- **Programmi:** conta come uso solo l'esecuzione, cioè l'apertura con `FMODE_EXEC`
  in `execve` e la mappatura con `VM_EXEC`. Antivirus, backup, aggiornamenti e
  indicizzatori non contano.
- **Database:** sempre riconoscibili, perché SQLite scrive l'intestazione alla
  creazione.
- **Server o client non si imposta, si misura:** frequenza dei montaggi, somiglianza
  fra le letture di montaggi successivi, tempo che le letture impiegano a
  stabilizzarsi.

## 7. Aree di lancio (avvio e applicazioni)

- **Precedenti:**
  - il Prefetcher di Windows legge in anticipo ma non sposta i dati;
  - la deframmentazione di Windows guidata da `Prefetch\Layout.ini` sposta file
    interi nell'ordine d'uso, periodicamente e su disco rigido;
  - e4rat su ext4 usa `EXT4_IOC_MOVE_EXT`;
  - macOS ha avuto BootCache;
  - systemd-readahead è stato rimosso nel 2014.
- **Differenza di HyperFS:** usa le pagine effettivamente lette, non file interi, con
  un'area per applicazione, aggiornata in continuo e adattata al supporto.
- **Ordine:** mediana dell'ordine di prima lettura su più lanci, perché i caricatori
  moderni caricano le librerie in parallelo.
- **Codice:** viene letto per page fault. L'area contiene le pagine lette, in ordine,
  e la lettura anticipata parte quando il file viene aperto con `FMODE_EXEC`, con una
  coda profonda.
- **Dati:** entrano solo quelli letti nella maggior parte degli ultimi N lanci, come
  font, modelli e menu. I documenti dell'utente restano fuori.
- **Validità:** l'area si invalida con il numero di generazione e si ricostruisce
  dopo gli aggiornamenti. La correttezza non dipende mai dall'area.
- **Compressione:** lz4 o zstd leggero su disco rigido ed eMMC, nessuna compressione
  su NVMe. Mai pagine sparse nel DAG.
- **Server:** lo stesso meccanismo riscalda le cache dopo un riavvio, come fanno
  `innodb_buffer_pool_dump_at_shutdown` e `innodb_buffer_pool_load_at_startup`.

## 8. Supporto fisico

- **Il driver legge i limiti della coda del dispositivo:** `rotational`,
  `physical_block_size`, `optimal_io_size`, `discard_granularity`, `zoned`, `dax`.
- **Non fidarsi dei flag:** RAID, adattatori USB e macchine virtuali spesso dichiarano
  valori sbagliati. Alla creazione del volume si fa una calibrazione (letture casuali
  contro sequenziali). Il profilo misurato si salva nel superblocco e si può
  correggere a mano.
- **Modello dei costi parametrico:** rapporto fra latenza casuale e sequenziale,
  unità di scrittura ottimale, costo dell'usura.
- **Disco rigido:** la località conta, e il demone deve essere prudente con la
  frammentazione prodotta dal DAG.
- **Flash:** allineamento alle unità di scrittura, e dati con la stessa durata di vita
  negli stessi blocchi (log caldi, tiepidi e freddi come F2FS, NVMe FDP).
- **Dispositivi a zone e dischi SMR:** l'archivio append-only è già adatto.
- **Più dispositivi:** ogni classe va sul supporto adatto.

## 9. Ipergrafo

- **Il partizionamento decide quali file o blocchi stanno insieme:** letture
  congiunte, contenuto condiviso, dizionario comune.
- **La scelta della foglia è un problema diverso, di classificazione.** Per
  unificarli si aggiunge un vertice fisso («ancora») per ogni tipo di foglia, con
  pesi pari al beneficio atteso.
- **Programmi:** eseguibile, librerie e risorse letti nei primi secondi formano un
  iperarco. Le librerie condivise compaiono in molti iperarchi e restano attive da
  sole.
- **Convergenza:**
  - il costo di migrazione entra nell'obiettivo (ripartizionamento dinamico, come in
    Zoltan);
  - le nuove partizioni si abbinano alle vecchie più simili;
  - si accettano solo gli spostamenti che riducono un costo globale oltre una soglia.

  Con un carico stabile il sistema converge invece di oscillare.
- **Buoni candidati per un dizionario comune:** i profili Firefox di utenti diversi e
  i backup dello stesso database.

## 10. Lezioni dalle misure (dettagli in `02-misure-2026-12-20.md`)

- **Server di posta e web:** quasi tutto il guadagno viene da zstd e dalla
  deduplicazione a file intero. I blocchi fissi aggiungono solo 0,6 punti. Il guadagno
  del CDC sulla posta resta da misurare.
- **WinSxS:** la deduplicazione a file intero vale lo 0,5%, quella a blocchi fra
  versioni successive il 15,9%. Tipi di dati diversi chiedono granularità diverse.

## 11. Windows (più avanti)

È un progetto separato: un driver di file system o un minifiltro. Windows ha già
Prefetcher e SysMain. Per provare le politiche in user space esiste WinFsp.

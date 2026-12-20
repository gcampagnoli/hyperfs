# HyperFS — Stato del progetto

**20 dicembre 2026 · Nota di progetto 0.1 · Nome provvisorio**

Il progetto è in fase di progettazione. La discussione ha definito il problema, una possibile architettura e le prove da svolgere. Non sono disponibili un prototipo verificato, un formato su disco definitivo o benchmark. I valori numerici di questo documento sono esempi di calcolo o parametri di prova.

## 1. Obiettivo e prima decisione da prendere

Archiviare la posta in modo che le copie dello stesso contenuto occupino spazio una sola volta. Nei periodi di inattività del server, cercare sequenze condivise fra messaggi e migliorare i dizionari di compressione. Ogni trasformazione deve preservare i byte originali e lasciare il volume leggibile anche con l’ottimizzatore disattivato.

**La prima prova deve stabilire quanto spazio aggiuntivo recupera l’ottimizzazione durante i tempi morti rispetto alla sola deduplicazione con compressione Zstd.** Per rispondere basta iniziare con un programma offline su una copia di Maildir. L’interfaccia Linux può seguire quando sono chiari i costi per blocco e il beneficio effettivo.

Il caso d’uso principale comprende messaggi inoltrati, conversazioni citate, firme, modelli HTML e allegati distribuiti a più destinatari. Una citazione con prefissi aggiunti o un allegato con diversa codifica MIME può avere lo stesso significato ma byte diversi. La prima versione tratterà ciascun messaggio come sequenza opaca di byte. Un eventuale parser MIME dovrà dimostrare di ricostruire anche spazi, terminatori di riga e codifiche originali.

## 2. Come rappresentare i dati

Il termine «ipertree» raccoglie tre esigenze che conviene implementare separatamente.

| Struttura proposta | Funzione | Ruolo nel recupero |
|---|---|---|
| Indice ordinato, per esempio B+ tree | Associa directory, nomi e inode alle radici dei file | I metadati persistenti identificano le versioni valide |
| Grafo aciclico diretto (DAG) | Rappresenta ciascun file come sequenza ordinata di blocchi o sottoalberi condivisi | I nodi e i dizionari referenziati servono a ricostruire i file |
| Ipergrafo delle affinità | Collega gruppi di blocchi che ricorrono insieme o condividono frammenti di byte | Si può ricostruire e analizzare offline |

Il bilanciamento dell’indice limita il costo delle ricerche. Il raggruppamento nel DAG riduce il numero di riferimenti ripetuti. Il partizionamento dell’ipergrafo suggerisce quali blocchi provare a comprimere con lo stesso dizionario. La vicinanza nello stesso messaggio, da sola, è un indizio debole di somiglianza.

### Esempio di condivisione ricorsiva

Due messaggi contengono le sequenze ordinate `[A, B, C, D, E]` e `[X, B, C, D, Y]`. Una volta deduplicati i blocchi, B, C e D esistono già in una sola copia. Creando il nodo `S = [B, C, D]`, i due messaggi diventano `[A, S, E]` e `[X, S, Y]`.

**Questa seconda trasformazione risparmia metadati.** Con due occorrenze si passa da sei riferimenti a cinque, compresi i tre interni a S. L’intestazione del nuovo nodo potrebbe assorbire tutto il vantaggio.

Per una sequenza di lunghezza `k` ripetuta `n` volte senza sovrapposizioni, con riferimenti da `r` byte e costo fisso del nodo `h`, una prima stima del risparmio è:

`guadagno = (n × k − n − k) × r − h`

Con 100 occorrenze, 8 blocchi, riferimenti da 16 byte e 64 byte di costo fisso si risparmiano 11.008 byte prima di contabilizzare indici e allineamento. Misurare il risultato serializzato e limitare la profondità del DAG per contenere la latenza delle letture casuali.

Il contatore di S vale due. Se B compare soltanto dentro S, riceve un riferimento diretto, anche se due messaggi lo utilizzano. Cancellando il primo messaggio si decrementa S. Solo alla scomparsa dell’ultimo riferimento a S si decrementano i suoi figli. Tenere separati i contatori di proprietà, le occorrenze logiche e le statistiche di lettura.

## 3. Scrittura, lettura e recupero

1. **Segmentare** il file in base al contenuto. Provare FastCDC con minimo 512 B, media 4 KiB e massimo 32 KiB. Confrontare con blocchi fissi e medie più grandi.
2. **Identificare** i blocchi sui byte originali. BLAKE3 è il candidato per l’indice. Nel prototipo verificare l’uguaglianza dei byte prima di condividere un blocco.
3. **Comprimere** una sola volta ogni blocco nuovo. Conservare i dati grezzi quando la compressione aumenta l’occupazione. Registrare formato, lunghezze, posizione, controllo d’integrità ed eventuale versione del dizionario.
4. **Rendere persistenti** dati e dizionari prima di pubblicare i riferimenti. Aggiornare radici, indice e contatori in una transazione recuperabile. Precisare le garanzie di sincronizzazione prima del montaggio in scrittura.
5. **Leggere** attraverso le lunghezze cumulative dei figli, così da individuare l’intervallo richiesto senza ricostruire tutto il file. Verificare che ogni blocco decodificato corrisponda al contenuto atteso.

Separare l’identità del contenuto dalla posizione e dalla codifica fisica. Ricomprimere un blocco può così lasciare invariati i riferimenti logici. Una modifica alla struttura dei sottoalberi può invece cambiare gli identificatori dei nodi antenati. Conservare una verifica indipendente dei byte del file completo.

## 4. Ottimizzazione parallela nei tempi di inattività

Il demone proposto, `hyperfsd`, lavora su porzioni limitate del volume. Su Gentoo con systemd, valutare limiti di CPU, memoria e I/O tramite cgroup. Sul server EPYC di riferimento il primo vincolo da misurare è la memoria disponibile per indici e partizioni.

| Condizione osservata | Azione proposta |
|---|---|
| CPU libera e disco occupato | Analizzare solo i campioni già residenti in memoria |
| CPU e disco liberi, RAM sufficiente | Provare partizioni e dizionari concorrenti con un limite complessivo di thread |
| Aumento della latenza della posta o pressione sulla memoria | Interrompere l’avvio di nuovi lotti e sospendere i lavori a un punto sicuro |
| Spazio insufficiente per mantenere vecchia e nuova versione | Rinviare la trasformazione e preservare la riserva di recupero |

### Ciclo di lavoro

1. Acquisire una vista coerente della regione e registrarne la generazione. Selezionare prima le regioni nuove o con elevato guadagno atteso per secondo di CPU.
2. Cercare sequenze ordinate ricorrenti nel DAG. In parallelo, costruire un ipergrafo locale con blocchi univoci come vertici e gruppi di affinità come iperarchi.
3. Confrontare il partizionamento con Mt-KaHyPar con un criterio semplice, per esempio il raggruppamento per tipo di contenuto. Usare campioni distinti per addestrare e valutare i dizionari Zstd.
4. Provare a dividere, fondere o riassegnare i gruppi. Mantenere anche le alternative senza dizionario e con il dizionario corrente. Una versione già usata resta immutabile.
5. Misurare i byte fisici netti recuperabili dopo la pulizia, includendo nodi, indici, dizionari ancora necessari e spazio inutilizzato nei segmenti. Registrare anche il picco di spazio temporaneo, le scritture aggiuntive, l’energia e la latenza.
6. Verificare i byte ricostruiti e ricontrollare la generazione. Se ci sono state scritture concorrenti sulla regione, scartare o ricalcolare la proposta. Pubblicare atomicamente solo i risultati utili.
7. Liberare la vecchia rappresentazione quando nessun lettore, snapshot o transazione di recupero può più richiederla. Rinviare le regioni con rendimento basso finché cambiano i dati.

La sospensione avviene fra lotti o in punti di ripresa espliciti. Un arresto improvviso durante la pubblicazione deve lasciare recuperabile una versione completa. Il progetto deve ancora scegliere il protocollo di commit e la procedura di ricostruzione dei contatori.

## 5. Spazio libero e memoria

**Lo spazio fisico disponibile è contabilizzabile. La capacità logica futura dipende dai dati in arrivo.** Per il volume montato, esporre tramite `statfs` lo spazio fisico allocabile al netto di riserve e impegni già assunti. Un comando separato può mostrare le previsioni, con finestra temporale e profilo di scrittura.

| Voce | Esempio illustrativo |
|---|---:|
| Capacità fisica | 1.000 GB |
| Occupazione fisica complessiva | 800 GB |
| Riserva e impegni aggiuntivi | 20 GB |
| Spazio fisico allocabile | 180 GB |
| Rapporto storico fra nuovi byte logici e fisici | 4,8 volte |
| Stima di ulteriori dati logici a parità di carico | 864 GB |

I 180 GB devono coprire anche i nuovi metadati. Per promettere una quantità di scritture serve prenotare il costo massimo del profilo richiesto, inclusi i file molto piccoli. Non conteggiare in anticipo il guadagno di ottimizzazioni future. Una cancellazione può liberare solo metadati se altri file condividono i blocchi. Distinguere i byte divenuti irraggiungibili da quelli già riutilizzabili dall’allocatore.

**Ordine di grandezza dell’indice.** Con 1 TiB di dati univoci, blocchi medi da 4 KiB e 64 byte per voce, il solo indice richiede 16 GiB prima delle strutture ausiliarie. Con blocchi da 16 KiB scende a 4 GiB. Su un server con circa 31 GB di RAM conviene provare un indice persistente con cache limitata, filtro di Bloom e analisi di sottografi a rotazione.

## 6. Piano di verifica

Utilizzare una copia rappresentativa di Maildir, un insieme con ripetizioni controllate e un insieme incomprimibile. Conservare ordine d’importazione e impronte dei file originali. Ripetere ogni prova partendo da uno stato pulito, sullo stesso dispositivo e con identiche garanzie di persistenza.

| Prova | Configurazione | Domanda |
|---|---|---|
| A | Maildir su ext4 | Quali sono spazio occupato e tempi di riferimento? |
| B | Deduplicazione e Zstd per blocco | Quanto si guadagna già durante l’importazione? |
| C | B con sottoalberi condivisi | I metadati risparmiati compensano le letture aggiuntive? |
| D | B con dizionari per gruppi | Quanto migliora la compressione dei blocchi univoci? |
| E | C e D con partizionamento parallelo | L’ipergrafo supera il raggruppamento semplice a parità di budget? |
| F | E con traffico di posta durante l’ottimizzazione | Quanto rapidamente il demone restituisce le risorse al server? |

Per ogni prova registrare byte allocati totali, picco temporaneo, RAM massima, secondi CPU, byte scritti sul dispositivo, energia incrementale e durata. Per il filesystem montato misurare anche messaggi al secondo e latenza mediana e p99 di apertura, lettura, consegna, rinomina e cancellazione, con cache fredda e calda. Separare il costo di FUSE dal costo degli algoritmi, includendo un passaggio FUSE senza trasformazioni.

Le precedenti ipotesi numeriche di velocità rispetto a ext4 non costituiscono previsioni affidabili. Un archiviatore offline permette di misurare spazio e tempo di importazione. Il confronto delle operazioni applicative richiede un filesystem montato con semantica equivalente.

### Criteri prima di usare dati reali in produzione

- Ricostruzione byte per byte di tutti i file dopo ogni trasformazione e dopo il riavvio.
- Prove di interruzione durante scrittura, cambio dizionario, pubblicazione della radice e recupero dello spazio.
- Verifica dei contatori a partire dalle radici vive, inclusi riferimenti ripetuti e cancellazioni concorrenti.
- Prove con disco pieno, dizionario mancante, blocco corrotto e pressione sulla memoria.
- Definizione dei confini di condivisione tra caselle e domini amministrativi. Per il primo test usare un solo dominio autorizzato.
- Definizione di soglie accettabili per latenza, energia e usura del disco sulla base delle misure iniziali.

## 7. Prossimi passi

1. **Analizzatore offline.** Produrre un rapporto ripetibile sulle prove A–E con ricostruzione integrale e dettaglio dei byte per categoria. Per ogni ottimizzazione indicare il risparmio rispetto a B.
2. **Archivio persistente.** Scegliere formato dei segmenti, indice, transazioni e recupero. C++23, RocksDB e segmenti append-only sono candidati da valutare.
3. **Montaggio sperimentale.** Esporre inizialmente una vista FUSE3 in sola lettura. Aggiungere le scritture su una copia sacrificabile dopo le prove di recupero.
4. **Demone e carico concorrente.** Eseguire la prova F su Gentoo, calibrare le soglie di sospensione e verificare il costo dell’ottimizzazione a parità di traffico.

Il criterio per proseguire con l’ipergrafo è un risparmio netto riproducibile rispetto al raggruppamento semplice, entro i limiti concordati di memoria, latenza e scritture. Se il beneficio deriva quasi interamente dalla deduplicazione iniziale, il partizionamento può restare opzionale.

## Riferimenti tecnici

- [Mt-KaHyPar](https://github.com/kahypar/mt-kahypar) — partizionamento parallelo di grafi e ipergrafi.
- [Zstandard, Dictionary Builder](https://github.com/meta/zstd/blob/dev/programs/zstd.1.md#dictionary-builder) — addestramento e uso dei dizionari.
- [Borg, compressione e deduplicazione](https://borgbackup.readthedocs.io/en/stable/usage/help.html) — deduplicazione sui dati originali.
- [Re-Pair, materiale didattico della DTU](https://courses.compute.dtu.dk/02282/2019/compression/compression4x1.pdf) — sostituzione ricorsiva di coppie frequenti come modello per le sequenze di riferimenti.

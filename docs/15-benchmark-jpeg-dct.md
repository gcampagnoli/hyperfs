# Condividere coefficienti DCT fra JPEG: misure (24 dicembre 2026)

Banco di prova in [tools/jpegbench](../tools/jpegbench/README.md), solo spazio utente. Vincolo:
si restituiscono gli stessi JPEG byte per byte, con la loro codifica di Huffman; niente JPEG XL,
transcodifica o altri compressori.

## In breve

- **Ammettendo JPEG XL** (prova fatta dopo), batte R: −17,5% foto e −20,7% posta; sommargli R non
  serve ([sezione](#jpeg-xl-e-jpeg-xl-con-romp)).
- **Restituendo il JPEG originale**, JPEG XL è il miglior equilibrio; packJPG occupa circa il 4% in
  meno di lui ma a restituire un file è circa 5 volte più lento
  ([sezione](#servire-il-jpeg-originale-jpeg-xl-romp-e-packjpg)).
- **La cosa che rende di più, dopo i file identici, sono le tabelle di Huffman scelte per contesto
  (variante R, sul modello di ROMP):** rispetto a B1 −13,0% sulla posta e −16,5% sulle foto, con
  ricostruzione identica. Sulla parte di verifica, con il modello addestrato solo sullo sviluppo,
  il guadagno su B2 resta quasi uguale.
- Il costo è la lettura: p95 di un file da 1,3 ms a circa 1,1 s sulle foto e da 0,1 a 81 ms sulla
  posta (R8, con 8 livelli invece di 20: 0,96 s e 74 ms, con meno di un punto di guadagno in meno).
- **Riottimizzare le tabelle file per file (H)** rende molto meno (−4,0% posta, −1,8% foto); le
  quattro tabelle comuni (HS) ancora meno.
- Condividere coefficienti o blocchi fra file **non ha un vincitore stabile** e sulle foto non paga.
- **HyperFS:** per i dati vivi basta la deduplica a byte; R è il candidato per i dati freddi.
- Tutti gli archivi della matrice sono stati estratti da un processo nuovo e confrontati con gli
  originali: **zero differenze**.

- **Nei PDF della posta** scomporre i flussi JPEG toglie l'11% rispetto a B1, e con R il 18,3%
  ([sezione](#pdf-i-jpeg-dentro-i-documenti)).

## Raccolte

| Raccolta | File | Byte | Contenuto |
|---|--:|--:|---|
| posta | 9.870 (2.460 distinti) | 2.450.055.335 | allegati JPEG di una copia di posta vera; 853 progressivi, 1.858 con restart |
| foto | 322 | 3.005.635.305 | una fotocamera, stesso giorno, 6016×4512, 4:2:0, stesse tabelle DQT e DHT |
| sint | 123 (96 distinti) | 1.430.678 | fixture: dimensioni e campionamenti diversi, spostamenti di 1, 7, 8, 16 pixel, EXIF, ICC, coda dopo EOI, troncati |

I risultati su `sint` mostrano solo che il metodo funziona su contenuti costruiti per ripetersi.

## Risultati

Tabella completa con tutte le colonne richieste:
[tabella.md](../tools/jpegbench/risultati/tabella.md); valori grezzi in
[matrice.csv](../tools/jpegbench/risultati/matrice.csv). Byte dell'archivio:

| Variante | posta | Δ vs B1 | foto | Δ vs B1 |
|---|--:|--:|--:|--:|
| B1 file identici | 714.796.763 | — | 3.005.661.374 | — |
| B2 segmenti originali | 709.877.193 | −0,69% | 3.005.474.838 | −0,01% |
| B3-4k | 713.949.431 | −0,12% | 3.009.313.411 | +0,12% |
| D0 senza dizionario | 711.476.108 | −0,46% | 2.996.404.574 | −0,31% |
| D1 locale | 702.914.347 | −1,66% | 2.995.821.759 | −0,33% |
| D2 comune, blocchi | 700.386.786 | −2,02% | 2.995.272.634 | −0,35% |
| D3 DC + AC | 701.077.999 | −1,92% | 2.995.147.475 | −0,35% |
| D6 sequenze | 694.294.955 | −2,87% | 2.996.203.077 | −0,31% |
| D7 adattiva | 695.665.507 | −2,68% | 2.995.067.648 | −0,35% |
| **H Huffman per file** | **685.872.755** | **−4,05%** | **2.952.625.409** | **−1,76%** |
| HS Huffman comune | 705.733.054 | −1,27% | 2.975.383.681 | −1,01% |
| **R contesti, 20 livelli** | **621.986.198** | **−12,98%** | **2.510.809.078** | **−16,46%** |
| R8 contesti, 8 livelli | 625.554.642 | −12,49% | 2.526.946.314 | −15,93% |

Più compatta: R su entrambe. Latenza più bassa: B1 (e la lettura diretta).

H salva la scansione ricodificata con tabelle calcolate sul file e la riporta alle tabelle originali
in lettura. HS usa quattro tabelle per tutta la raccolta: sulla posta il 53% dei byte distinti resta
intero, perché con tabelle comuni verrebbe più grande dell'originale.

## Come funziona R

Ogni simbolo AC (zeri saltati, lunghezza) è codificato con la tabella del suo contesto: posizione a
zig-zag, energia dei coefficienti precedenti nello stesso blocco, energia dei tre blocchi
precedenti alle posizioni vicine; luminanza e crominanza hanno tabelle separate. Le tabelle sono
addestrate sulla raccolta, stanno nell'archivio (R: 1,2 MB posta, 0,75 MB foto; R8: 0,35 e 0,22) e
sono contate in `A`. In lettura la scansione torna alle tabelle originali del file.

L'articolo di ROMP non specifica questi punti, scelti qui: confini dei livelli uniformi sulla radice
dell'energia; DC secondo la categoria della differenza DC precedente; una tabella di riserva per
posizione, più un simbolo di uscita per i casi non visti; una tabella di contesto si tiene solo se
fa risparmiare più di quanto occupa. **I numeri valgono per questa ricostruzione, non per il codec
originale.**

`A` è la dimensione del file di archivio chiuso; payload, dizionari, segmenti e indice ne sono le
parti disgiunte (l'indice è calcolato per differenza). Lo spazio allocato è in `matrice.csv`.

`vantaggio_condivisione` (comune contro locale): posta D2/D1 0,36%, D3 0,41%, D6 0,23%; foto
sotto lo 0,02%. Raggruppare per DQT o a finestre di 8 e 32 MiB non batte il dizionario unico.

## Domanda 1: da dove viene il vantaggio (posta, rispetto alla somma degli originali)

| Fonte | MB | Come è misurata |
|---|--:|---|
| file identici | 1.735,3 | S − B1 |
| segmenti uguali (tabelle, metadati) | 4,9 | B1 − B2 |
| riempimento tolto dalla scansione | 3,3 | B1 − D0 |
| riuso di blocchi nello stesso file | 8,6 | D0 − D1 |
| riuso di blocchi fra file diversi | 2,5 | D1 − D2 |
| sequenze invece di blocchi | 6,1 | D2 − D6 |

- Le righe D si sommano fra loro; quella di B2 no: le ricette D tengono intera la testata di ogni
  file, e la combinazione B2 + D6 non è stata provata.
- **Blocchi con AC tutti nulli** (37% nella posta, 7% nelle foto): l'analisi stima il guadagno da
  blocchi ripetuti in 9,5 MB, 9,0 contando solo gli AC non nulli. Non sono la fonte principale. È
  una stima, non un'ablazione (il guadagno misurato di D2 su D0 è più alto, 11,1 MB).
- **Riuso vero fra foto distinte**: quasi assente. Nelle foto l'86% dei vettori AC non nulli è
  distinto e il dizionario comune vale circa 1 MB su 3 GB.

**Confronto incrementale** (90% → 100%, dizionario congelato contro rifatto): posta D3 701,38
contro 701,08 MB, D6 694,41 contro 694,29; foto praticamente uguali. Congelare costa poco.

## Domanda 2: chi batte B1/B2/B3 sui dati di verifica, e da quale dimensione

Divisione 80/20 per gruppi (copie e scatti a meno di 30 secondi restano insieme), seme 42. Parte
di verifica: posta 1.974 file, foto 77.

| Variante | posta MB | foto MB |
|---|--:|--:|
| migliore fra B1, B2, B3 (B2) | 297,56 | 792,12 |
| D0 | 296,84 | 789,52 |
| D2 | 294,46 | 789,35 |
| D3 | 294,63 | 789,29 |
| D6 | **291,82** (−1,9% su B2) | 789,49 |
| D3 con dizionario dello sviluppo, pagato tutto | 299,46 | 789,55 |
| D6 con dizionario dello sviluppo, pagato tutto | 299,89 | 789,52 |
| **H** | **285,51** (−4,0% su B2) | **775,08** (−2,2%) |
| HS | 294,89 | 781,79 |
| HS con tabelle dello sviluppo | 294,34 | 782,23 |
| **R** | **256,51** (−13,8% su B2) | **657,84** (−17,0%) |
| R8 | 257,76 | 661,59 |
| R con modello dello sviluppo, pagato tutto | 258,38 (−13,2%) | 658,55 (−16,9%) |
| R8 con modello dello sviluppo, pagato tutto | 259,25 | 662,40 |

Il modello è piccolo e si trasferisce bene, ma sviluppo e verifica vengono dalla stessa casella di
posta e dalla stessa fotocamera nello stesso giorno: su materiale diverso non è misurato.

Per i dizionari DCT, invece, addebitando l'intero dizionario di sviluppo alla sola parte di verifica, sulla posta si perde
contro B1. Se è già pagato dalla raccolta di sviluppo, il solo payload di D6 è 294,28 MB, −1,3%
su B1.

H contro il migliore fra B1 e B2, per dimensione (cartella / tempo / casuale):

| File | posta | foto |
|--:|---|---|
| 10 | +14,9 / +13,0 / +1,1% | +4,3 / +4,3 / +1,5% |
| 100 | +2,6 / +2,7 / +4,0% | +2,3 / +2,3 / +1,8% |
| 1.000 | +4,0 / +3,2 / +3,9% | — |
| tutta la raccolta | +3,4% | +1,8% |

H è sempre in vantaggio su B1 e B2, senza soglia di pareggio. Non batte sempre i dizionari: con
1.000 file della posta in ordine di tempo D2 arriva a +4,3% contro +3,2% di H.

R contro il migliore fra B1 e B2 (cartella / tempo / casuale):

| File | posta | foto |
|--:|---|---|
| 10 | +16,4 / +15,7 / +0,5% | +18,7 / +18,7 / +16,0% |
| 100 | +8,0 / +3,5 / +9,8% | +16,6 / +16,6 / +16,4% |
| 1.000 | +11,6 / +10,0 / +12,3% | — |
| tutta la raccolta | +12,4% | +16,5% |

Anche R non ha una soglia di pareggio. Con pochi file della posta il margine dipende da quali
capitano: con 10 file scelti a caso fa 0,6% peggio di H (R8 1,0% meglio).

Pareggio dei dizionari per dimensione (migliore D contro migliore B, `scale.jsonl`):

| File | posta (cartella / tempo / casuale) | foto |
|--:|---|---|
| 10 | +4,1 / +2,8 / +0,5% | +0,3…0,4% |
| 100 | +0,0 / −1,2 / +1,6% | +0,33% |
| 1.000 | +3,1 / +4,3 / +2,9% | — (322 file: +0,34%) |
| 9.870 | +2,2% in tutti gli ordini | — |

Sulla posta il guadagno dei dizionari è sicuro solo da circa mille file; a cento dipende da quali file capitano.
Il punto a 10.000 coincide con l'intera raccolta (9.870).

## Domanda 3: cosa lasciare intatto, e quanto costa ogni punto

Da lasciare come JPEG originali: tutto ciò che si legge a singoli file; i progressivi e gli altri non gestiti (10% dei
byte distinti della posta, restano interi).

| | B0 diretta | B1 | D3 | D6 |
|---|--:|--:|--:|--:|
| posta p50 / p95 / p99 ms | 0,011 / 0,095 / 0,41 | 0,008 / 0,11 / 0,42 | 1,2 / 24 / 61 | 1,3 / 28 / 79 |
| foto p50 / p95 / p99 ms | 0,59 / 1,06 / 2,0 | 0,74 / 1,4 / 2,4 | 242 / 369 / 408 | 259 / 394 / 439 |
| posta, riaprendo l'archivio, p50 ms | — | 2,0 | 170 | 368 |

| | H | HS |
|---|--:|--:|
| posta p50 / p95 / p99 ms | 2,3 / 45 / 138 | 0,04 / 28 / 88 |
| foto p50 / p95 / p99 ms | 393 / 579 / 643 | 390 / 580 / 640 |
| posta, riaprendo l'archivio, p50 ms | 4,1 | 2,5 |

| | R | R8 |
|---|--:|--:|
| posta p50 / p95 / p99 ms | 4,4 / 81 / 239 | 3,9 / 74 / 224 |
| foto p50 / p95 / p99 ms | 727 / 1.105 / 1.208 | 646 / 959 / 1.051 |
| posta, riaprendo l'archivio, p50 ms | 62 | 16 |

H è più lenta di D3 perché in lettura ricodifica tutti i coefficienti, ma non ha dizionari da
caricare: riaprire l'archivio costa pochi millisecondi.

1.000 richieste, seme 42 (941 file distinti nella posta, 305 nelle foto), pagine in cache. La
riapertura usa 100 richieste e rilegge da 20 a 34 byte per byte restituito (il dizionario); ad
archivio aperto circa 1. La prova «a freddo» scarta solo le pagine dell'archivio e non è
verificabile: i valori sono in `latency.jsonl`.

Costo per punto di spazio guadagnato su B1:

- posta, H: circa 11 ms di p95 e 230 MiB di RAM di estrazione per punto;
- foto, H: circa 330 ms di p95 e 1,5 GiB di RAM per punto;
- posta, R: circa 6 ms di p95 e 110 MiB di RAM di estrazione per punto;
- foto, R: circa 67 ms di p95 e 250 MiB di RAM per punto;
- posta, D6: circa 10 ms di p95 e 420 MiB di RAM di estrazione per punto;
- foto, D3: circa 1 s di p95 e 8 GiB di RAM per punto.

## Domanda 4: archivio offline, modulo HyperFS o solo deduplica a byte

- **HyperFS, dati vivi: solo deduplica a byte** (file identici; B2 aggiunge 0,7% sulla posta senza
  ricodificare la scansione).
- Per un archivio offline o dati freddi la scelta è **R**: 12–16% in più della sola deduplica. In
  cambio c'è un modello condiviso da conservare e proteggere, e un'estrazione a circa 800–900 MiB/s
  con 100 thread. Se serve che ogni file sia indipendente resta H (1,8–4%).
- Un modulo kernel che ricodifica Huffman a ogni lettura non è giustificato da queste misure: se
  mai, è lavoro per il demone, su file che non vengono letti.

## Lavori collegati

La prima stima su Huffman, fatta con `jpegtran -optimize` (1,47% sulle foto, 4,21% sulla posta, senza
i progressivi), concorda con H. La codifica aritmetica di `jpegtran`, solo come riferimento
(esclusa dal mandato), darebbe il 13,0% e il 12,4%.

[ROMP](https://arxiv.org/abs/1912.11145) dichiara circa il 15% su JPEG standard (13% su quelli
ottimizzati) con ricostruzione identica bit per bit: la ricostruzione fatta qui (R) è in linea, 13,0%
sulla posta e 16,5% sulle foto. Sulle stesse raccolte R supera anche il riferimento aritmetico di
`jpegtran`, misurato però su un insieme non identico.

Controllati solo tramite ricerca: [Koroteev et al.](https://arxiv.org/abs/2310.10517) trovano, su 18
immagini, correlazioni deboli fra le posizioni dei coefficienti;
[Luo et al.](https://arxiv.org/abs/2303.02666) predicono le distribuzioni con reti neurali per la
codifica aritmetica.

## JPEG XL, e JPEG XL con ROMP

Il mandato escludeva JPEG XL; questa prova è stata chiesta dopo. `cjxl --lossless_jpeg=1 -e 7`
(0.10.3) su ogni JPEG distinto, ritorno con `djxl` confrontato byte per byte (`jxl.py`).

**ROMP non si può applicare dopo JPEG XL**: lavora sui simboli di Huffman di un JPEG, e il file
JPEG XL è un altro formato, già codificato per contesti. Un secondo stadio generico non trova nulla
(zstd -19 sul risultato: −0,04% sulla posta, meno di 0,001% sulle foto). Riconvertire in JPEG e poi
applicare R equivale a R da solo. Si può invece scegliere per ogni file il più corto dei due.

| Byte, JPEG distinti | foto | Δ | posta | Δ |
|---|--:|--:|--:|--:|
| originali | 3.005.635.305 | — | 714.173.060 | — |
| R, modello compreso | 2.510.782.975 | −16,5% | 621.363.620 | −13,0% |
| **JPEG XL** | **2.479.859.514** | **−17,5%** | **566.034.831** | **−20,7%** |
| il migliore per file, modello compreso | 2.480.607.682 | −17,5% | 566.623.756 | −20,7% |

- R vince su nessuna foto e su 308 file della posta, dove recupera meno di quanto pesa il modello:
  **la combinazione non conviene**.
- JPEG XL tratta anche i progressivi, che R lascia interi; 103 file della posta (16,0 MB) restano
  originali perché non tornano identici o non diventano più piccoli.
- I tempi di ricostruzione sono nella sezione che segue, misurati allo stesso modo per tutti.
- Se JPEG XL è ammesso, per i dati freddi è la scelta migliore; R resta per chi vuole tenere la
  codifica JPEG o non portarsi dietro un decodificatore grande.

## Servire il JPEG originale: JPEG XL, ROMP e packJPG

Misure del 25 dicembre 2026. Il file si conserva ricompresso e a chi lo chiede si restituisce il JPEG
originale, byte per byte. Tre modi: JPEG XL (`cjxl` 0.10.3 `-e 7`, decodifica con libjxl), ROMP
(variante R) e [packJPG](https://github.com/packjpg/packjpg) 2.5n (commit `584297f`, LGPL-3).
La decodifica avviene per tutti **dentro il processo** (`jpegbench`, `jxlserve`, `pjgserve`), con le
stesse richieste (stesso seme) e lo SHA-256 controllato. In scrittura ogni file è verificato al
ritorno. **Zero errori di rilettura.**

| Spazio | foto | Δ | posta | Δ |
|---|--:|--:|--:|--:|
| originali distinti | 3.005.635.305 | — | 714.173.060 | — |
| ROMP (modello e indice compresi) | 2.510.809.078 | −16,5% | 621.986.198 | −12,9% |
| JPEG XL | 2.479.859.514 | −17,5% | 566.034.831 | −20,7% |
| packJPG | **2.372.431.621** | **−21,1%** | **543.355.454** | **−23,9%** |

JPEG XL e packJPG sono la somma dei file, senza indice. Restano in originale 103 immagini della posta
con JPEG XL e 33 con packJPG; nessuna foto.

| Scrittura, 64 in parallelo (tempo / CPU) | foto | posta |
|---|--:|--:|
| ROMP (addestramento compreso) | 29 s / 1.034 s | 10 s / 295 s |
| JPEG XL | 18 s / 1.058 s | 9,5 s / 418 s |
| packJPG | 30 s / 1.545 s | 8,7 s / 405 s |

Lettura di un file alla volta, in millisecondi (p50 / p95 / p99):

| | foto | posta |
|---|--:|--:|
| file non compresso | 1,5 / 2,8 / 4,2 | 0,02 / 0,36 / 1,0 |
| ROMP | 730 / 1.105 / 1.209 | 4,3 / 80 / 232 |
| JPEG XL, 1 thread | 475 / 638 / 676 | 3,8 / 65 / 195 |
| JPEG XL, 8 thread | 230 / 287 / 298 | 4,2 / 53 / 139 |
| packJPG | 2.336 / 3.735 / 4.268 | 18 / 325 / 631 |

Sulle foto packJPG è misurato su 300 richieste invece di 1.000; ROMP e JPEG XL rimisurati sulle
stesse 300 danno valori quasi uguali. packJPG non divide un file fra più thread.

Tutti i file, richiesti in parallelo (MiB/s restituiti):

| thread | 1 | 8 | 32 | 64 | 128 |
|---|--:|--:|--:|--:|--:|
| foto, ROMP | 12 | 95 | 355 | 642 | **895** |
| foto, JPEG XL | 20 | 152 | 503 | 715 | 571 |
| foto, packJPG | 3,8 | 30 | 109 | 190 | 242 |
| posta, ROMP | 13 | 100 | 385 | 710 | **937** |
| posta, JPEG XL | 16 | 127 | 459 | 717 | 728 |
| posta, packJPG | 3,6 | 29 | 110 | 201 | 265 |

Memoria massima a 128 thread (foto / posta): ROMP 4,5 / 1,7 GiB, JPEG XL 13 / 9,4 GiB, packJPG
15 / 12 GiB.

**Scelta.** Per i file archiviati che qualcuno può ancora aprire, JPEG XL. packJPG solo per un
archivio quasi mai riletto: in più di JPEG XL fa risparmiare 107 MB sulle foto e 23 MB sulla posta,
e una foto richiede oltre 2 secondi. ROMP solo se conta servire moltissimi file insieme con poca
memoria. In tutti i casi la ricompressione ha senso solo per i file inattivi, e il decodificatore
sta nel demone, non nel modulo.

La macchina è condivisa con altri lavori: piccole differenze sui tempi non contano. Dati:
`tools/jpegbench/risultati/serve.jsonl` e `serve-packjpg.jsonl`.

## Lepton, imDedup e Wu et al.

Stesse raccolte della sezione precedente (322 foto, 3.005.635.305 byte; 2.460 JPEG distinti di posta,
714.173.060 byte). Le foto e la posta sono dati privati: qui ci sono solo aggregati, la misura non è riproducibile
da altri sugli stessi file. Ogni file riletto è stato confrontato con l'originale (SHA-256): nessuna differenza.
Risultati in `tools/jpegbench/risultati/lepton.jsonl` e `imdedup-wu.jsonl`.

| Metodo | Spazio risparmiato, foto / posta | p50 foto / posta | p95 foto / posta | Migliore lettura parallela, MiB/s |
|---|---|---|---|---|
| Lepton, 8 partizioni | 20,9 % / 22,85 % | 107 / 13 ms | 171 / 46 ms | 691 / 787 |
| Lepton, 1 partizione | 21,18 % / 23,81 % | 764 / 10,5 ms | 1.149 / 123 ms | 600 / 664 |
| imDedup | 0 % / 2,6 % | 1,7 / 0,03 ms | 5,7 / 24 ms | non confrontabile / 753 |
| Wu, catene libere | 17,0 % / 18,8 % | 2,9 s / 8,7 ms | 11,7 s / 208 ms | 105 / 331 |
| Wu, catene di 1 | 16,6 % / 18,7 % | 1,4 s / 8,7 ms | 3,1 s / 169 ms | 222 / 354 |

- **Lepton**: libreria `microsoft/lepton_jpeg_rust` (commit `ce95840`, Apache-2.0) dietro un'interfaccia C minima.
  45 JPEG di posta restano originali.
- **imDedup** (Deng et al., ICDE 2022): Feature Map, differenze per blocchi DCT, blocchi nuovi riscritti in JPEG,
  come nell'articolo; per le istruzioni si usa zstd invece di FSE/Huffman. Fra le 322 foto non trova immagini simili
  e le lascia intatte: la velocità di lettura lì è quella di un file non compresso. Sulla posta 530 immagini hanno
  una base, catena massima 4. Serve solo dove ci sono quasi-copie.
- **Wu et al.**: è una **ricostruzione** da materiale divulgativo, non il programma degli autori, e i numeri non
  vanno attribuiti a loro. Dello schema originale restano l'albero di predizione, l'allineamento geometrico e
  fotometrico, la scelta intra/inter e la codifica dei residui DCT. Candidati, punti di Harris, RANSAC, blocchi
  16×16, modi intra, ricerca al mezzo pixel, codificatore e contesti sono scelte nostre. Il guadagno viene quasi
  tutto dalla codifica dei coefficienti: limitare le catene a 1 costa 0,4 punti sulle foto. 217 JPEG di posta
  restano originali.

I tempi di Wu con catene di 1 si sono sovrapposti in parte alla prova di `lfc`; lo spazio non ne risente.

## Il salto a bassa frequenza predice i segni? (`lfc`)

Ipotesi provata: un salto forte fra i DC di due blocchi adiacenti rende più probabile che i coefficienti AC
omologhi abbiano segno opposto. Canale Y delle 322 foto (`segni`, `risultati/lfc-segni.txt`); le fasce sono
|salto| ≤ mediana, ≤ p90, oltre.

| Salto | Segno opposto, frequenze pari | Frequenze dispari |
|---|---|---|
| basso | 45,7 % | 52,9 % |
| medio | 46,7 % | 51,4 % |
| alto | 49,5 % | 50,1 % |

L'ipotesi **non regge**: con il salto forte il segno è casuale. Sottrarre il coefficiente del vicino moltiplica
l'energia del residuo per 1,69 e abbassa gli zeri dal 48,7 % al 43,2 %. I predittori di bordo invece azzeccano il
segno nel 66 % (continuità alla Lepton) e nel 70 % dei casi (gradiente dei DC vicini).

`lfc` non sottrae nulla: usa le predizioni solo come contesto di un codificatore aritmetico, con più modelli
combinati da un mescolatore (con un contesto unico, sommare indizi peggiorava per diluizione). Tutte le varianti
rileggono identiche al byte (`risultati/lfc.jsonl`).

| Indizi oltre ai coefficienti vicini | Spazio risparmiato |
|---|---|
| nessuno | 19,29 % |
| salto LF | 19,60 % |
| DC di tutti i vicini | 19,79 % |
| continuità sul bordo | 20,55 % |
| i tre insieme | 20,78 % |
| continuità sul bordo, DC codificato per ultimo | 21,45 % |

La versione migliore produce un archivio dello 0,34 % più piccolo di Lepton a 1 partizione, ma legge in 3,1 s
(p50; p95 4,9 s) contro 0,76 s, e contro 0,11 s di Lepton a 8 partizioni. **Per servire i file resta preferibile
Lepton a 8 partizioni.**

Limiti:

- il tasso di apprendimento e il limite dei contatori sono regolati su 33 delle 322 foto (una ogni dieci);
- il mescolatore è in virgola mobile: la rilettura è garantita solo con lo stesso eseguibile. Un file system
  richiederebbe aritmetica intera;
- non fatti: intervalli di confidenza, corpus diviso per categorie, sorgenti senza perdita, libjxl modificato,
  geometria VarDCT (nei JPEG i blocchi sono tutti 8×8).

Dalla lettura dei sorgenti di libjxl (ramo principale, tramite una sintesi, da verificare riga per riga): il formato
permette di scegliere i contesti AC in base a soglie sui DC; la transcodifica dei JPEG le usa, la compressione
VarDCT con perdita no.

## Regularized OMP sui blocchi DCT: provato, non conviene

È un altro «ROMP»: *Regularized Orthogonal Matching Pursuit* (Needell e Vershynin), proposto per
descrivere ogni blocco con pochi atomi di un dizionario più il resto esatto. Non ha a che fare con le
varianti R / R8. `omp.cpp` confronta, sui 63 coefficienti AC dei blocchi non nulli, i bit del blocco
codificato com'è con quelli di indici, pesi e resto. 60.000 blocchi di addestramento, 20.000 di
verifica presi da file diversi (seme 42); luminanza e crominanza separate; 256 e 1.024 atomi
(blocchi campionati o k-means); s = 1, 2, 4; f = 4.

Le stime sono a favore del dizionario: entropia ideale, dizionario non contato, nessun contesto fra
blocchi, selettore che tiene il blocco originale quando conviene.

| Guadagno massimo sui bit AC | foto | posta |
|---|--:|--:|
| ROMP | 0,17% | 0,89% |
| OMP | 0,74% | 1,53% |
| ROMP con indici e pesi gratis | 18,8% | 16,1% |

- ROMP usa il dizionario al più sul 9% dei blocchi nelle foto e sull'11% nella posta; OMP, che
  sceglie meno atomi, fa sempre meglio.
- Sul file intero il guadagno sarebbe minore: mancano DC, testate e dizionario.
- **Decisione: non si costruisce il formato con ROMP per i JPEG.** Audio e video non sono stati
  provati.
- Non provati: K-SVD, più di 1.024 atomi, s maggiore di 4.

Comandi (valori grezzi in `risultati/omp.jsonl`):

    g++ -std=c++23 -O3 -march=native -fopenmp omp.cpp -o omp -ljpeg
    OMP_NUM_THREADS=64 ./omp <raccolta>.jsonl

## PDF: i JPEG dentro i documenti

Allegati PDF della stessa posta: 11.446 file (8.221.679.374 byte), 2.494 distinti
(1.651.962.691 byte), 1.198 dei quali con almeno un JPEG. Si estraggono i flussi scritti tali e quali
(`DCTDecode` come unico filtro); il resto del PDF si conserva byte per byte. I flussi sono 23.720,
di cui 21.164 distinti (745,6 MB). Il modello di R è addestrato su questi.

| Variante | Archivio | Δ vs B1 | p95 lettura | Estrazione 100 thread |
|---|--:|--:|--:|--:|
| B1 PDF identici | 1.652.694.213 | — | 0,47 ms | 24.477 MiB/s |
| P scomposto, flussi ripetuti una volta | 1.471.774.454 | −10,95% | 1,3 ms | 20.932 MiB/s |
| **PR** (20 livelli) | **1.350.163.454** | **−18,31%** | 228 ms | 1.197 MiB/s |
| PR8 (8 livelli) | 1.353.852.859 | −18,08% | 218 ms | 1.262 MiB/s |

- Il primo guadagno (181 MB) **non richiede ricodifica**: è la stessa immagine che compare in PDF
  diversi. FastCDC può trovarne una parte, ma qui non è stato confrontato.
- R sui soli flussi: 745,6 → 624,0 MB, −16,3% (modello di 1,2 MB compreso). Restano originali 1.112
  flussi (65,6 MB): non gestiti dal lettore o non più piccoli.
- Verifica 20% (file distinti estratti a caso, seme 42): B1 355,46 MB, P 342,70, PR 312,98, PR con
  il modello dello sviluppo 314,29. Il guadagno di R su P resta (−8,7% → −8,3%).
- Per dimensione, PR contro B1 con file casuali: 10 file −8,5%, 100 −11,6%, 1.000 −13,6%, tutti
  −18,3%.
- La lettura mediana resta sotto il millisecondo (molti PDF non hanno JPEG), la coda no. PR usa fino
  a 11 GiB di RAM in creazione.
- Zero differenze sugli 11.446 file estratti, per tutte e quattro le varianti. 4.800 archivi delle
  fixture con un bit invertito non hanno fatto cadere il lettore.

**Confronto con zstd -3 per file** (`pdfzstd.py`, calcolato sui file distinti, senza indice):

| Forma | MB | Δ |
|---|--:|--:|
| PDF interi compressi | 1.399,5 | — |
| scomposti: resto e flussi distinti compressi | 1.274,4 | −8,9% |
| scomposti: resto compresso, flussi in R | 1.223,7 | −12,6% |

È il confronto da guardare per HyperFS: il banco di P e PR non comprime la parte non JPEG
(725 MB, che zstd porta a 600). Contro flussi già passati da zstd (674,7 MB) R vale il 7,5%.

Non coperti: JPEG sotto un secondo filtro (per esempio `FlateDecode` sopra `DCTDecode`), immagini in
altri formati e PDF cifrati, che restano come sono. La quota di byte in questi casi non è misurata.

## Prestazioni

Macchina: 2 × AMD EPYC 7543 (64 core, 128 thread, 2 nodi NUMA), 188 GB di RAM, volume SSD su
controller MR9560-16i, ext4, kernel 6.19.9, GCC 14.3.1, libjpeg-turbo 3.1.3, OpenSSL 3.5.5.

Estrazione di tutta la raccolta, MiB/s di JPEG originali (mediana di 5 dopo un riscaldamento, senza
scrittura su disco):

| thread | 1 | 8 | 32 | 64 | 100 |
|---|--:|--:|--:|--:|--:|
| posta B1 | 1.493 | 10.035 | 22.797 | 25.339 | 26.263 |
| posta D3 | 44 | 347 | 1.284 | 2.239 | 2.741 |
| posta D6 | 38 | 301 | 1.129 | 1.942 | 2.302 |
| foto B1 | 1.452 | 10.352 | 24.157 | 19.832 | 15.766 |
| foto D3 | 38 | 294 | 1.076 | 1.862 | 2.237 |
| foto D6 | 36 | 276 | 1.005 | 1.709 | 1.899 |
| posta H | 23 | 185 | 695 | 1.236 | 1.537 |
| posta HS | 45 | 354 | 1.354 | 2.509 | 3.136 |
| foto H | 23 | 181 | 668 | 1.187 | 1.466 |
| foto HS | 24 | 182 | 676 | 1.201 | 1.468 |
| posta R | 13 | 99 | 381 | 704 | 852 |
| posta R8 | 14 | 112 | 423 | 770 | 923 |
| foto R | 12 | 96 | 356 | 641 | 807 |
| foto R8 | 14 | 110 | 408 | 729 | 912 |

- Creazione dell'archivio, posta D3: 158 s con 1 thread, 24 con 8, 9 con 64, 10 con 100. Foto D3:
  90 s con 8, 29 con 100. B1 sta fra 1 e 5 s (misurato con una lettura dei file poco efficiente).
- Creazione con H: posta 12 s con 8 thread e 4 con 100 (1,5 e 7 GiB); foto 51 e 14 s (4 e 14 GiB).
- Creazione con R (100 thread): posta 12 s e 11 GiB, foto 26 s e 17 GiB; R8 10 s e 7,4 GiB, 24 s
  e 14 GiB. Estrazione: 1,1–1,5 GiB di RAM sulla posta, circa 4 GiB sulle foto.
- RAM con 100 thread: estrazione foto 4 GiB, creazione 17 GiB (25 GiB per D7).
- NUMA (D6): con 16 thread un nodo solo è l'1–2% più veloce; con 64 l'interleave sui due nodi rende
  il 20% (foto) e il 40% (posta) in più.
- Il tempo di apertura, CPU, RAM di picco e il costo dello SHA-256 sono nei file JSONL. I file
  temporanei non sono stati misurati; il limite di memoria (`--max-mem-gib`) non è stato usato.

## Corruzione e aggiornamenti

Un bit invertito a metà del primo dizionario viene sempre rilevato dallo SHA-256 del dizionario.
Ignorando il controllo, i file che non tornano sono:

| | D3 | D6 | D3-8M | D3-file |
|---|--:|--:|--:|--:|
| posta | 8 | 6 | 12 | 5 |
| foto | 11 | 98 | 2 | 1 |

I gruppi limitati contengono il danno sulle foto, non sempre sulla posta. Con le tabelle comuni di
HS cade tutto ciò che le usa (319 file su 322 nelle foto, 4.095 nella posta); con H non c'è niente
di condiviso. In R il modello è condiviso, ma un bit rotto tocca solo una tabella: posta 39 file
(R8 2), foto 4 (R8 117); il controllo SHA-256 del modello lo rileva sempre. 1.600 archivi delle fixture con un bit invertito a caso (H, HS, D3, D6, controllo del
dizionario disattivato) non hanno mai fatto cadere il lettore, dopo una correzione: con tabelle HS
illeggibili andava in crash.
Altri 3.200 con R e R8, con e senza il controllo, senza cadute.

Aggiunte e rimozioni riscrivono **tutto** l'archivio: non c'è aggiornamento sul posto e le voci di
dizionario non hanno riferimenti stabili. Togliendo il 10% dei file distinti, posta D3 passa da
701,1 a 635,4 MB (12 s), foto D3 da 2.995 a 2.696 MB (46 s); i superstiti sono stati verificati.

## Correttezza

`test.sh` passa. Coefficienti confrontati con libjpeg: foto 322 file, 0 diversi; posta 8.881 file,
0 diversi, 989 non gestiti (853 progressivi, 116 per numero di intervalli, 20 scansioni anomale o
troncate). In nessun archivio un file non gestito viene perso: resta intero.

## Non fatto

- D4 (maschera dei non nulli): richiede una nuova codifica delle ampiezze; l'analisi dà un tetto
  di 32,6 MB sulla posta e 61 sulle foto, non misurato.
- D5 (colonne): scartata, le colonne si ripetono meno delle righe (34% contro 38% nelle foto, 44%
  contro 53% nella posta); misurati solo i segmenti da 16.
- Huffman per file insieme ai dizionari; R con addestramento su una raccolta di origine diversa.
- R con decodifica parallela dentro il singolo file (i tempi di lettura sono a un thread per file).
- D6 a due livelli; classificazione per orientamento; D3 con DC assoluto come variante separata.
- Raffiche vere non isolate: gli spostamenti di pochi pixel sono provati solo sulle fixture.
- Il manifesto non assegna il gruppo di scatti: lo deriva `split.py`.
- «Nodi visitati» non si applica: l'archivio non ha un albero.

## Comandi eseguiti

    ./jpegbench inventory --input <cartella> --out <raccolta>.jsonl
    ./jpegbench analyze --manifest <raccolta>.jsonl --out stats-<raccolta>
    sh run.sh <raccolta>.jsonl out-<raccolta> <varianti>        # --threads 100
    sh scale.sh posta.jsonl scale-posta 10 100 1000 9870
    sh scale.sh foto.jsonl scale-foto 10 100 322
    sh perf.sh posta.jsonl out-posta perf-posta
    PACK_THREADS="8 32 100" sh perf.sh foto.jsonl out-foto perf-foto
    JB_ARGS="--threads 100" sh run.sh <raccolta>.jsonl out-<raccolta> B1 R R8
    ./jpegbench pack --manifest test.jsonl --dict-from dev.jsonl --variant R --out tmp.arc
    ./jpegbench latency --manifest <raccolta>.jsonl --n 1000 [--cold]
    ./jpegbench selftest --manifest <raccolta>.jsonl
    ./jpegbench report --run <cartella-prova> --out risultati
    make jxlserve && make pjgserve PACKJPG=<sorgenti packJPG>/source      # dopo `make lib` lì
    python3 jxlenc.py <raccolta>.jsonl <cartella> <elenco>
    ./jxlserve latency <elenco> 1000 1        ./jxlserve unpack <elenco> 64
    ./pjgserve pack <sorgenti> <cartella> <elenco> 64    ./pjgserve latency <elenco> 1000
    make lepserve imdedup wu lfc segni
    ./lepserve pack <sorgenti> <cartella> <elenco> 64 8   ./lepserve latency <elenco> 1000
    ./imdedup pack <sorgenti> <cartella> 64 0             ./wu pack <sorgenti> <cartella> 64 [profondita']
    ./lfc pack <sorgenti> <cartella> 32 12                ./lfc unpack <sorgenti> <cartella> 32 12
    ./segni <sorgenti> 12

La divisione sviluppo/verifica e le misure a dizionario congelato sono state rifatte dopo due
correzioni: le foto finivano tutte in un solo gruppo, e il dizionario congelato contava le copie
identiche come riuso. Base: commit `7c70036` più le modifiche poi registrate in `0c42d34`; R e R8 su `0c42d34` più modifiche
non ancora registrate.

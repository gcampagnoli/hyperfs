# Classificatore del contenuto e codec a plugin

## Cosa c'è (spazio utente, `user/formats/`)

- `hfs_format_plugin.h`: interfaccia C di un plugin: `probe` (tipo dall'intestazione), `split` (tratti codificati) e
  `join` (ricostruzione). L'host accetta un tratto solo se `join` restituisce gli stessi byte.
- `base64.hpp`: l'unico codec integrato.
- `plugin_headers.cpp` → `formats/hfsfmt_headers.so`: riconoscimento dei formati comuni, caricabile.
- `mp3.hpp`, `plugin_mp3.cpp` → `formats/hfsfmt_mp3.so`: MP3 riconosciuti dai frame (tre consecutivi coerenti, o ID3v2).
- `registry.hpp`: carica i plugin e classifica un file e, ricorsivamente, i tratti decodificati.
- `hyperfsd --identify CARTELLA`: classifica in idle i file inattivi (fino a 16 MiB, 256 MiB per periodo). Registra
  soltanto i totali; il risultato non è ancora salvato nel volume. Prova: `tools/vm/run-vm-daemon-identify-test.sh`.
- `hyperfs-formats` (stessi totali fuori dal demone), `hyperfs-b64probe`, `hyperfs-jpegprobe` (misure).

## Base64 nel formato e nel modulo (implementato)

- Un tratto base64 è un nodo di sequenza con codec (`hfs_seq_item.enc`, `width`, `eol`): i figli sono i chunk del
  contenuto decodificato, `len` è la lunghezza codificata. Un nodo copre al massimo 88 KiB decodificati (121 KiB nel
  file). Feature `HFS_INCOMPAT_CODEC`: un modulo vecchio non monta il volume.
- Il modulo ricodifica il tratto e lo confronta con il file prima di accettarlo; richieste alterate danno EINVAL.
- Lettura: si decodifica il nodo intero (una lettura di 4 KiB a caso costa fino a 88 KiB di decompressione).
- Ripristino, snapshot, conteggio dei riferimenti e `fsck` trattano il nodo come le altre sequenze; la deduplicazione
  gerarchica lo considera opaco. Due allegati uguali condividono i chunk, non il nodo (circa 0,4 KiB a nodo).
- Spento di predefinito: `hyperfs-ctl pack --base64`, `hyperfsd --base64 on`.
- Prova: `tools/vm/run-vm-b64-test.sh`.

Non implementato: registrazione di codec da moduli aggiuntivi (oggi il solo codec è il base64, dentro `hyperfs.ko`).

## Posta vera, campione di 9 142 messaggi (2,99 GB), dentro il base64

pdf 1,09 GB; ole (doc/xls/msg) 395 MB; jpeg 332 MB; zip/office 257 MB; non riconosciuti 45 MB; altro < 35 MB.

## Dizionario di blocchi DCT condiviso fra JPEG: misurato, non conviene

914 JPEG distinti (270 MB), 36,4 milioni di blocchi 8×8, 14,3 milioni distinti.

- Un blocco costa in media 53 bit di coefficienti AC; un riferimento al dizionario ne costa 19.
- I blocchi che si ripetono sono quelli poveri (cielo, fondo, bordi), già quasi gratuiti: fra quelli con almeno 6
  coefficienti solo il 5,4 % è una ripetizione.
- Guadagno massimo: **2,6 %** dei JPEG (limite superiore: ignora il bit di segnalazione e la struttura ad albero).

Ricodifica senza perdita per singolo file (JPEG XL, `cjxl --lossless_jpeg=1`): **−20,5 %**, 909 file su 914 tornano
identici byte per byte, 5 no (vanno lasciati come sono). Misurata la sola dimensione, non la CPU di ricostruzione.

Sul campione intero: 20,5 % di 270 MB ≈ 55 MB su 1,24 GB (≈ 4,5 % oltre al base64).

## Progetto dei codec aggiuntivi (il punto 1 è fatto per il base64)

1. Formato: un'estensione PACKED può dire "codec C, ricetta R, contenuto = questi chunk". Il checksum resta sui byte
   originali del file, così un codec difettoso dà errore di lettura e non dati sbagliati.
2. Modulo: `hfs_codec_register(codec_id, join)` esportato; base64 dentro `hyperfs.ko`, gli altri in moduli separati
   (`hyperfs_codec_*.ko`) caricati con `request_module`. Senza il modulo il file non si legge (EOPNOTSUPP): va
   dichiarato nel superblocco quali codec il volume usa, e il montaggio li richiede.
3. Il demone trasforma solo dopo aver ricostruito e confrontato; il modulo riverifica allo scambio.
4. Accesso casuale: base64 si ricostruisce a tratti (righe fisse); JPEG XL richiede di ricostruire l'immagine intera,
   quindi serve un limite di dimensione e la cache.
5. Ricostruire JPEG XL in kernel significa portarci un decodificatore grande: l'alternativa è un codec più semplice
   (solo la ricodifica aritmetica dei coefficienti) o la ricostruzione in spazio utente. Da decidere dopo il base64.

PDF, Office e zip contengono tratti deflate: si possono aprire solo se si sa rigenerare lo stesso deflate. Non misurato.

## Misura su posta vera col volume (23 dicembre 2026, 9 142 messaggi, 2,99 GB, `bench/run-real-p1.sh`)

| | PACKED | PACKED con base64 |
|---|---|---|
| occupato (KiB) | 1 474 832 | 1 325 784 (−10,1 %) |
| byte memorizzati | 1 419 419 299 | 1 271 954 079 (−10,4 %) |
| chunk unici | 235 990 | 179 747 |
| archiviazione (s, circa) | 45 | 46 |
| lettura 1 / 8 / 32 thread (s, mediana di 3) | 20,0 / 2,57 / 2,18 | 18,2 / 2,22 / 1,03 |

Contenuto verificato con md5 su tutti i file, `fsck` pulito. Il guadagno è inferiore alla stima fuori dal volume
(−12,5 %): i gruppi da 88 KiB forzano confini che la stima non aveva. Un solo avvio per variante.

Regressioni col modulo nuovo (`work/build-layers/prove-b64.sh`): 39 prove su 40 superate, anche KASAN; `treelay` fallisce
come prima della modifica.

## Cartella di sole immagini (23 dicembre 2026): 322 JPEG, 3,0 GB, in media 9,3 MB

Solo numeri aggregati; letture sul posto, temporanei in RAM e cancellati. Misure fuori dal volume.

| Metodo | Byte | Guadagno | Note |
|---|---|---|---|
| PACKED di oggi (FastCDC + zstd) | 3 005 425 983 | 0,007 % | nessun file e nessun chunk ripetuto |
| dizionario di blocchi DCT condiviso | ≥ 2 991 300 000 | al più 0,48 % | limite superiore; 177 milioni di blocchi, 141 milioni distinti |
| JPEG XL senza perdita, per file (`-e 7`) | 2 479 859 514 | **17,5 %** | 322 su 322 identici byte per byte |

Ricostruzione con `djxl`, un thread: circa 19 MB/s (20 file, avvio del processo compreso), cioè circa mezzo secondo per
un'immagine da 9 MB. Compressione dell'intero insieme: 36 s con 16 processi.

## Scomposizione dei PDF allegati (23 dicembre 2026)

Posta reale, un messaggio su quattro (18 289), solo aggregati (`tools/misura_pdf.py`). 1 470 PDF distinti, 981 468 181 byte,
91 cifrati. Dentro: JPEG (`DCTDecode`) 54 %, flussi Flate 24 %, fax/JBIG2/JPX 9 %, il resto struttura e altri flussi.

Stessa catena di oggi (FastCDC + zstd) applicata a ciascuna forma; la ricetta è contata con 16 byte per flusso aperto.

| Forma | Byte memorizzati | Rispetto a oggi |
|---|---|---|
| A. PDF interi (oggi) | 762 603 116 | – |
| D. solo i JPEG ricodificati in JPEG XL | 686 547 857 | **−10,0 %** |
| B. JPEG, più i Flate che zlib ricrea identici | 686 648 723 | −10,0 % |
| C. limite: tutti i Flate aperti, senza i dati di correzione | 682 305 067 | −10,5 % |

- zlib ricrea identici il 42 % dei byte Flate (27 % dei flussi), ma aprirli non fa guadagnare nulla: espansi sono
  3,2 GB, che zstd a chunk di 8 KiB riporta circa alla dimensione di partenza.
- JPEG: 481 MB ricostruibili identici su 532, ridotti a 351 MB.
- Quindi un plugin PDF serve solo a trovare i flussi JPEG; non servono scomposizione Flate né preflate.
- Il guadagno esiste solo con un codec JPEG XL, che non c'è: ricostruzione in spazio utente, circa 19 MB/s per core.

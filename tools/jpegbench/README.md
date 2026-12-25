# jpegbench

Banco di prova in spazio utente: conviene condividere coefficienti DCT, sequenze di blocchi o
segmenti fra i JPEG di una raccolta, restituendo **gli stessi file, byte per byte**? Non tocca il
modulo, i dischi né le partizioni. Il rapporto è in
[docs/15-benchmark-jpeg-dct.md](../../docs/15-benchmark-jpeg-dct.md).

## Compilazione

Servono g++ con C++23 e OpenMP, libjpeg-turbo, libcrypto (OpenSSL), Python 3 con Pillow (solo per
le fixture).

    make

## Test

    ./test.sh /tmp/jpegbench-prova

Genera le fixture, controlla la DCT su blocchi sintetici e i coefficienti contro libjpeg, poi per
ogni variante crea l'archivio, lo estrae in un processo nuovo e confronta; infine inverte dati e
controlla che il danno sia rilevato.

## Uso

    ./jpegbench inventory --input <cartella> --out manifesto.jsonl
    ./jpegbench analyze   --manifest manifesto.jsonl --out <cartella>
    ./jpegbench pack      --manifest manifesto.jsonl --variant D3 --out a.arc
    ./jpegbench unpack    --archive a.arc --out <cartella>
    ./jpegbench verify    --manifest manifesto.jsonl --restored <cartella>
    ./jpegbench latency   --archive a.arc --n 1000 [--cold] [--reopen]
    ./jpegbench latency   --manifest manifesto.jsonl --n 1000      # lettura diretta (B0)
    ./jpegbench selftest  --manifest manifesto.jsonl
    ./jpegbench report    --run <cartella-prova> --out risultati

Opzioni: `--threads N`, `--max-mem-gib N`, `--order folder|time|random`, `--limit N`,
`--dict-from <manifesto>` (dizionario congelato), `unpack --no-write`, `unpack --ignore-dict-sha`
(solo per le prove di corruzione).

Il manifesto contiene percorsi e va tenuto in locale.

Script: `run.sh` (matrice su una raccolta), `scale.sh` (raccolte crescenti, ordini, sviluppo e
verifica), `perf.sh` (thread, NUMA, latenza, corruzione, aggiornamenti), `split.py` (divisione
80/20 per gruppi di scatti). La cartella di prova usata da `report` ha la forma
`out-<raccolta>/`, `scale-<raccolta>/`, `perf-<raccolta>/`, `stats-<raccolta>/`.

## Varianti

| Sigla | Cosa fa |
|---|---|
| B1 | deduplica dei file identici |
| B2 | condivide i segmenti originali del JPEG (tabelle, metadati, scansione) |
| B3-4k, B3-64k | blocchi fissi condivisi |
| D0 | ricetta senza dizionario (scansione senza byte di riempimento, da ricodificare) |
| D1 / D2 | dizionario di blocchi interi, locale al file / comune |
| D3 | DC a parte e dizionario dei 63 AC; suffissi: per file, cartella, 1/8/32 MiB, per DQT |
| D6, D6-file | dizionario di sequenze di 1–16 MCU |
| D7 | sceglie per file il meno costoso |
| H / HS | scansione con Huffman ottimizzato per file / tabelle comuni, riportata alle originali in lettura |
| R / R8 | tabelle di Huffman per contesto sul modello di ROMP, 20 o 8 livelli di energia (`romp.hpp`) |
| P | PDF scomposto: ogni flusso JPEG distinto una volta sola, il resto del file intatto (`pdf.hpp`) |
| PR / PR8 | come P, con i flussi JPEG in variante R / R8 |

`pdfzstd.py <manifesto>` confronta zstd -3 sul PDF intero e sul PDF scomposto (solo aggregati).

`jxl.py <manifesto> <archivio R>` confronta JPEG XL senza perdita (servono `cjxl` e `djxl`) con la variante R.
`jxlenc.py`, `jxlserve` (libjxl) e `pjgserve` (packJPG, sorgenti non inclusi) misurano il costo di restituire il JPEG
originale da un archivio ricompresso; comandi in `docs/15-benchmark-jpeg-dct.md`.

`lepserve` (Lepton), `imdedup`, `wu` (ricostruzione), `lfc` e `segni` confrontano altri modi di conservare un JPEG
e rileggerlo identico. Gli ingressi sono elenchi di righe `<percorso><TAB><sha256>`; risultati e limiti in
`docs/15-benchmark-jpeg-dct.md`.

`omp.cpp` è una prova a parte: sparse coding (OMP e Regularized OMP) dei blocchi DCT, esito negativo nel rapporto.

## Formato dell'archivio (`JPB1`)

Testata: dizionari (tipo, larghezza, voci, dati, SHA-256), tabella dei segmenti, indice dei file
(nome, lunghezza, SHA-256, metodo, dizionario, posizione, lunghezza); poi segmenti e dati dei
file. Un file la cui ricetta non è più piccola resta intero, come i JPEG non gestiti
(progressivi, aritmetici, 12 bit, troncati). La ricostruzione viene confrontata già in `pack`.

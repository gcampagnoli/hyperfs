# mp3bench

Prototipo in spazio utente: ricodifica senza perdita i coefficienti degli MP3 e restituisce **lo
stesso file, byte per byte**. Non tocca il modulo, i dischi né le partizioni. Il rapporto è in
[docs/16-ricompressione-mp3.md](../../docs/16-ricompressione-mp3.md).

## Compilazione e uso

Servono g++ con C++23 e libcrypto (OpenSSL).

    make
    ./mp3bench c brano.mp3 brano.hm3     # comprime, rilegge e solo allora scrive
    ./mp3bench d brano.hm3 brano.mp3     # ricostruisce, controllando lo SHA-256
    ./mp3bench test cartella             # andata e ritorno in memoria, senza scrivere
    ./mp3bench train cartella m.bin      # modello esterno dai brani della cartella
    ./mp3bench r brano.hm3 40000 4096 pezzo   # solo un intervallo del file

    --block KiB    blocchi indipendenti (per leggere a metà file)
    --model m.bin  modello esterno; serve lo stesso file per rileggere
    --threads n    per test

## Prove

    ./test.sh /tmp/mp3bench-prova brano.mp3

Serve ffmpeg con libmp3lame. Crea varianti (CBR, VBR, mono, 32 e 48 kHz, MPEG-2, senza
serbatoio, troncato, sporco, casuale, vuoto), verifica andata e ritorno e controlla che un
archivio guasto o troncato dia errore senza scrivere nulla.

## Come funziona

- `mp3.hpp`: legge i frame MPEG-1 Layer III, decodifica Huffman fino ai coefficienti quantizzati e
  li riscrive. Un frame che riscritto non coincide bit per bit resta com'è; così pure tag, byte
  estranei e spazi nel serbatoio di bit.
- `model.hpp`: codifica aritmetica binaria con 8 contesti mescolati (righe vicine, granulo
  precedente corretto per il guadagno, altro canale, posizione); i segni hanno un contesto loro
  (stessa riga nel canale 0 e nei due granuli precedenti). Solo aritmetica intera; la stessa
  funzione scrive e legge.
- `tables.hpp`: tabelle di Huffman di ISO/IEC 11172-3, numeri estratti da packMP3 (M. Stirner,
  LGPL-3.0).

Il formato `.hm3` è provvisorio: cambia a ogni ritocco del modello.

Paper e crediti: in fondo a [docs/16-ricompressione-mp3.md](../../docs/16-ricompressione-mp3.md).

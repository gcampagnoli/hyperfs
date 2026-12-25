# Ricompressione senza perdita degli MP3 (25/12/2026)

Domanda: l'idea usata sui JPEG (ROMP: ricodificare i simboli di Huffman con un modello a contesti)
vale anche per gli MP3? Prototipo: [tools/mp3bench](../tools/mp3bench/README.md).

## Materiale

100 brani, 825,9 MB, tutti a 320 kbps CBR. Una sola raccolta: i numeri valgono per questa.

## Risultati

| Metodo | Risparmio sul totale | Note |
|---|---|---|
| zstd -19, file per file | 0,37% | |
| packMP3 (commit e61c119) | 12,28% | termine di paragone, circa 3 MB/s per processo |
| mp3bench | 12,08% | per file da 10,98% a 14,24%, mediana 12,13% |

100 file su 100 ricostruiti identici; 790265 frame su 790265 interpretati. mp3bench: circa
1,3 MB/s per processo sia in compressione sia in lettura, con 32 processi in parallelo su una
macchina a 128 thread.

## Osservazioni

- Su un brano l'archivio è fatto per circa il 75% di grandezze dei coefficienti e per il 21% di
  segni, che non si comprimono.
- Con più contesti, un secondo insieme di pesi e una correzione finale il risparmio sui brani di
  prova si muoveva di centesimi: per andare oltre serve un'idea diversa, non più contesti.
- ROMP in senso stretto (tabelle di Huffman comuni scelte per contesto) non è stato provato. Qui il
  modello è adattivo e per file, senza dizionario comune.
- La lettura è sequenziale sull'intero file: per restituire un pezzo in mezzo bisogna decodificare
  tutto ciò che precede. Come foglia archivio servirebbe spezzare il flusso in blocchi
  indipendenti, pagando qualcosa in rapporto; non misurato.

## Cosa non è verificato

- MPEG-2 e 2.5 (sotto i 32 kHz) non sono interpretati: il file resta com'è.
- Blocchi corti e misti, CRC e tag ID3 voluminosi non hanno una prova mirata. L'andata e ritorno è
  comunque controllata con SHA-256.
- Il lettore di archivi guasti è provato su pochi guasti, non con fuzzing.

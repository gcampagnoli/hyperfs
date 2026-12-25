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
| mp3bench | 12,52% | per file da 11,34% a 14,58%, mediana 12,46% |

100 file su 100 ricostruiti identici; 790265 frame su 790265 interpretati. mp3bench: circa
1,3 MB/s per processo sia in compressione sia in lettura, con 32 processi in parallelo su una
macchina a 128 thread.

## Dove si risparmia

MB (10^6 byte) sull'intera raccolta. packMP3 è stato misurato con una copia strumentata, sommando
il costo di ogni simbolo per modello.

| Parte del file | Originale | packMP3 | mp3bench senza contesto dei segni |
|---|---|---|---|
| Grandezze dei coefficienti | 623,6 | 550,1 | 546,5 |
| Intestazioni e informazioni di lato | 28,6 | 9,9 | 11,0 |
| Fattori di scala | 16,4 | 10,9 | 10,8 |
| Segni | 155,3 | 151,7 | 156,2 |
| Riempimento e dati ausiliari | 2,0 | 0,3 | 0,1 |
| Conteggio dei valori piccoli | — | 1,5 | 1,5 |
| **Totale** | **825,9** | **724,4** | **726,1** |

## Osservazioni

- I segni si comprimono, al contrario di quanto scritto nella prima stesura: il segno di una riga
  dipende da quello della stessa riga nei granuli precedenti e nell'altro canale. packMP3 lo sfrutta;
  con un contesto analogo (canale 0 e due granuli precedenti) mp3bench è passato da 726,1 a 722,5 MB.
- Con più contesti sulle grandezze, un secondo insieme di pesi e una correzione finale il risparmio
  sui brani di prova si muoveva di centesimi.
- Restano circa 1,1 MB di distacco da packMP3 sulle informazioni di lato.
- ROMP in senso stretto (tabelle di Huffman comuni scelte per contesto) non è stato provato. Qui il
  modello è adattivo; quello esterno (sotto) ne fissa solo il punto di partenza.

## Blocchi indipendenti e modello esterno

Per leggere a metà file senza decodificare tutto ciò che precede, il file si spezza in blocchi
indipendenti (`--block`). Un modello esterno (`train`, `--model`) dà a ogni blocco le statistiche dei
contesti apprese su altri brani. Modello addestrato sui primi 2 MB di 80 brani, misure sugli altri 20
(164,6 MB, uno ogni cinque in ordine di nome), tutti ricostruiti identici.

| Blocco | Senza modello | Con modello | Lettura di 4 KiB (con modello) |
|---|---|---|---|
| file intero | 12,46% | 12,58% | 6,1 s |
| 1 MiB | 12,00% | 12,39% | 0,75 s |
| 256 KiB | 11,29% | 12,00% | 0,20 s |
| 64 KiB | 9,75% | 10,99% | 65 ms |

I tempi sono medie con 20 processi in parallelo. Il modello occupa 32 MiB (2,7 MB con zstd -19) e
ogni blocco ne fa una copia in memoria.

- Si trasferiscono solo le statistiche dei contesti: con i pesi del mescolatore il risultato
  peggiorava rispetto a non avere alcun modello.
- Un modello per classe di brani (k-means con 2 e 4 classi su 8 caratteristiche del segnale) non ha
  aggiunto nulla rispetto a uno unico. Era una prova di solo conteggio, non nel repository, su una
  sola raccolta a 320 kbps.

## Cosa non è verificato

- MPEG-2 e 2.5 (sotto i 32 kHz) non sono interpretati: il file resta com'è.
- Blocchi corti e misti, CRC e tag ID3 voluminosi non hanno una prova mirata. L'andata e ritorno è
  comunque controllata con SHA-256.
- Il lettore di archivi guasti è provato su pochi guasti, non con fuzzing.

## Lavori di riferimento

- X. Xu, Z. Akhtar, W. Lloyd, A. Ortega, R. Govindan, *Reducing Storage in Large-Scale Photo Sharing
  Services using Recompression*, [arXiv:1912.11145](https://arxiv.org/abs/1912.11145), 2019. È ROMP,
  per i JPEG: da qui la domanda di partenza. mp3bench non ne riprende il metodo (tabelle di Huffman
  comuni), solo l'idea di ricodificare i coefficienti in base al contesto.
- M. Mahoney, [*Adaptive Weighing of Context Models for Lossless Data
  Compression*](https://cs.fit.edu/media/TechnicalReports/cs-2005-16.pdf), Florida Institute of
  Technology, CS-2005-16, 2005. Il mescolamento di contesti della famiglia PAQ: mp3bench ne usa la
  variante con rete logistica e il codificatore aritmetico senza riporto, riscritti qui.
- P. Elias, *Universal codeword sets and representations of the integers*, IEEE Transactions on
  Information Theory 21(2), 1975. Il codice gamma, per gli interi senza limite.
- ISO/IEC 11172-3:1993 (MPEG-1 Audio). Formato Layer III, confini delle bande e tabelle di Huffman.

## Crediti

**[packMP3](https://github.com/packjpg/packMP3)**, di Matthias Stirner, © 2010–2014 Ratisbon
University e Matthias Stirner, licenza
[LGPL-3.0](https://github.com/packjpg/packMP3/blob/master/LICENSE) o successiva. Commit esaminato:
e61c119.

| Cosa | Come è stata usata |
|---|---|
| `source/huffmp3tbl.h` | i numeri (lunghezza e codice) delle tabelle di Huffman, estratti in `tools/mp3bench/tables.hpp` |
| `source/pmp3tbl.h` | controllo dei confini delle bande scritti in `mp3.hpp` |
| modello dei segni in `source/packmp3.cpp` | l'idea di usare il segno della stessa riga nei granuli precedenti e nell'altro canale; il codice di mp3bench è diverso e scritto qui |
| il programma | termine di paragone, compilato a parte e anche strumentato; non è nel repository |

Nessun altro codice di packMP3 è stato copiato. Le tabelle sono quelle dello standard, ma i numeri
sono arrivati da un file LGPL: se mp3bench venisse distribuito o integrato, va tenuta questa
attribuzione rispettando la LGPL, oppure le tabelle vanno ritrascritte dallo standard.

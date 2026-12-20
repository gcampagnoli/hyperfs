### Prova A: riferimento (Maildir su ext4; HyperFS senza ottimizzazioni)

| Insieme | File | Byte logici (MB) | ext4 occupato (MB) | ext4 netto del volume vuoto (MB) | HyperFS occupato (MB) | Popolamento ext4 (s) | Import HyperFS (s) |
|---|---:|---:|---:|---:|---:|---:|---:|
| rappresentativo | 3376 | 98.42 | 136.79 | 105.71 | 105.52 | 1.52 | 1.71 |
| ripetizioni | 100 | 20.54 | 33.13 | 20.91 | 20.96 | 0.39 | 0.39 |
| incomprimibile | 100 | 15.42 | 27.41 | 15.58 | 15.63 | 0.31 | 0.33 |

### Prove B, C, D, E: byte fisici stimati (payload + metadati + dizionari)

Metadati: 16 byte per riferimento, 64 per voce d'indice di chunk univoco, 64 per nodo condiviso (ipotesi del documento di progetto). I dizionari sono 32 KiB al massimo per gruppo.

| Insieme | Logico (MB) | B: dedup+zstd | C: B + sottoalberi | D: B + diz. per tipo | E: B + diz. ipergrafo (K = tipi) | E2: diz. ipergrafo K=domini | D2: diz. per dominio |
|---|---:|---:|---:|---:|---:|---:|---:|
| rappresentativo | 98.42 | 18.31 (18.6%) | 18.25 (18.5%) | 14.63 (14.9%) | 14.70 (14.9%) | 14.18 (14.4%) | 15.38 (15.6%) |
| ripetizioni | 20.54 | 0.36 (1.7%) | 0.30 (1.5%) | 0.15 (0.7%) | 0.16 (0.8%) | 0.31 (1.5%) | 0.36 (1.7%) |
| incomprimibile | 15.42 | 15.69 (101.8%) | 15.69 (101.8%) | 15.67 (101.6%) | 15.67 (101.6%) | 15.67 (101.6%) | 15.67 (101.6%) |

**Dettaglio per categoria (insieme rappresentativo, prova B):**

| Content-Type | File | Logico (MB) | Payload nuovo (MB) | Byte evitati dalla dedup (MB) |
|---|---:|---:|---:|---:|
| multipart/mixed | 332 | 78.38 | 11.55 | 59.37 |
| text/plain | 2360 | 11.94 | 4.07 | 0.95 |
| text/html | 684 | 8.09 | 1.70 | 2.27 |

B: 23253 chunk, 9468 univoci, 13785 duplicati (62.59 MB evitati), 63 conservati grezzi. Payload 17.33 MB + metadati 0.98 MB.
C: 1020 nodi condivisi, riferimenti 23253 -> 15500; metadati risparmiati 124048 B, costo dei nodi 65280 B, **netto 58768 B** (0.3% di B); profondita' massima 4, media per riferimento 0.213.
D: 3/3 dizionari accettati (guadagno >= 5% sul campione di VALUTAZIONE, separato da quello di addestramento); risparmio su B 3.68 MB.
E (K = 3 come i tipi di contenuto): partizionatore Mt-KaHyPar; taglio dell'ipergrafo 1912 contro 437 del raggruppamento per tipo; totale E 14.70 MB contro D 14.63 MB (differenza -0.07 MB a favore di E se positiva); partizionatore interno: 15.50 MB.
E2 (K = 13 come i domini dei mittenti): ipergrafo 14.18 MB contro dominio 15.38 MB: **risparmio dell'ipergrafo sul raggruppamento semplice 1.20 MB** (7.8%); taglio 9383 contro 17858.
E con C: 14.64 MB.
Ricostruzione integrale: 3576 file ricostruiti dai chunk, 0 diversi.

**Risorse dell'analizzatore (insieme rappresentativo):**

| Prova | CPU (s) | Durata (s) |
|---|---:|---:|
| B | 0.92 | 0.92 |
| C | 1.05 | 1.05 |
| D | 1.78 | 1.79 |
| E | 8.65 | 5.48 |

RAM massima del processo: 244 MB. Energia incrementale: **non misurata** (VM senza contatori).

### Prova F: traffico di posta durante l'ottimizzazione (VM, kernel dist, immagine su file)

Traffico: consegna con `fsync` + rinomina in `cur/` + lettura, ~3 ms di pausa fra messaggi; 12 s per fase. P0 = solo traffico; P1 = traffico + ottimizzatore (`hyperfsd analyze --loop`) senza cortesia; P2 = come P1 con cortesia (priorita' CPU/I/O minima + sospensione quando altri processi usano il volume). Mediana delle ripetizioni; fra parentesi il minimo-massimo.

**1 vCPU, 3 ripetizioni**

| Fase | Operazione | Messaggi/s | p50 (ms) | p99 (ms) | max (ms) |
|---|---|---:|---:|---:|---:|
| P0 | consegna | 14.6 (14.1-16.9) | 54.9 (54.9-55.0) | 639.0 (113.3-871.9) | 895.0 (343.1-976.8) |
| P0 | sposta | 14.6 (14.1-16.9) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) |
| P0 | leggi | 14.5 (14.1-16.8) | 0.0 (0.0-0.0) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) |
| P1 | consegna | 17.1 (16.9-18.0) | 52.5 (47.0-55.2) | 112.4 (97.0-113.5) | 129.9 (121.8-230.4) |
| P1 | sposta | 17.1 (16.9-18.0) | 0.0 (0.0-0.0) | 0.0 (0.0-0.0) | 0.1 (0.0-0.1) |
| P1 | leggi | 17.0 (16.8-17.9) | 0.0 (0.0-0.0) | 0.0 (0.0-0.0) | 0.0 (0.0-0.0) |
| P2 | consegna | 16.8 (16.4-17.6) | 54.9 (54.8-55.0) | 146.0 (112.5-152.9) | 388.5 (155.1-530.1) |
| P2 | sposta | 16.8 (16.4-17.6) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) |
| P2 | leggi | 16.7 (16.3-17.5) | 0.0 (0.0-0.0) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) |

- ripetizione 1: file analizzati durante il traffico P1 = 0, P2 = 0; tempo dall'avvio del traffico alla prima sospensione = 3.64 s
- ripetizione 2: file analizzati durante il traffico P1 = 0, P2 = 0; tempo dall'avvio del traffico alla prima sospensione = 3.54 s
- ripetizione 3: file analizzati durante il traffico P1 = 0, P2 = 0; tempo dall'avvio del traffico alla prima sospensione = 3.56 s

**2 vCPU, 3 ripetizioni**

| Fase | Operazione | Messaggi/s | p50 (ms) | p99 (ms) | max (ms) |
|---|---|---:|---:|---:|---:|
| P0 | consegna | 17.2 (14.9-17.9) | 54.9 (54.8-55.0) | 91.9 (80.4-569.9) | 105.0 (104.9-833.3) |
| P0 | sposta | 17.2 (14.9-17.9) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) |
| P0 | leggi | 17.1 (14.8-17.8) | 0.0 (0.0-0.0) | 0.1 (0.1-0.1) | 0.1 (0.1-0.1) |
| P1 | consegna | 17.9 (15.3-18.2) | 47.0 (46.9-55.1) | 106.8 (96.7-397.5) | 199.8 (97.8-920.8) |
| P1 | sposta | 17.9 (15.3-18.2) | 0.0 (0.0-0.0) | 0.1 (0.1-0.1) | 0.3 (0.1-3.6) |
| P1 | leggi | 17.8 (15.2-18.1) | 0.0 (0.0-0.0) | 0.0 (0.0-0.0) | 0.1 (0.0-0.1) |
| P2 | consegna | 17.0 (16.7-18.2) | 54.8 (47.0-55.0) | 96.7 (88.5-113.5) | 113.3 (113.3-554.5) |
| P2 | sposta | 17.0 (16.7-18.2) | 0.1 (0.1-0.1) | 0.2 (0.1-2.1) | 0.2 (0.2-2.2) |
| P2 | leggi | 16.9 (16.7-18.1) | 0.0 (0.0-0.0) | 0.1 (0.1-0.2) | 0.1 (0.1-0.2) |

- ripetizione 1: file analizzati durante il traffico P1 = 0, P2 = 0; tempo dall'avvio del traffico alla prima sospensione = 3.58 s
- ripetizione 2: file analizzati durante il traffico P1 = 0, P2 = 0; tempo dall'avvio del traffico alla prima sospensione = 3.60 s
- ripetizione 3: file analizzati durante il traffico P1 = 0, P2 = 0; tempo dall'avvio del traffico alla prima sospensione = 3.56 s


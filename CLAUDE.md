# HyperFS — istruzioni di progetto

Rispondi in italiano. Il nome HyperFS è provvisorio.

## Cos'è

File system sperimentale per Linux: un modulo kernel con formato proprio su disco
più un orchestratore in user space (`hyperfsd`, C++23) che osserva l'uso reale dei
file e sposta ogni file nel tipo di foglia più adatto (normale, database, archivio
compresso e deduplicato, area di lancio). Il punto di partenza è la deduplicazione
della posta; l'obiettivo si è allargato a un file system che si adatta all'uso.

Prima di lavorare leggi, in quest'ordine:

1. `docs/03-piano-v0.1.md` — scelte già prese, fasi, rischi, prossimo passo.
2. `docs/01-decisioni-architettura.md` — principi e decisioni della discussione.
3. `docs/02-misure-2026-12-20.md` — cosa dicono le misure reali.
4. `docs/00-stato-progetto-originale.md` — nota di progetto 0.1 (20/12/2026).

## Scelte già prese dall'utente (non riproporle)

- Formato proprio su disco (B-tree, allocatore, commit propri), non uno strato sopra ext4.
- Orchestratore v0.1 con tutte e quattro le funzioni: archiviazione dei file inattivi
  (zstd + FastCDC), ripristino quando tornano in uso, ipergrafo (Mt-KaHyPar) e
  dizionari zstd, aree di lancio delle applicazioni.
- Orchestratore in C++23.
- Il modulo non punta al kernel ufficiale (out-of-tree).
- Windows verrà dopo, come progetto separato.

## Macchine

- **Server di prova:** Gentoo, kernel `6.18.32-p2-gentoo-dist`
  (SMP PREEMPT_DYNAMIC), Intel Core i5-4590T (Haswell, 4 core, AVX2, VT-x).
- **Server di produzione** (Gentoo, kernel 6.19.9, posta e siti web): **mai** caricare
  il modulo lì, né montare HyperFS su quei dati. I nomi delle macchine e dei percorsi
  sono in `CLAUDE.local.md`, non versionato: se manca, chiedi quale macchina è quella di
  produzione prima di caricare o montare qualsiasi cosa.

## Regole di sicurezza

- Il modulo si prova prima in una macchina virtuale (QEMU/KVM sul server di prova,
  stesso kernel), su file immagine (`losetup`), mai su dati reali.
- Compila sempre contro gli header esatti del kernel in uso
  (`/lib/modules/$(uname -r)/build`): le API del VFS sono cambiate molto fra 6.14 e 6.18.
- Ogni prova di scrittura si chiude con `fsck` completo e confronto byte per byte.
- Non eseguire comandi distruttivi (mkfs, dd, losetup su dispositivi reali) senza
  conferma esplicita dell'utente, nominando il dispositivo.

## Principi di progetto (riassunto)

- Kernel = meccanismo (B-tree, foglie, allocatore, transazioni, checksum, telemetria,
  scambio atomico, verifica). User space = politica (orchestratore).
- Il tipo decide dove un file nasce, il comportamento decide dove resta.
- La classe cambia solo le prestazioni, mai la semantica: ogni foglia supporta ogni
  operazione; esiste sempre una foglia di riserva a estensioni semplici.
- Le foglie specializzano solo la mappa offset logico → byte fisici; lock,
  transazioni, allocatore e checksum sono comuni (lezione di Reiser4).
- L'orchestratore prepara a parte e chiede uno scambio condizionato alla generazione;
  il kernel verifica sempre ciò che riceve (un bug in user space non deve corrompere).
- Una sola istanza canonica per blocco; le altre copie sono cache eliminabili.
- Prima misurare, poi ottimizzare.

## Convenzioni

- Modulo: C, stile del kernel, `MODULE_LICENSE("GPL")`, Kbuild out-of-tree.
- User space: C++23, CMake; libreria del formato condivisa fra mkfs, fsck, dump e
  orchestratore.
- Strumenti di misura in Python 3.8+ senza dipendenze obbligatorie (`tools/`).

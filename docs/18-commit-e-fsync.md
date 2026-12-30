# Lock unico, commit e `fsync`: come fanno gli altri e proposta per HyperFS

Stato: **tappa 1 implementata** (parametro `split_commit`, acceso); tappe 2 e 3 solo proposte. Parte dai sorgenti del modulo e di Linux 6.19.9 (ext4/jbd2, btrfs, XFS,
f2fs); ciò che riguarda ZFS non è verificato sui sorgenti.

## Il problema, preciso

`do_commit` (`kmod/balloc.c`) tiene `tree_lock` in scrittura mentre aspetta i dati, scrive tutti i nodi sporchi, fa il
flush e scrive il superblocco. Ne seguono due cose:

1. durante il commit nessuno modifica niente, quindi anche il commit di gruppo raccoglie poco: chi arriva non può
   nemmeno scrivere i propri dati;
2. ogni `fdatasync` costa un commit **di tutto il volume**, anche per 4 KiB aggiunti a un file.

In una misura precedente con 32 thread di `append` + `fdatasync` il commit occupava 23,8 s su 25,2: nodi e flush 12,3 s,
superblocco 4,8 s, attesa dei dati 4,0 s.

## Come l'hanno risolto gli altri

| FS | Commit senza fermare gli scrittori | `fsync` senza commit intero | Molti scrittori insieme |
|---|---|---|---|
| ext4 (jbd2) | due transazioni: *running* e *committing*; si aspetta solo che escano le operazioni in corso, poi si apre la nuova; un buffer ancora in commit si copia prima di modificarlo | `fast_commit`: nel journal vanno solo le differenze dell'inode | gruppi di blocchi |
| btrfs | stato `UNBLOCKED`: la transazione N+1 parte mentre N va su disco | albero di log (`tree-log.c`) | lock per nodo, modifiche accumulate per inode |
| XFS | le modifiche si accumulano in memoria (CIL); il lock esclusivo serve solo a chiudere il lotto | `fsync` chiede il log "fino alla sequenza N": le richieste si raggruppano da sole | gruppi di allocazione, allocazione ritardata |
| f2fs | checkpoint separato | scrive i soli nodi del file, marcati; al montaggio li riapplica (*roll-forward*), senza checkpoint | log attivi separati |
| ZFS | tre gruppi di transazione (aperto, in chiusura, in scrittura) | ZIL: registro delle sole intenzioni | lock per blocco dell'albero |

Due idee ricorrono ovunque: **il disco non si aspetta con il lock preso**, e **`fsync` scrive un registro piccolo**, non
tutto il file system.

btrfs ha già i lock per nodo, e nelle cancellazioni concorrenti resta comunque molto indietro rispetto a XFS: i lock per
nodo sono la parte più costosa da copiare e non quella che rende di più.

## Proposta

### Tappa 1 — commit in due fasi (nessun cambio di formato)

HyperFS è avvantaggiato rispetto a jbd2: un nodo si modifica sul posto solo se la sua generazione è `cur_gen`
(`btree.c`), altrimenti si copia. **Per congelare la transazione basta incrementare `cur_gen`**, senza copie di appoggio.

| | Con `tree_lock` | Cosa |
|---|---|---|
| fase A | sì, breve | chiude il segmento, calcola i checksum dei nodi, prepara il superblocco, mette da parte `pending_map`, `cur_gen++` |
| fase B | **no** | aspetta i dati della generazione chiusa, scrive i suoi nodi, flush, superblocco con FUA |
| fase C | sì, breve | rende riusabili i blocchi liberati dalla generazione chiusa, `gen = N` |

Un solo commit in volo alla volta (`commit_lock`). Cosa cambia nel codice:

- `inflight` diventa un contatore per generazione, `pending_map` diventa due;
- serve l'elenco dei nodi sporchi della generazione, al posto di `sync_blockdev` (che scriverebbe anche quelli nuovi);
- poco spazio: chi resta senza blocchi aspetta la fine del commit in volo;
- snapshot, resize, `sync` e smontaggio restano commit completi e sincroni;
- da controllare una per una le strutture aggiornate **sul posto** senza guardare la generazione (tabella snapshot,
  copie dup): è il rischio principale.

### Tappa 2 — registro per `fsync` (formato nuovo, bit `incompat`)

`fdatasync` non fa più il commit: scrive un record con le sole modifiche del file.

```
record = { generazione base, numero progressivo, ino, dimensione, mtime,
           estensioni nuove (logico, fisico, crc32c per blocco), checksum del record }
```

- Una scrittura con `PREFLUSH|FUA` in un'area riservata: il preflush rende durevoli i dati già scritti.
- Gli `fsync` concorrenti finiscono nello stesso blocco: una scrittura per molti chiamanti.
- Al montaggio si riapplicano i record con la generazione del superblocco, in ordine, fino al primo non valido. La mappa
  dello spazio si ricostruisce comunque al montaggio, quindi i blocchi registrati basta segnarli usati.
- Un blocco liberato finisce già in `pending_map` e non si riusa prima del commit: un record non può puntare a un blocco
  riassegnato nel frattempo.
- Il commit successivo (quello periodico, ogni pochi secondi) rende superati tutti i record.
- Casi non coperti (file o nome non ancora durevoli, `rename`, `truncate`, `PACKED`, reflink, xattr, snapshot): commit
  completo, come oggi.
- `fsck` ed `export` devono leggere il registro.

**Tappa 2b — file nuovi.** La consegna della posta è `creazione + write + fsync + rename + fsync della cartella`: senza
record per creazione e `rename` il registro non la aiuta. Va fatta dopo, con gli stessi meccanismi.

### Tappa 3 — meno lavoro sotto il lock (scritture e creazioni a molti thread)

Le tappe 1 e 2 non toccano questo limite. Qui, nell'ordine:

1. contatori di tempo per operazione, per sapere cosa si fa sotto il lock e quanto è passaggio del lock fra thread;
2. mappa delle estensioni per inode in memoria, per non cercare nell'albero sotto `tree_lock`;
3. modifiche dei metadati accumulate e applicate a gruppi (come btrfs e la CIL di XFS);
4. solo se non basta: gruppi di allocazione, poi alberi separati o lock per nodo.

## Ordine consigliato e verifica

**1 → 2 → 3.** La tappa 1 non cambia il formato e serve anche alla 2 (il commit periodico non blocca gli `fsync` sul
registro). La 2 è quella da cui mi aspetto il guadagno maggiore su `fdatasync`, ma non è stimabile prima di misurare.

Ogni tappa dietro un parametro spento. Prima di accenderlo:

- prove `reorder` e `torture` (`dm-log-writes`: crash con scritture riordinate), estese con `fsync` e controllo che ogni
  dato confermato ci sia dopo il replay;
- uccisione della VM durante il carico, `fsck`, confronto byte per byte;
- KASAN e lockdep;
- `append` + `fdatasync` a 1, 8, 32 thread (oggi 300 → 300 op/s; ext4 nelle stesse condizioni 359 → 3296).

## Tappa 1: com'è andata

Implementata in `kmod/balloc.c` (chiusura, scrittura, rilascio). Rispetto al disegno:

- basta `sync_blockdev` senza lock: scrive anche qualche nodo della transazione nuova, e non nuoce;
- `pending_count` conta anche i blocchi della transazione in volo, così chi cerca spazio fa un commit, che la attende;
- un commit chiesto con il lock preso (poco spazio, snapshot, ridimensionamento) aspetta quello in volo e lo conclude;
- i bio di dati si contano per transazione;
- `free_node` non deve cancellare il bit «sporco» di un nodo di una transazione precedente: il superblocco in scrittura
  lo raggiunge ancora;
- lo scrub considera non ancora su disco ciò che ha generazione oltre `gen`, non solo `cur_gen`.

Prove in VM su Linux 6.19.9 e 6.18.32: suite completa, `newcrash`, `torture crash`; con KASAN e lockdep (6.19.9) le
prove funzionali principali e quelle di crash. Tutte superate con il parametro acceso; a parametro spento la suite è
stata provata su 6.19.9. La prova `mp3` non è stata eseguita. Nuova prova `conccrash`: otto thread con
`fsync` insieme a modifiche, archiviazioni e snapshot, circa 250 punti di crash con scritture riordinate su ciascuno dei
tre kernel, tutti coerenti e con ogni file confermato presente. Ha mostrato un falso errore di `fsck` sulle cartelle cancellate e non ancora
eliminate, presente anche prima: corretto.

Non provato: disco vero. Misure solo su 6.19.9.

Misure (VM, immagine su file, 32 CPU, 4 GiB e 64000 file, mediane di 3 alternate, `fsck` pulito):

| prova | thread | spento | acceso |
|---|---|---|---|
| `append` + `fdatasync`, op/s | 1 / 8 / 32 | 284 / 480 / 321 | 290 / 874 / 1423 |
| creazione, op/s | 1 / 8 / 32 | 37586 / 29769 / 13854 | 36470 / 31928 / 15705 |
| creazione, cartella comune, op/s | 1 / 8 / 32 | 37511 / 26130 / 20383 | 37702 / 22857 / 18306 |
| scrittura casuale 4K, op/s | 1 / 8 / 32 | 24272 / 21764 / 21835 | 28158 / 22415 / 22585 |

Le altre fasi differiscono di pochi punti. La creazione in cartella comune a 8 e 32 thread **perde il 10-13%**, causa non
cercata. `fdatasync` a 32 thread resta sotto ext4 (3296 nelle stesse condizioni): è il terreno della tappa 2.

## Commit di gruppo che aspetta gli altri (`commit_batch`)

Con 32 thread di `append` + `fdatasync` ogni commit serviva in media 12 chiamanti: quelli appena serviti stavano
scrivendo il blocco successivo e il commit seguente partiva senza di loro. Ora chi sta per fare il commit aspetta che
arrivino quanti ne ha serviti il precedente più quelli già in coda, al massimo per la durata di un commit (tetto 20 ms).
Un chiamante solo non aspetta. Il formato su disco non cambia; `commit_batch=0` torna al comportamento di prima.

| `append` + `fdatasync`, op/s (sola fase, mediane di 3) | 1 | 2 | 8 | 32 |
|---|---:|---:|---:|---:|
| prima (`0cca171`) | 302 | 306 | 938 | 1.793 |
| dopo | 313 | 576 | 1.704 | 4.044 |
| ext4 | 247 | 317 | 1.265 | 4.124 |

Il registro per `fsync` (tappa 2) resta non fatto.

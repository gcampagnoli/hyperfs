# Metadati a lotti: progetto (2026-12-29)

Stato: fase 1 implementata (`kmod/defer.c`, parametro `lazy_inode`), risultati al paragrafo 7. Fasi 2 e 3 da fare.
I paragrafi 1-3 sono il progetto com'era prima dell'implementazione.

## 1. Il problema, misurato

Base `db2ed9d`, VM con 32 vCPU e 8 GiB, `mtbench` (64000 file da 4 KiB). Contatori di tempo aggiunti a una copia
usa e getta del modulo, mediane di 3 corse. «Sotto lock» = `tree_lock` tenuto in scrittura.

| per file | creazione, 1 thread | creazione, 32 thread | cancellazione, 32 thread |
|---|---:|---:|---:|
| sotto lock (µs) | 9,0 | 21,3 | 13,6 |
| sotto lock / durata della fase | 33% | 36% | 91% |
| sezioni di scrittura | 3 | 3 | 1 |
| scritture di elementi nell'albero | 8 | 8 | 2, più l'eliminazione differita |
| eliminazione differita (µs) | – | – | 5,5 |

Le 8 scritture di una creazione: **4 dell'inode** (nuovo file, cartella, fine del writeback, `write_inode`),
1 voce di cartella, 1 estensione, 1 checksum, 1 contatori d'uso. Le 3 sezioni: creazione, writeback, `write_inode`.

Due conclusioni diverse per le due operazioni:

- **Cancellazione**: è limitata dal lock. Il 40% del tempo sotto lock è l'eliminazione differita, un inode alla volta.
- **Creazione**: il lock è occupato solo per il 36% del tempo, eppure 32 thread vanno a metà di uno solo
  (16800 contro 35900 op/s). Accorciare il lavoro nell'albero aiuta, ma **da solo non porta a ext4**. Dove va il
  resto (risvegli del semaforo, linee di cache contese, lettori) **non è stato misurato**.

## 2. Quanto si può guadagnare: limite superiore

Variante che salta le riscritture rimandabili (inode della cartella in create/unlink, `write_inode`). Non è corretta
(tempi su disco vecchi), serve solo a misurare il tetto della fase 1. 5 corse alternate, 32 thread, `fsck` pulito.

| op/s, mediana (min–max) | oggi | tetto | differenza |
|---|---:|---:|---:|
| creazione | 19738 (19549–19966) | 24132 (23675–25595) | +22% |
| creazione, stessa cartella | 27726 (26792–29023) | 34968 (33623–36686) | +26% |
| cancellazione | 91553 (86296–97106) | 103341 (102213–103885) | +13% |
| cancellazione, stessa cartella | 80552 (72752–85830) | 90104 (73081–94347) | +12% (intervalli sovrapposti) |

La fase 1 vera farà un po' meno: deve comunque scrivere quegli inode una volta per commit.

## 3. Fase 1: inode differiti

Un lotto piccolo: solo il *contenuto* di inode che nell'albero esistono già.

**Regola.** `hfs_update_inode()` per cartelle e `write_inode` non scende nell'albero: segna l'inode e lo mette in una
lista del volume (spinlock proprio). Il commit, con `tree_lock` in scrittura e prima di congelare la transazione,
scrive tutti gli inode segnati, ordinati per numero. L'inserimento di un inode nuovo resta immediato, così nessuna
voce di cartella punta a un elemento mancante. L'aggiornamento della dimensione nel writeback resta immediato.

**Perché è corretta.** Il commit è atomico e contiene lo stato finale di ogni inode: su disco non compare mai una
combinazione che oggi non possa comparire. `fsync` passa da `commit_group`, quindi include lo scarico. Il recupero
degli orfani vede `nlink` aggiornato.

**Punti delicati.**

- L'inode in lista deve restare in memoria: `ihold()` quando si segna, `iput()` dopo aver rilasciato `tree_lock`
  (mai sotto: `evict_inode` può prendere lo stesso lock). Tetto alla lista (ad es. 16384), oltre si scarica subito.
- Smontaggio: `sync_fs` viene prima di `evict_inodes`; va verificato anche il percorso di errore e il remount in
  sola lettura.
- Spazio: la riserva dei metadati deve contare il CoW dei percorsi ancora da scrivere, così lo scarico non fallisce
  mai con `ENOSPC`.
- Chi legge l'albero senza passare dalla cache degli inode (scrub, esportazione NFS, ioctl che percorrono l'albero,
  snapshot) deve vedere valori vecchi solo fino al commit; lo snapshot scarica prima.
- Durata del commit: cresce con la lista. Controllare `append_fsync`.

**Soglia per tenerla:** creazione a 32 thread almeno +15% in corse alternate, nessun peggioramento a 1 thread e in
`append_fsync`, suite completa in VM, `fsck` e prova di spegnimento puliti.

## 4. Fase 2: eliminazione differita a blocchi

La coda di `reclaim.c` viene ordinata per numero di inode. I file creati insieme hanno numeri vicini e stanno nelle
stesse foglie: si scende una volta per foglia e si tolgono in un passo gli elementi di tutti gli inode in coda che vi
stanno. È l'estensione di `hfs_drop_object_leaf` (non in commit), che oggi lavora un inode per volta.

Non cambia la semantica dopo un crash: ciò che resta a metà è un orfano, già gestito. Guadagno **calcolato, non
misurato**: toglie al più la gran parte dei 5,5 µs su 13,6 tenuti sotto lock da una cancellazione, e la
cancellazione a 32 thread è limitata proprio dal lock.

## 5. Fase 3: lotti completi (non consigliata per ora)

Voci di cartella, inode nuovi, estensioni e checksum restano in una struttura in memoria, per oggetto, e al commit
entrano ordinati nell'albero. Le creazioni inserirebbero senza `tree_lock` in scrittura.

Costa molto: ogni ricerca (`lookup`, `readdir`, lettura delle estensioni, `getxattr`) deve guardare prima la memoria;
`EEXIST`, `ENOSPC`, quote e snapshot vanno rifatti; lo scarico allunga il commit. Si decide solo dopo le fasi 1 e 2,
e dopo aver misurato dove va il tempo della creazione che non è sotto lock.

## 6. Ordine di lavoro

1. Fase 1, con la soglia sopra.
2. Fase 2.
3. Profilo dei tempi di attesa sulla creazione a 32 thread; poi si decide sulla fase 3.

## 7. Fase 1: cosa è stato fatto e misurato

Rispetto al paragrafo 3:

- in memoria resta una **copia dell'elemento** (inode e contatori d'uso) per numero di inode, non l'inode VFS: niente
  `ihold`, l'inode si può scartare e `fill_inode` legge prima la copia;
- `write_inode` prende `tree_lock` in lettura, non in scrittura;
- con poco spazio non si differisce, e le voci in attesa si scaricano in `begin()`; tetto 65536 voci.

5 corse alternate contro `db2ed9d`, mediane, `fsck` pulito:

| op/s | 1 thread prima | 1 thread dopo | 32 thread prima | 32 thread dopo |
|---|---:|---:|---:|---:|
| creazione | 41618 | 58154 (+40%) | 19601 | 27387 (+40%) |
| creazione, stessa cartella | 41376 | 57394 (+39%) | 26980 | 58461 (+117%) |
| cancellazione | 81033 | 105715 (+30%) | 90017 | 114896 (+28%) |
| cancellazione, stessa cartella | 81400 | 110812 (+36%) | 79046 | 100123 (+27%) |
| `append_fsync` | 296 | 291 | 1498 | 1488 |

Il guadagno supera il «tetto» del paragrafo 2, che non differiva i contatori d'uso. Scritture, letture e `append_fsync`
restano entro il rumore. Il confronto include anche le altre modifiche non in commit (eliminazione in un passo, coda
2^19), che da sole non avevano dato differenze misurabili.

Prova dedicata: `tools/vm/run-vm-ilazy-test.sh` (rilettura prima del commit, rimontaggio, volume pieno, spegnimento
dopo `fsync`).

Suite in VM (58 prove) con il kernel normale e con quello di debug: tutte superate. Una ha richiesto una modifica alla
prova stessa: `treelay` vuole un albero frammentato perché il demone lo riordini, ma con gli inode differiti la sola
lettura di 6000 file (contatori d'uso scaricati in ordine di chiave) porta la frammentazione dall'80% all'1,3% da sé.
La prova ora spegne `lazy_inode` prima di quel passo.

## 8. Fase 2: eliminazione a blocchi

La coda viene ordinata per numero di inode e `hfs_drop_objects_leaf` toglie con una sola discesa quelli che stanno nella
stessa foglia. Misure in VM a 32 thread: da 1 a 4,5 inode per discesa, tempo dell'eliminazione in background da 2,1–2,7
a 1,2–1,3 µs per inode.

Nel benchmark **non si vede nessun guadagno** (5 corse alternate contro `e525b17`, 1 e 32 thread: differenze fra −8% e
+7% con intervalli sovrapposti). La stima del paragrafo 4 (5,5 µs su 13,6) era stata presa prima dell'eliminazione in
un passo, che aveva già tolto la parte grossa; e l'eliminazione parte quando le cancellazioni si fermano, quindi non
contende con loro il lock. Restano risparmiati circa 60–80 ms di lavoro in background ogni 64000 file.

Suite in VM (58 prove) con il kernel normale e con quello di debug: tutte superate.

## 9. Indice dei nomi per cartella (`dirindex.c`)

Il profilo a tempo reale (32 thread, una cartella per thread) mostra che la creazione passa il 92% del tempo ad aspettare
`tree_lock`: circa meta' nella ricerca del nome, prima di creare il file. Saltando del tutto quella ricerca (prova usa e
getta) la creazione fino al ritorno delle chiamate passava da 31.000 a 127.000 op/s.

La versione corretta tiene per ogni cartella una tabella hash (indirizzamento aperto) con tutte le chiavi `DIR_ENTRY`
presenti. Hash assente = nome assente, senza `tree_lock`; hash presente = si cerca nell'albero come prima. La cartella nuova
nasce con l'indice vuoto, le altre lo caricano alla prima ricerca fatta per creare. Lo modificano solo le operazioni che
tengono `i_rwsem` in scrittura, quindi non ha lock propri. Il formato su disco non cambia.

- Non e' `rhashtable`: basta molto meno (nessun lettore concorrente con chi scrive), costa 12-24 byte per voce e non ha un
  lavoro in background da attendere quando l'inode viene sfrattato durante il recupero di memoria.
- Parametri: `dirindex` (default acceso), `dirindex_max` (voci oltre cui la cartella resta senza indice, default 2^20),
  `dirindex_check` (prova: verifica sull'albero ogni "assente").
- Prova: `tools/vm/run-vm-dirindex-test.sh`.


Misure (VM 32 vCPU, 64000 file, confronto alternato con 602966b, mediane in op/s):

| fase | prima | dopo |
|---|---:|---:|
| create, 32 thread, fino al ritorno | 33.760 | 136.548 (+304%) |
| create, 32 thread, con `syncfs` | 26.475 | 61.823 (+134%) |
| create, 1 thread, con `syncfs` (11 corse) | 58.706 | 58.896 |
| unlink, 1 thread (11 corse) | 108.056 | 102.765 (-5%) |

L'eliminazione paga un piccolo costo (aggiornamento dell'indice, da confermare). `readsmall` a 1 thread risulta -7% con
valori molto sparsi, causa non accertata. Suite 59/59 con kernel normale e di debug.

## 10. Cancellazioni: l'inode tolto si scrive al commit

A 32 thread, una cartella per thread, il 91% della CPU gira in attesa di `tree_lock`, preso in scrittura da ogni `unlink`.
Ora l'inode cancellato non si riscrive subito nell'albero: passa dagli inode differiti, e l'eliminazione pigra lo dimentica
prima che venga scritto.

| fase, 32 thread (13 corse alternate, op/s) | prima | dopo |
|---|---:|---:|
| unlink con `syncfs` | 98.906 | 120.900 (+22%) |
| unlink fino al ritorno | 137.765 | 181.324 (+32%) |
| unlink in cartella comune, con `syncfs` | 84.089 | 99.046 (+18%) |

A 1 thread non cambia. ext4 fa 305.000: per avvicinarsi resta da togliere dalla sezione di scrittura anche la cancellazione
della voce di cartella (prova usa e getta, incoerente: +78% con `syncfs`, 367.000 fino al ritorno).

## 11. Cancellazioni: anche il nome si toglie dopo (`dirrm.c`, parametro `lazy_unlink`)

Se `tree_lock` e' libero `unlink` toglie la voce subito, come prima. Se e' occupato non modifica l'albero. Annota (cartella, hash, nome) e mette inode e cartella fra gli inode differiti, con
`tree_lock` in **lettura**: cancellazioni in cartelle diverse procedono insieme. Le voci si tolgono in ordine di chiave
quando qualcuno apre una modifica (`begin`) e al commit, quindi su disco va lo stesso stato di prima. Ricerca ed elenco
saltano i nomi annotati; chi modifica non li vede mai. Il formato su disco non cambia.

Rinviare sempre rendeva +17% a 32 thread ma perdeva il 9% a 1 thread e il 16% in cartella comune (una lettura in piu' per
voce, senza nessuno con cui condividere il lock): da qui il rinvio solo se occupato. `lazy_unlink`: 0 mai, 1 se occupato
(predefinito), 2 sempre (per le prove).

Si passa per la via diretta, che prima scarica tutto, se ci sono gia' 16384 voci in sospeso, se non si possono differire i
due inode (`lazy_inode=0`, poco spazio, memoria) o se il volume non e' in scrittura.

- Prova: `tools/vm/run-vm-dirrm-test.sh` (nomi in sospeso, ricreazione, `rmdir`, limite, spegnimento, concorrenza).

| fase (op/s, mediane; base e851dbb) | prima | dopo |
|---|---:|---:|
| unlink, 32 thread, con `syncfs` | 133.372 | 152.633 (+14%) |
| unlink, 32 thread, fino al ritorno | 217.127 | 270.701 (+25%) |
| unlink in cartella comune, 32 thread | 106.474 | 112.461 (entro il rumore) |
| unlink, 1 thread | 110.073 | 115.900 (entro il rumore) |

Intervalli ampi fra le corse (unlink a 32 thread: 104.000-162.000). Suite 60/60 con kernel normale e di debug.

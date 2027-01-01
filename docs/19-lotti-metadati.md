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

## 12. Creazione rinviata (progetto, 2026-12-31; fasi 1 e 2 implementate, spenta)

E' la parte di creazione della fase 3 (paragrafo 5), limitata a quanto serve al tempo di ritorno.

### 12.1 Quanto si puo' guadagnare

Variante usa e getta: i file piccoli si creano con `tree_lock` in lettura e **senza scrivere nulla nell'albero** (volume
incoerente, `fsck` fallisce). Base e3457ac, VM 32 vCPU, 64000 file, 5 corse alternate, mediane:

| creazione a 32 thread, op/s | e3457ac | tetto | ext4 (misura precedente) |
|---|---:|---:|---:|
| fino al ritorno | 186.800 (155.000-198.000) | 527.700 (517.000-587.000) | 384.000 |
| con `syncfs` | 80.000 (70.000-81.000) | 54.000 (53.000-55.000) | 63.000 |

E' un tetto: non paga l'annotazione della voce in memoria ne' lo scarico. La seconda riga peggiora perche' inode ed
estensioni li inserisce il writeback, un file per sezione esclusiva; la causa non e' stata misurata. Conseguenza:
rinviare senza scaricare a lotti sposta il costo nel `syncfs` e puo' peggiorare il totale.

### 12.2 Quando si rinvia

Solo se valgono tutte, altrimenti la via di oggi:

- file regolare, senza ACL predefinita e senza xattr da scrivere (niente cartelle, link, file speciali);
- l'indice della cartella (`dirindex.c`) e' completo e **non contiene l'hash del nome**: cosi' non servono letture
  dell'albero per `EEXIST` ed `EMLINK` (le collisioni di hash passano dalla via diretta);
- voci in attesa sotto il limite e spazio prenotabile per inserirle;
- volume in scrittura, non abortito.

Con `tree_lock` in **lettura**: numero di inode (`next_ino` diventa atomico), quota, voce in attesa (cartella, hash,
nome, inode), elemento dell'inode negli inode differiti, cartella aggiornata come in `unlink_later`, hash nell'indice.

### 12.3 La regola che cambia

Oggi `begin()` svuota i nomi annotati: chi scrive trova l'albero completo. Per le creazioni non si puo': il writeback dei
file appena creati apre una sezione di scrittura per file e scaricherebbe la coda ogni volta, con i creatori fermi.
Le creazioni in attesa si scaricano invece **solo** al commit, quando la coda supera il limite, e prima di un'operazione
che legge o modifica le voci di quella cartella. La coda e' quindi ordinata per cartella.

| chi | cosa deve fare |
|---|---|
| `lookup` / `hfs_find_dirent` | guardare la coda prima dell'albero (la dentry puo' essere stata sfrattata) |
| `readdir` | scaricare la cartella, poi leggere come oggi |
| `rmdir` (`dir_is_empty`), `rename` | scaricare le cartelle coinvolte |
| `unlink` di una creazione in attesa | toglierla dalla coda: nessun lavoro nell'albero se il writeback non e' passato |
| eliminazione dell'inode (`reclaim.c`, `evict`) | accettare che l'elemento INODE non ci sia |
| `hfs_defer_flush` | per un inode nuovo inserire, non `hfs_item_update` (oggi ignora `-ENOENT`) |
| writeback | nessuno scarico: estensioni e checksum sono per numero di inode, `hfs_update_inode` inserisce l'elemento |
| `hfs_iget` | gia' corretto: legge prima gli inode differiti |
| commit (quindi `fsync`, `sync`, snapshot) | scaricare tutto prima di chiudere la transazione |
| chi percorre l'albero (`export.c`, scrub, treelay, demone) | scaricare prima, o passare dal commit |

Il formato su disco non cambia, e dopo un crash si vede lo stato di un commit, come oggi.

### 12.4 Lo scarico

E' il punto che decide se conviene. Oggi inserire inode e voce costa circa 3,5 us sotto lock: 64000 file sono 0,2 s.

- Inode: i numeri crescono, quindi gli elementi vanno in fondo all'albero. Inserimento di piu' elementi con una sola
  discesa per foglia (l'inverso di `hfs_drop_objects_leaf`).
- Voci: ordinate per (cartella, hash); con hash casuali il risparmio per foglia e' minore, **non stimato**.
- A sezioni di al piu' 256 voci, lasciando il lock fra l'una e l'altra, per non fermare creatori e lettori.
- Coda al piu' di 16384 voci; oltre, chi crea scarica una sezione (contropressione).

### 12.5 Fasi e soglie

1. Coda, via rinviata e tutti i punti della tabella, dietro `lazy_create=0`; scarico voce per voce. Si misura il ritorno.
2. Scarico a lotti per gli inode. Si misura il tempo con `syncfs`.
3. Predefinito acceso solo se: creazione fino al ritorno a 32 thread almeno +50%; con `syncfs` non peggiore; a 1 thread
   non peggiore; suite completa sui due kernel, `fsck` e spegnimento puliti.

Se la fase 1 non arriva a +50% si scarta.

Prova nuova `run-vm-lazycreate-test.sh`: nome riletto dopo `drop_caches`, `readdir`, `rmdir`, `rename` su voci in attesa,
`unlink` prima e dopo il writeback, limite della coda, volume pieno, quote, snapshot, spegnimento prima e dopo `fsync`.

### 12.6 Rischi

- Molti percorsi da toccare: un punto dimenticato e' una voce invisibile o un volume incoerente.
- Il commit si allunga di quanto resta in coda.
- Il guadagno vale per il tempo di ritorno: il lavoro totale cala solo se lo scarico a lotti rende.

### 12.7 Fase 1: esito

`kmod/lazycreate.c`, parametro `lazy_create` (predefinito 0), prova `tools/vm/run-vm-lazycreate-test.sh`. Suite completa
superata sui kernel `vm` e `vmdebug`, con il parametro spento e acceso. Lo scarico è voce per voce.

VM a 32 vCPU, kernel `vm-fs`, file immagine, mediane di 5 prove alternate (op/s):

| Prova | spento | acceso | ext4 |
|---|---|---|---|
| creazione, ritorno, 32 thread | 182.863 | 283.702 | 364.539 |
| creazione con `syncfs`, 32 thread | 74.812 | 48.962 | 64.935 |
| creazione, ritorno, 1 thread | 104.469 | 108.542 | 53.371 |
| creazione con `syncfs`, 1 thread | 59.163 | 37.442 | 31.432 |

La soglia della fase 1 (+50% sul ritorno a 32 thread) è superata (+55%). La condizione per accenderla di base no: con
`syncfs` la creazione peggiora di circa un terzo. A 32 thread anche `stat` scende del 34% (causa non misurata). Il
passo successivo è la fase 2, lo scarico a lotti.

Un difetto trovato scrivendo la prova: un inode nuovo scritto per la via diretta (`hfs_write_inode` con
`hfs_item_update`) andava perso; ora in quel caso l'elemento viene inserito.

### 12.8 Fase 2: esito

Il presupposto del progetto (12.4) era sbagliato: lo scarico della coda al commit costava poco (circa 36 ms per le voci,
85 ms per gli inode differiti, quanto da spento). Il tempo in piu' stava nella scrittura delle pagine (da 300 a 610 ms, in
gran parte `submit_bio`): gli inode non ancora nell'albero venivano inseriti durante il writeback. La spiegazione piu'
probabile, non misurata direttamente, e' che i nodi nuovi allocati fra i blocchi dei dati ne rompevano la contiguita'.

La correzione e' `hfs_lc_before_writeback`: prima di scrivere le pagine di un inode ancora in attesa si scaricano voci e
inode, a sezioni di 256. L'inserimento di piu' elementi con una sola discesa **non** e' stato fatto. In `lookup` il
controllo sull'indice ora precede la ricerca nella coda (il lock della coda era circa il 21% della CPU).

Suite completa superata (61/61) sui kernel `vm` e `vmdebug`, spento e acceso. VM a 32 vCPU, kernel `vm-fs`, file
immagine, mediane di 5 prove alternate (op/s):

| Prova | spento | acceso | ext4 |
|---|---|---|---|
| creazione, ritorno, 32 thread | 176.580 | 298.012 | 413.183 |
| creazione con `syncfs`, 32 thread | 73.198 | 83.708 | 66.945 |
| creazione, ritorno, 1 thread | 105.263 | 109.382 | 52.781 |
| creazione con `syncfs`, 1 thread | 59.490 | 58.122 | 31.089 |
| `stat`, 32 thread | 13.273.221 | 9.717.880 | 9.722.757 |

Le due condizioni sulla creazione sono soddisfatte (+69% sul ritorno, `syncfs` non peggiore). Restano peggiori da acceso
`stat` a 32 thread (-27%, causa non misurata) e, di poco, la creazione nella cartella condivisa con `syncfs` a 1 thread
(-6%). La contesa in creazione si e' spostata su `lc_lock` e sul numero di inode. Il parametro resta spento di base.

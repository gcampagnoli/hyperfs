# HyperFS

File system sperimentale per Linux con **formato proprio su disco**: un modulo kernel più un orchestratore in spazio utente
(`hyperfsd`, C++23) che osserva come vengono usati i file e, quando il sistema è tranquillo, sposta quelli inattivi in una
forma compressa e deduplicata. Il punto di partenza è la posta. Il nome è provvisorio.

> **Stato: prototipo di ricerca. Non usarlo su dati veri.** Il modulo è stato provato solo in macchine virtuale, su immagini
> o partizioni sacrificabili. Il formato su disco cambia ancora.

**Indice:** [Architettura](#architettura) · [Funzionalità](#funzionalità) · [Misure](#misure) ·
[Dipendenze](#dipendenze-software) · [Compilazione e prove](#compilazione-e-prove) · [Limiti](#limiti-noti) ·
[Documenti](#documenti)

## Architettura

![Architettura](docs/img/architettura.svg)

La regola di fondo: **il kernel fornisce il meccanismo, lo spazio utente decide la politica**. Il demone prepara il lavoro
(tagli, impronte, compressione) e il modulo lo verifica prima di applicarlo.

## Funzionalità

### Tipi di foglia: la forma cambia, il comportamento no

![Ciclo di vita di un file](docs/img/ciclo-di-vita.svg)

| Foglia | Contenuto | Quando |
|---|---|---|
| `INLINE` | dentro il B-tree | file piccolissimi |
| `PLAIN` | estensioni di blocchi da 4 KiB con crc32c | ogni file nasce così |
| `PACKED` | chunk compressi e deduplicati | file inattivi, dopo l'archiviazione |

### File system di base (modulo kernel)

- B-tree **copy-on-write** con commit transazionali e superblocco in due copie.
- **Checksum** crc32c su metadati e dati; copia doppia dei metadati con `mkfs.hyperfs --dup-meta`, con riparazione.
- **Snapshot** in sola lettura (`mount -o snapshot=…`), esportazione da uno snapshot e `rollback` a volume smontato.
- **Quote** per utente e per gruppo, con limiti soft e hard.
- Attributi estesi `user.*`, `trusted.*`, `security.*`; `mmap` in lettura e scrittura.
- **Scrub** dal disco, TRIM (`fstrim` o `discard`), distinzione fra SSD e disco rotante.
- **Telemetria** per file (letture, scritture, aperture), che il demone usa per decidere.
- `fsck` completo: albero, riferimenti, spazio, checksum e, per i file PACKED, BLAKE3 di ogni chunk.

### Foglia PACKED: compressione e deduplicazione

![Formato PACKED](docs/img/formato-packed.svg)

- Taglio a contenuto **FastCDC** (media 8 KiB, da 1 a 64 KiB).
- Deduplicazione per impronta **BLAKE3**, sempre confermata dal confronto dei byte.
- Compressione **zstd** per chunk, con **dizionari** salvati nel volume (fino a 32 KiB ciascuno).
- **Sequenze condivise**: deduplicazione gerarchica di successioni di riferimenti ripetute fra file.
- **Compattamento** dei segmenti semivuoti e **ricompressione** con dizionari nuovi.
- Lettura con cache dei chunk divisa in parti e lettura anticipata; scrivendo il file torna `PLAIN`.

### Codec base64

Gli allegati di posta sono testo base64. Con `--base64` il tratto viene memorizzato **decodificato** (deduplicabile anche
se impaginato diversamente) e ricodificato identico in lettura. Il modulo accetta un tratto solo se, ricodificandolo,
ottiene gli stessi byte. Spento di predefinito: `hyperfs-ctl … pack --base64` oppure `hyperfsd --base64 on`.
Un volume che contiene questi file non si monta con un modulo precedente.

### Archiviazione verificata

![Sequenza di archiviazione](docs/img/archiviazione.svg)

### Demone `hyperfsd`

![Ottimizzazione in idle](docs/img/ottimizzazione.svg)

Ogni funzione ha tre modi: `off`, `sim` (dice cosa farebbe e non tocca nulla), `apply`.

| Opzione | Cosa fa | Predefinito |
|---|---|---|
| `--archive`, `--restore` | archivia i file inattivi e ripristina quelli tornati in uso | `sim` |
| `--base64 on` | decodifica i tratti base64 durante l'archiviazione | spento |
| `--dedup` | deduplica anche contenuti incomprimibili, se conviene | `sim` |
| `--seqdedup` | sequenze condivise fra file archiviati | `sim` |
| `--dict-train`, `--dict-cluster` | addestra dizionari, per partizioni o per raggruppamento | `sim` / `off` |
| `--compact` | compatta i segmenti con molto spazio morto | `sim` |
| `--relayout`, `--launch`, `--treelayout` | avvicina sul disco i file o le foglie usati insieme | `off` / `sim` / `sim` |
| `--identify CARTELLA` | classifica il contenuto con i plugin di formato | spento |
| `--scrub on` | verifica periodica dal disco | spento |
| `--max-mem`, `--throttle`, `--idle-hours` | tetto di memoria, freno, soglia di inattività | 512 MiB, acceso |
| `--numa`, `--numa-dicts` | affinità NUMA (sperimentale, non misurata) | vedi `--help` |

### Classificatore a plugin

`user/formats/` definisce un'interfaccia C stabile (`hfs_format_plugin.h`): un plugin è una libreria `.so` che riconosce
un formato dalle intestazioni. Sono inclusi `headers` (formati comuni) e `mp3` (frame verificati). Per ora registra
soltanto; l'unico codec che ricostruisce dati è il base64, integrato nel modulo.

### Strumenti

| Comando | Uso |
|---|---|
| `mkfs.hyperfs`, `fsck.hyperfs`, `hyperfs-dump` | crea, verifica, ispeziona un volume |
| `hyperfs-import`, `hyperfs-export` | costruisce un volume da una cartella e lo riestrae, senza modulo |
| `hyperfs-rollback` | torna a uno snapshot |
| `hyperfs-ctl <montaggio> …` | `info`, `pack`, `unpack`, `stats`, `dict-*`, `snap-*`, `quota-*`, `scrub`, `compact`, `recompress` |
| `hyperfs-formats` | quali tipi di dati contiene una cartella |
| `hyperfs-b64probe`, `hyperfs-jpegprobe`, `hyperfs-layers` | prototipi di misura (si compilano a mano, vedi l'intestazione) |

### Parametri del modulo

Le ottimizzazioni sperimentali sono **spente di predefinito**.

| Parametro | Effetto |
|---|---|
| `wb_batch=N` | più pagine per transazione in scrittura (fino a 256) |
| `adaptive_window` | finestra 2ⁿ di lettura e scrittura dei file PLAIN, appresa e salvata |
| `group_commit` | gli `fsync` concorrenti condividono un commit |
| `lazy_delete` | cancellazione dei dati in background |
| `lazy_seal`, `verify_once` | meno calcoli di checksum sui nodi (con `verify_once` una corruzione in RAM di un nodo già letto non si vede) |
| `align_runs` | allineamento all'I/O del supporto (nessun guadagno dimostrato) |
| `chunk_cache_kb`, `cache_kb`, `zstd_workers`, `packed_prefetch` | cache e decompressione dei file PACKED |
| `media`, `discard`, `numa_replicas`, `max_dict_bytes`, `quota_grace_s` | supporto, TRIM, NUMA, limiti |

## Misure

Tutte in VM (QEMU/KVM) su un server AMD EPYC con NVMe. Sono indicazioni su questi carichi, non un giudizio generale.
I grafici si rigenerano con `python3 docs/img/genera.py`.

### Spazio e lettura su posta vera

Campione casuale di 9 142 messaggi (2,99 GB), contenuto verificato file per file.

<img src="docs/img/grafico-spazio.svg" alt="Spazio occupato" width="560">

![Lettura con e senza base64](docs/img/grafico-lettura-base64.svg)

| | PLAIN | PACKED | PACKED + base64 |
|---|---|---|---|
| spazio occupato (GiB) | 2,81 | 1,41 | 1,26 |
| lettura 1 / 8 / 32 thread (s) | non misurata | 20,0 / 2,57 / 2,18 | 18,2 / 2,22 / 1,03 |

Un solo avvio per variante, mediane di 3 letture. Non sono misurate le letture piccole a posizioni casuali: su un tratto
base64 una lettura di 4 KiB può costare la decodifica di 88 KiB. I dizionari, su questo campione, rendono meno dell'1%.

### File PLAIN a confronto con altri file system

![Posta sintetica](docs/img/grafico-posta-fs.svg)

In lettura HyperFS è alla pari; la consegna va circa a metà di ext4.

### Dove è ancora indietro

![Scalabilità](docs/img/grafico-scalabilita.svg)

Scritture, creazioni e `fsync` **non scalano coi thread**: l'albero ha un unico lock. La lettura casuale 4K è invece
vicina a ext4 (99k contro 121k op/s a 32 thread).

### Effetto dei parametri opzionali

![Parametri](docs/img/grafico-parametri.svg)

Numeri completi, condizioni e intervalli in [`docs/14-misure-prestazioni.md`](docs/14-misure-prestazioni.md) e, per la
posta vera, in [`docs/13-classificatore-e-codec.md`](docs/13-classificatore-e-codec.md).

## Dipendenze software

### Per compilare

| Componente | Versione provata | Serve per | Obbligatorio |
|---|---|---|---|
| Linux, sorgenti o header del kernel | 6.19.9 | modulo `hyperfs.ko` | sì |
| GCC (C del kernel per il modulo, C++23 per gli strumenti) | 14.3.1 | tutto | sì |
| GNU Make | | modulo e strumenti | sì |
| CMake | ≥ 3.20 (provato 4.3.4) | spazio utente | sì |
| libzstd con `zdict.h` | 1.5.7 | compressione e dizionari | sì |
| [BLAKE3](https://github.com/BLAKE3-team/BLAKE3) | 1.5.5 | impronte dei chunk | sì, CMake la scarica (serve la rete e `git`) |
| [Mt-KaHyPar](https://github.com/kahypar/mt-kahypar) (con TBB e hwloc) | 1.7.1 | raggruppamento a ipergrafo | no, c'è un partizionatore interno |
| libjpeg | | solo `hyperfs-jpegprobe` | no |

Il kernel deve fornire **zstd in decompressione** e **crc32c**.

### Per le prove e le misure

| Componente | Versione provata | Uso |
|---|---|---|
| QEMU con KVM | 11.1.4 | tutte le prove del modulo |
| BusyBox | 1.36.1 | sistema minimo dentro la VM |
| `cpio`, `gzip`, Python ≥ 3.8 | | initramfs e corpus di prova |
| `e2fsprogs` (`mkfs.ext4`) | | volumi di confronto e sorgente in sola lettura |
| modulo `dm-log-writes` | | prova dei crash con scritture riordinate |
| `fio`, `dbench`, `filebench`, `perf` | | misure e profili, facoltativi |
| Kernel con KASAN e lockdep | | prove di correttezza, consigliato |

Su Gentoo: `dev-build/cmake`, `app-arch/zstd`, `app-emulation/qemu`, `sys-apps/busybox`, `sys-kernel/gentoo-sources`.

## Compilazione e prove

Strumenti in spazio utente:

```bash
cmake -S user -B user/build -DCMAKE_BUILD_TYPE=Release && cmake --build user/build -j
```

Modulo, contro gli header del kernel in uso (oppure `KDIR=/percorso/del/kernel`):

```bash
make -C kmod
```

Provare il formato senza caricare nulla nel kernel:

```bash
user/build/hyperfs-import docs /tmp/prova.img && user/build/fsck.hyperfs /tmp/prova.img
```

Provare il modulo **in una VM**, senza caricarlo sul sistema ospite:

```bash
KERNEL=/percorso/bzImage KO=$PWD/kmod/hyperfs.ko tools/vm/run-vm-b64-test.sh /tmp/prova-b64
```

Dentro una VM, a mano:

```bash
insmod kmod/hyperfs.ko && mount -t hyperfs /dev/vdb /mnt
```

```bash
user/build/hyperfsd run /mnt --archive apply --restore apply --base64 on
```

Test senza kernel: `user/build/hyperfd-unittest`. Le prove in VM sono gli script `tools/vm/run-vm-*-test.sh`.
All'ultima esecuzione completa ne sono passate 39 su 40, comprese quelle con KASAN; fallisce `treelay`.

## Limiti noti

- Un solo lock per tutto il B-tree: scritture concorrenti lente.
- Mancano ACL POSIX, `fallocate`, reflink, `O_DIRECT`, esportazione NFS e ridimensionamento a caldo.
- La scrittura in un file PACKED lo ripristina per intero prima di proseguire.
- I codec aggiuntivi caricabili come moduli sono progettati ma non implementati.
- Verificato solo su Linux 6.19.9; le versioni precedenti del codice usavano la 6.18, non ricontrollata.
- Modulo con `MODULE_LICENSE("GPL")`; il repository non ha ancora un file di licenza.

## Struttura del repository

```
include/      formato su disco e ioctl, condivisi fra kernel e spazio utente
kmod/         modulo kernel
user/lib/     libreria del formato
user/daemon/  hyperfsd: archiviazione, dizionari, raggruppamento, compattamento
user/tools/   hyperfs (mkfs, fsck, …), hyperfs-ctl, strumenti di misura
user/formats/ classificatore e plugin
tools/        prove unitarie e in VM
docs/         decisioni, formato, misure
```

## Documenti

| Documento | Contenuto |
|---|---|
| [01 decisioni di architettura](docs/01-decisioni-architettura.md) | principi |
| [03 piano](docs/03-piano-v0.1.md) | scelte, formato iniziale, fasi |
| [04 stato dello sviluppo](docs/04-stato-sviluppo.md) | diario delle fasi |
| [06 foglia PACKED](docs/06-foglia-packed.md) | formato, verifiche, misure |
| [07 roadmap F28–F52](docs/07-roadmap-F28-F52.md) | requisiti e prossimi passi |
| [08 regioni](docs/08-regioni-R-F32.md) | progetto, non implementato |
| [13 classificatore e codec](docs/13-classificatore-e-codec.md) | plugin, base64, misure sui JPEG |
| [14 misure di prestazioni](docs/14-misure-prestazioni.md) | confronti, profili, parametri |

<!-- Copia del rapporto di lavoro; i percorsi runs/ e bench/ sono nella cartella di lavoro, non in questo repository. -->

# HyperFS: prove multithread su SSD (22/12/2026)

## Condizioni

VM QEMU/KVM sul server, kernel 6.19.9, 32 CPU, 8 GB; immagine da 16 GB su `/` (ext4, dietro controller
MR9560-16i con propria cache), `cache=none`, virtio-blk, disco dichiarato non rotante. Lavoro totale fisso
(4 GiB, 64000 file) diviso fra i thread. Mediane di 3 ripetizioni. Tutte le 36 corse riuscite, contenuti
verificati, `fsck` pulito dopo ogni corsa su HyperFS. Dati grezzi: `runs/full/results.csv`.

## Mediane (op/s, o MiB/s per le prove sequenziali)

| Prova | FS | 1 | 2 | 4 | 8 | 16 | 32 |
|---|---|---:|---:|---:|---:|---:|---:|
| scrittura sequenziale | HyperFS | 332 | 336 | 306 | 276 | 272 | 261 |
| | ext4 | 584 | 892 | 969 | 981 | 981 | 970 |
| lettura sequenziale | HyperFS | 693 | 630 | 816 | 775 | 924 | 862 |
| | ext4 | 1850 | 4241 | 7110 | 8786 | 7804 | 8594 |
| lettura casuale 4K | HyperFS | 2365 | 4439 | 9747 | 15613 | 38156 | 55176 |
| | ext4 | 2799 | 5748 | 12259 | 21578 | 48554 | 74111 |
| scrittura casuale 4K | HyperFS | 18439 | 10875 | 8044 | 6734 | 6597 | 5968 |
| | ext4 | 49556 | 54755 | 57282 | 58879 | 59450 | 59362 |
| creazione file | HyperFS | 26197 | 25089 | 21562 | 11645 | 11186 | 11008 |
| | ext4 | 30897 | 41872 | 53463 | 59275 | 66794 | 63956 |
| stat (da cache) | HyperFS | 973338 | 1479458 | 2628852 | 3394787 | 5261799 | 9229797 |
| | ext4 | 852773 | 1490908 | 2415651 | 3803710 | 5932169 | 9389682 |
| lettura file piccoli | HyperFS | 4799 | 4175 | 8245 | 18170 | 34338 | 52319 |
| | ext4 | 3770 | 4418 | 8431 | 19242 | 42085 | 65903 |
| cancellazione | HyperFS | 33895 | 32918 | 31197 | 30352 | 30157 | 29228 |
| | ext4 | 68328 | 97612 | 171451 | 264996 | 311495 | 381333 |
| creazione, cartella comune | HyperFS | 25644 | 23329 | 23932 | 16126 | 13573 | 11308 |
| | ext4 | 30715 | 32352 | 33112 | 31070 | 30272 | 32332 |
| cancellazione, cartella comune | HyperFS | 34262 | 34882 | 30720 | 30596 | 28663 | 28568 |
| | ext4 | 63398 | 85839 | 102611 | 99269 | 84332 | 97343 |
| append + fdatasync | HyperFS | 288 | 271 | 264 | 251 | 250 | 254 |
| | ext4 | 359 | 490 | 688 | 1014 | 2004 | 3296 |
| rilettura dopo scritture | HyperFS | 298 | 438 | 578 | 621 | 739 | 623 |
| | ext4 | 1630 | 2599 | 3448 | 3929 | 4669 | 4647 |

## Lettura

- Le letture casuali e dei file piccoli scalano quasi come ext4.
- Le operazioni che modificano l'albero non scalano. Ipotesi (non profilata): il `tree_lock` unico.
- `fdatasync` resta a circa 250-290 op/s con qualsiasi numero di thread. Ipotesi: commit serializzati senza
  raggruppamento.
- Lettura sequenziale circa 10 volte più lenta di ext4. Ipotesi: ricerca nel B-tree per ogni blocco
  (`hfs_get_block`, limite già annotato nello stato di sviluppo) e verifica dei checksum.

## Limiti

- ext4 non calcola checksum sui dati, HyperFS sì: il confronto non è alla pari.
- Misure in VM, su file immagine e con la cache del controller: valgono per il confronto, non come prestazioni
  assolute dell'SSD.
- Alcune prove sui file piccoli oscillano fino al 40-60% fra ripetizioni.
- KASAN/lockdep: solo un carico ridotto a 8 thread, in emulazione, senza segnalazioni.

## Scrittura: una sola discesa per voce e `node_cache` di default (29-12-2026)

Una voce dell'albero si riscrive con una sola discesa anche se cambia dimensione o non c'era; una sovrascrittura non
cancella e reinserisce piu' le voci dell'estensione. `node_cache` e' acceso di default.

VM su file immagine, 32 vCPU, 8 GiB, 32 thread, mediane di 3 (op/s). "prima" e' `eb11149`.

| prova | prima | dopo | ext4 |
|---|---:|---:|---:|
| scrittura casuale 4K | 22296 | 41678 | 58111 |
| creazione | 15693 | 24580 | 62525 |
| creazione in cartella comune | 20253 | 27043 | 29861 |
| `append` + `fdatasync` | 1486 | 2028 | 3326 |
| cancellazione | 65721 | 85290 | 305078 |

Passano le 57 prove in VM sul kernel normale e su quello di debug.

## Cancellazione differita (parametro `lazy_delete`, predefinito acceso dal 28-12-2026)

Dal 28-12-2026 il lavoro in background aspetta che le cancellazioni si fermino (50 ms di quiete); parte lo stesso con
la coda a meta' (262144 inode) o dopo 5 secondi. `sync`, smontaggio e spazio esaurito la svuotano subito. Lo spazio dei
file cancellati torna quindi libero con un ritardo.

`unlink` al ritorno delle chiamate, VM su file immagine, 32 vCPU, 64000 file, mediane di 3 (op/s):

| thread | spento | acceso | acceso + `node_cache=1` |
|---:|---:|---:|---:|
| 1 | 70633 | 88812 | 107639 |
| 8 | 59302 | 88712 | 123966 |
| 32 | 59895 | 89003 | 115269 |

Contando anche `syncfs`, a 32 thread: 59037, 65721, 95009.

Le misure che seguono sono precedenti, con il lavoro avviato dopo 50 ms senza aspettare.

Stesso modulo, parametro spento/acceso, 3 ripetizioni per punto, 18 esecuzioni tutte ok con fsck pulito.
Mediane in operazioni/s (min-max). "ritorno" = prima di syncfs; l'altra riga include syncfs e svuotamento della coda.

| fase | thread | spento | acceso |
|---|---|---|---|
| unlink ritorno | 1 | 33110 (32510-35572) | 37496 (36924-37918) |
| unlink ritorno | 8 | 30318 (29371-31254) | 33779 (32714-35125) |
| unlink ritorno | 32 | 29198 (28884-32005) | 32467 (32239-34337) |
| unlink con syncfs | 1 | 31334 (30756-33358) | 34254 (34054-34372) |
| unlink con syncfs | 8 | 30064 (29275-30396) | 31319 (30524-33143) |
| unlink con syncfs | 32 | 29021 (28680-31778) | 31457 (31427-33824) |

`unlink_shared` (stessa directory): differenze piccole, intervalli quasi tutti sovrapposti.
Altre fasi: nessuna regressione distinguibile dalla dispersione (`readsmall` a 8 thread è più basso come mediana,
ma è molto variabile in entrambi i casi).

Guadagno circa 10% sul ritorno di unlink; la cancellazione continua a non scalare con i thread.
Ipotesi non profilata: domina la rimozione della voce di directory sotto `tree_lock`, che resta sincrona.
La pulizia del dizionario (nodi orfani) non è implementata.

Prova di debug (KASAN, lockdep) a 16 thread con cancellazione differita attiva: ok, fsck pulito, nessun avviso del kernel.

## Profilo a 32 thread (VM, perf e lock_stat)

Grezzi in `runs/prof/`. Script: `bench/run-prof.sh`. perf e lock_stat rallentano le prove: valgono le proporzioni.

| fase | tree_lock tenuto / durata fase (lock_stat) | dove va la CPU (perf) |
|---|---|---|
| unlink | 3,05 s / 3,16 s | 93% osq_lock (attesa a giro sul lock) |
| randwrite | 31,6 s / 33,0 s | 68% osq_lock, 11% rwsem_spin_on_owner |
| create | 7,3 s / 10,5 s | 22% crc32c; hfs_read_node 34% (inclusivo) |
| append_fsync | 24,5 s / 25,0 s, media 1,27 ms per presa in scrittura | do_commit sotto lock |

- Un solo `tree_lock` serializza le modifiche: le fasi di scrittura non possono scalare.
- `fsync`: ogni chiamata fa il suo commit completo con attesa dell'I/O e flush sotto il lock; 266 op/s a 1 thread,
  256-271 a 32. Nessun raggruppamento.
- `randwrite`: a 32 thread una singola presa del lock dura fino a 3,9 s (5,1 s a 1 thread): con ogni probabilità il
  commit che attende l'I/O dei dati, che ferma tutti gli altri scrittori.
- `hfs_read_node` ricalcola il crc32c di 4 KiB a ogni lettura, anche se il nodo è già in cache.
- `do_commit` scandisce le bitmap dell'intero volume a ogni commit (`_find_next_bit` 11% in append_fsync su 16 GiB):
  il costo cresce con la dimensione del volume.

Interventi, dal più piccolo: (1) commit di gruppo in fsync; (2) verifica del crc una sola volta per nodo letto da disco
(si perde il rilevamento di corruzioni in RAM); (3) attesa dell'I/O del commit fuori dal lock; (4) lock più fini sul
B+tree. Nessuno è implementato né misurato.

## Commit di gruppo in fsync (parametro `group_commit`, predefinito spento)

Stesso modulo, spento/acceso, 3 ripetizioni per punto, 18 esecuzioni tutte ok con fsck pulito.
`append_fsync` (4 KiB + fdatasync), mediana op/s (min-max):

| thread | spento | acceso |
|---|---|---|
| 1 | 293 (288-297) | 292 (283-303) |
| 8 | 278 (274-290) | 327 (321-404) |
| 32 | 258 (248-272) | 390 (385-398) |

Guadagno circa +18% a 8 thread e +51% a 32; nelle altre fasi nessuna differenza attribuibile alla modifica.
Resta lontano da ext4 (3296 op/s a 32 thread nella prova di base). Ipotesi non verificata: i gruppi restano piccoli
perché durante il commit gli altri scrittori sono fermi su `tree_lock`.

Verifiche con il parametro acceso: 13 prove funzionali, crash (10 giri), snapshot, torture (4 varianti), sette prove
con KASAN e lockdep, e la nuova `tools/vm/run-vm-group-test.sh` (16 scrittori con fsync, VM uccisa 8 volte). Una
versione rotta apposta, senza commit, fa fallire la nuova prova. La nuova prova usa `cache=writeback` sull'host: non
verifica l'ordine dei flush, che è coperto solo dalle prove torture esistenti (non concorrenti).

## Checksum dei nodi verificato una volta (parametro `verify_once`, predefinito spento)

Stesso modulo, spento/acceso, 3 ripetizioni per punto, 18 esecuzioni tutte ok con fsck pulito. Mediane (min-max).

| fase (32 thread) | spento | acceso |
|---|---|---|
| unlink op/s | 29549 (29544-29629) | 47572 (45044-54062) |
| create op/s | 11118 (11060-11527) | 16111 (15613-16388) |
| randwrite op/s | 5793 (5664-5843) | 9384 (8557-9565) |
| seqwrite MiB/s | 250 (249-250) | 392 (378-394) |
| seqread MiB/s | 854 (828-1084) | 1535 (1520-1887) |

A 1 e 8 thread il verso è lo stesso per le scritture. `append_fsync` invariato (domina il commit).

Eccezione: `readsmall` a 1 thread scende da 4931 (4458-5068) a 3128 (3062-3404); a 32 thread 52727 contro 45738.
Controllo: parametro acceso solo durante `readsmall` (scrittura identica), 1 thread: 4214 (3349-4332) contro 4470
(4163-4966). Il grosso del calo quindi non sembra venire dalla lettura; l'ipotesi è la disposizione su disco prodotta
dalle fasi precedenti, non verificata. La fase è molto variabile; una piccola differenza in lettura non è esclusa.

Con il parametro acceso passano tutte le prove funzionali, corruzione e riparazione comprese, crash, snapshot,
torture e il kernel di debug. Costo: una corruzione in RAM di un nodo già verificato non viene più rilevata, e lo stesso
vale per una scrittura diretta sul dispositivo montato, finché il nodo resta in cache.

I tre parametri (`lazy_delete`, `group_commit`, `verify_once`) non sono stati provati insieme.

## Benchmark sul disco reale (p1 e volumi di confronto), 22-12-2026

3 ripetizioni per punto, mediane (min-max); 90 esecuzioni tutte ok, fsck pulito nelle 18 con HyperFS.

**Due percorsi diversi, da non confrontare in assoluto.** In VM: HyperFS ed ext4 su p1 via virtio-blk. Sull'host: i
filesystem di confronto su p2-p8, nativi. Il confronto valido per HyperFS è con ext4 in VM. Le scritture sull'host
sono molto instabili (ext4 seqwrite 32 thread: 286-1903 MiB/s; causa non verificata). Dati casuali: compressione e
dedup non ne traggono vantaggio. La cache ARC di ZFS è fuori dal limite di 8 GiB.

`hyperfs-all` = `lazy_delete` + `group_commit` + `verify_once` (misurati insieme, mai provati insieme con i test).


### In VM su p1

| fase | thread | ext4 | hyperfs | hyperfs-all |
|---|---|---|---|---|
| seqwrite MiB/s | 1 | 1039 (502-1082) | 336 (330-342) | 566 (448-568) |
| seqwrite MiB/s | 8 | 1912 (1872-2001) | 344 (342-354) | 587 (575-601) |
| seqwrite MiB/s | 32 | 1838 (1754-1885) | 334 (326-336) | 564 (530-576) |
| seqread MiB/s | 1 | 2209 (1633-2401) | 674 (672-710) | 928 (928-929) |
| seqread MiB/s | 8 | 2893 (2784-2894) | 1174 (984-1262) | 1125 (1012-1279) |
| seqread MiB/s | 32 | 2738 (2736-2860) | 1283 (1282-1287) | 1389 (1310-1430) |
| randread op/s | 1 | 10377 (9952-10979) | 10197 (9923-10659) | 10300 (9954-10610) |
| randread op/s | 8 | 92535 (92268-96328) | 76150 (70331-77522) | 79863 (68993-80937) |
| randread op/s | 32 | 120568 (107907-160060) | 98924 (98778-131917) | 100512 (99389-137000) |
| randwrite op/s | 1 | 92626 (81329-124176) | 21822 (21595-22004) | 27469 (27296-27547) |
| randwrite op/s | 8 | 217242 (171844-221281) | 10214 (9860-10254) | 13668 (13069-15001) |
| randwrite op/s | 32 | 208862 (189614-250601) | 8210 (8166-8360) | 10826 (10675-11590) |
| create op/s | 1 | 33301 (32091-36755) | 26519 (26496-27403) | 41616 (39598-42108) |
| create op/s | 8 | 80962 (76416-82131) | 12369 (11874-17378) | 32997 (27950-34215) |
| create op/s | 32 | 83556 (68677-84065) | 11123 (11089-11415) | 15870 (15233-16289) |
| stat op/s | 1 | 826435 (731635-850231) | 912421 (901530-912928) | 986697 (941108-1019551) |
| stat op/s | 8 | 3829779 (3733458-3920699) | 3849068 (3433279-3851946) | 3992854 (3831545-4086913) |
| stat op/s | 32 | 10791479 (9195091-11114480) | 9348636 (8597528-9761767) | 9208104 (8659737-9365086) |
| readsmall op/s | 1 | 22006 (20665-24612) | 12716 (12044-13409) | 12782 (12320-14819) |
| readsmall op/s | 8 | 80187 (77919-82947) | 66756 (57773-67413) | 63132 (63086-68008) |
| readsmall op/s | 32 | 86382 (85300-144351) | 85712 (81608-98596) | 74655 (63358-98358) |
| unlink op/s | 1 | 67204 (66832-69549) | 34012 (32019-34045) | 56508 (52617-64122) |
| unlink op/s | 8 | 267186 (249760-336316) | 30637 (29894-31450) | 58140 (56150-67234) |
| unlink op/s | 32 | 363249 (301988-425006) | 29670 (29608-30580) | 54249 (54021-60633) |
| create_shared op/s | 1 | 33594 (32183-35463) | 26513 (26314-26686) | 40488 (39679-41302) |
| create_shared op/s | 8 | 35481 (32619-37766) | 16424 (11757-23267) | 17881 (17604-18082) |
| create_shared op/s | 32 | 34053 (29381-35799) | 11596 (11149-11704) | 19307 (19002-21023) |
| unlink_shared op/s | 1 | 55644 (55157-65595) | 35588 (34201-35711) | 60197 (53698-63574) |
| unlink_shared op/s | 8 | 95446 (83794-111094) | 28057 (27578-30768) | 50897 (47401-52883) |
| unlink_shared op/s | 32 | 95446 (81717-101581) | 27607 (27462-28799) | 48869 (44827-55095) |
| append_fsync op/s | 1 | 631 (616-697) | 467 (466-478) | 504 (495-578) |
| append_fsync op/s | 8 | 2631 (2481-2961) | 429 (428-439) | 642 (640-684) |
| append_fsync op/s | 32 | 7909 (7904-8759) | 346 (323-364) | 467 (430-494) |
| verify MiB/s | 1 | 1672 (1535-1734) | 364 (362-384) | 454 (448-464) |
| verify MiB/s | 8 | 1762 (1731-1808) | 1073 (1024-1114) | 1022 (985-1040) |
| verify MiB/s | 32 | 1776 (1771-1797) | 1104 (1016-1206) | 1066 (1056-1168) |

### Sull'host, confronto

| fase | thread | ext4 | xfs | btrfs | bees | lz4 | zstd | fastdedup |
|---|---|---|---|---|---|---|---|---|
| seqwrite MiB/s | 1 | 945 (280-1062) | 384 (305-1367) | 264 (204-767) | 630 (440-647) | 1518 (1458-1576) | 1041 (191-1496) | 623 (192-1435) |
| seqwrite MiB/s | 8 | 1409 (263-1921) | 1887 (198-1974) | 1048 (1004-1329) | 1243 (1198-1314) | 1699 (1698-1712) | 242 (186-1593) | 1469 (354-1726) |
| seqwrite MiB/s | 32 | 309 (286-1903) | 1908 (252-1964) | 1369 (834-1375) | 817 (771-862) | 1722 (1434-1737) | 559 (167-1212) | 298 (247-309) |
| seqread MiB/s | 1 | 1408 (1346-1418) | 1328 (1326-1434) | 1631 (1627-1681) | 1671 (1585-1676) | 1219 (1127-1451) | 1481 (1390-1755) | 1667 (1435-1843) |
| seqread MiB/s | 8 | 2529 (1592-2577) | 2239 (2154-2451) | 2071 (1993-2158) | 2030 (1958-2040) | 2253 (2193-2256) | 1881 (1777-2191) | 2124 (2105-2278) |
| seqread MiB/s | 32 | 2052 (1835-2098) | 2314 (1568-2345) | 1977 (1806-2064) | 2007 (1968-2026) | 2172 (2165-2187) | 1941 (1733-2150) | 1854 (1790-1900) |
| randread op/s | 1 | 16571 (15358-17229) | 15832 (14363-17011) | 13091 (12892-15611) | 15733 (15236-21395) | 10769 (8731-11068) | 11637 (8615-12732) | 8015 (7498-8019) |
| randread op/s | 8 | 119158 (80670-120731) | 117037 (80528-120109) | 109738 (106841-109830) | 107544 (107113-112248) | 56444 (55790-58544) | 45702 (44299-56618) | 52513 (49880-54316) |
| randread op/s | 32 | 244429 (200889-326102) | 324292 (247974-326766) | 312792 (310107-313345) | 280422 (276429-307951) | 59538 (58864-60966) | 53116 (42198-56916) | 49386 (46328-51876) |
| randwrite op/s | 1 | 155956 (86734-158298) | 62464 (58532-158151) | 44316 (41631-45695) | 45131 (41253-48048) | 2622 (2604-4347) | 1478 (1369-4768) | 3447 (3192-3519) |
| randwrite op/s | 8 | 351730 (71770-353848) | 367745 (56220-368681) | 40527 (34285-41724) | 12781 (8150-37230) | 4404 (4003-9939) | 1991 (1637-9092) | 14825 (13942-15330) |
| randwrite op/s | 32 | 98680 (75497-263882) | 323243 (43967-337551) | 33517 (32019-36452) | 8239 (7171-22134) | 7531 (3612-10733) | 2155 (1962-2167) | 13647 (11099-15565) |
| create op/s | 1 | 23642 (23564-23807) | 13772 (13003-14882) | 30809 (29927-30954) | 30089 (26881-30538) | 15488 (13464-18231) | 15434 (14027-18487) | 17848 (16978-18063) |
| create op/s | 8 | 60445 (35498-60589) | 23425 (22522-24767) | 35483 (31283-38569) | 8920 (8731-41391) | 32829 (32419-54693) | 32656 (23917-56870) | 39601 (20127-53846) |
| create op/s | 32 | 73351 (57329-73766) | 24138 (23932-25729) | 22284 (21829-22602) | 3246 (3228-11245) | 39784 (36922-55329) | 31737 (15744-35265) | 45190 (44127-54303) |
| stat op/s | 1 | 570624 (561004-574740) | 606038 (558106-607487) | 492324 (483206-494778) | 488397 (485585-494354) | 386711 (386276-396078) | 385991 (379097-397462) | 332880 (327565-360424) |
| stat op/s | 8 | 5120614 (4994794-5139270) | 5064158 (3930837-5199065) | 4316666 (4274291-4516186) | 4002139 (3416936-4032662) | 3574043 (3526227-3655079) | 3051959 (2091820-3319557) | 3140327 (3016455-3205542) |
| stat op/s | 32 | 6377720 (6354304-7493072) | 9329714 (6858241-10177090) | 5743297 (4250988-5927076) | 3665368 (3344012-4539546) | 6086158 (5060683-7041455) | 6616926 (6436223-6716756) | 5560054 (5078730-7350952) |
| readsmall op/s | 1 | 26235 (26102-29367) | 25642 (24569-27532) | 23628 (22804-23640) | 19472 (18839-21048) | 6252 (5436-6628) | 5785 (5368-6633) | 5889 (5401-6360) |
| readsmall op/s | 8 | 101631 (73017-102247) | 95759 (78226-96306) | 85008 (82492-85954) | 68748 (64565-73565) | 51151 (45894-58562) | 50293 (47914-57784) | 49235 (43038-57152) |
| readsmall op/s | 32 | 262090 (172278-268539) | 258666 (200247-262904) | 183570 (177903-188058) | 171262 (161379-177010) | 91199 (84400-109870) | 81258 (81193-82678) | 94450 (92412-101899) |
| unlink op/s | 1 | 49851 (48236-50229) | 21829 (21486-22155) | 28631 (28366-28959) | 22746 (22625-23502) | 22717 (21714-22734) | 22194 (22038-22350) | 22840 (21939-22908) |
| unlink op/s | 8 | 238318 (189884-242823) | 81705 (74934-81918) | 39398 (35305-40230) | 14776 (14599-18979) | 54965 (54218-65564) | 55256 (53438-64583) | 38846 (37069-42061) |
| unlink op/s | 32 | 385310 (275474-402390) | 118997 (106238-129760) | 25040 (20652-25694) | 12085 (11672-16167) | 56305 (52043-58203) | 55837 (51627-58943) | 38829 (37676-41776) |
| create_shared op/s | 1 | 23484 (23193-23507) | 14454 (13914-14554) | 30306 (29570-30512) | 25193 (22430-26605) | 17248 (13584-18861) | 16970 (16770-18482) | 15704 (7130-19200) |
| create_shared op/s | 8 | 26785 (24978-26827) | 14147 (13745-15578) | 17699 (17187-19856) | 10022 (8946-22695) | 17867 (15890-19678) | 19478 (19321-19954) | 19474 (18918-20425) |
| create_shared op/s | 32 | 27508 (25260-27843) | 14526 (14388-14681) | 16613 (16428-19880) | 2573 (2502-13422) | 19031 (18168-19423) | 19216 (19080-19452) | 16107 (15187-20349) |
| unlink_shared op/s | 1 | 47220 (46520-47801) | 23084 (22644-23086) | 28700 (28430-28797) | 24103 (23613-24965) | 21345 (21028-22026) | 21860 (21741-22106) | 22448 (21746-22903) |
| unlink_shared op/s | 8 | 95173 (88762-104161) | 25219 (23790-26455) | 19130 (17266-22128) | 14076 (11121-22354) | 32613 (31396-33028) | 32488 (32434-32729) | 31264 (31106-32670) |
| unlink_shared op/s | 32 | 95406 (83148-99877) | 13808 (13795-13873) | 24695 (22754-26670) | 1570 (1364-21091) | 31837 (31352-32026) | 32060 (31192-32197) | 30808 (29805-33438) |
| append_fsync op/s | 1 | 919 (884-919) | 327 (287-918) | 785 (774-788) | 795 (752-818) | 467 (409-1442) | 838 (432-1399) | 1474 (434-1502) |
| append_fsync op/s | 8 | 3860 (836-3863) | 3098 (2971-3264) | 2874 (2854-2886) | 2686 (2499-2819) | 1761 (1254-8023) | 7804 (3003-8300) | 2172 (1685-8198) |
| append_fsync op/s | 32 | 11878 (4237-12589) | 5850 (5770-6123) | 8752 (8692-8768) | 8020 (7846-8369) | 16750 (7308-26336) | 6866 (6205-8432) | 8292 (8099-26533) |
| verify MiB/s | 1 | 1220 (1010-1220) | 1019 (1009-1204) | 870 (858-983) | 1032 (949-1037) | 1295 (1088-1587) | 1543 (1209-1564) | 1443 (1168-1706) |
| verify MiB/s | 8 | 1691 (1092-1763) | 1622 (1242-1678) | 1411 (1298-1442) | 1334 (1332-1350) | 1852 (1789-2190) | 1736 (1726-2171) | 2123 (2108-2275) |
| verify MiB/s | 32 | 1279 (1154-1628) | 1664 (1096-1674) | 1394 (1356-1398) | 1391 (1379-1397) | 1838 (1622-2079) | 1579 (1575-1598) | 1856 (1796-1913) |

### Lettura dei risultati (confronto in VM, p1)

- A 1 thread HyperFS con i tre parametri è vicino o sopra ext4 su create (41616 contro 33301 op/s) e unlink
  (56508 contro 67204), e pari su stat e letture casuali.
- A 32 thread non scala: randwrite 8210 op/s (10826 con i parametri) contro 208862 di ext4; append_fsync 346 (467)
  contro 7909; create 11123 (15870) contro 83556. Senza parametri randwrite scende da 21822 op/s a 1 thread a 8210 a 32.
- Scrittura sequenziale a 32 thread: 334 MiB/s (564) contro 1838.
- I tre parametri aiutano: a 32 thread unlink +83%, seqwrite +69%, create +43%, randwrite +32%.
- `readsmall` a 1 thread qui è uguale con e senza parametri (12716 / 12782): il calo visto con `verify_once` non si ripete.

## Allineamento dei segmenti (`align_runs`), lettura di file PACKED su p1

VM direttamente su p1 (profilo di mkfs: 16 KiB), 8 file da 200 MB archiviati, circa 6100 segmenti; lettura da freddo,
10 ripetizioni per parte alternando l'ordine, tutte ok con fsck pulito. Casuale: 16000 letture da 4 KiB.
Acceso: tutti i segmenti allineati a 16 KiB; spento: circa uno su quattro (nelle prime 3 ripetizioni).

| lettura | thread | spento | acceso | differenza per coppia (coppie a favore) |
|---|---|---|---|---|
| rand op/s | 1 | 11103 (10240-11499) | 11306 (10814-12380) | +5.3% (6/10) |
| rand op/s | 16 | 55673 (47511-61692) | 59614 (51966-70313) | +7.8% (6/10) |
| seq MiB/s | 1 | 245 (236-260) | 234 (226-250) | -3.2% (2/10) |
| seq MiB/s | 8 | 746 (669-824) | 779 (679-879) | +7.1% (6/10) |

Prove con `align_runs` acceso in VM: base, packed, snapdel, bigpack, demone (pack, dedup, file grande), packed e
demone-pack con KASAN e lockdep: tutte superate. Non provato il ripiego su volume quasi pieno e frammentato.

**Conclusione:** nessun guadagno dimostrato. Le differenze per coppia vanno da -3% a +8% e il verso cambia da una
ripetizione all'altra (6 coppie su 10 a favore dove la mediana è positiva). Il +10-12% visto con 3 ripetizioni non si
ripete. `align_runs` resta spento. La misura copre solo la lettura, su questo disco e con questo carico.

## Finestra adattiva per i file PLAIN (23 dicembre 2026)

Parametro `adaptive_window`, **spento**. Una finestra di lettura e una di scrittura per volume, di 2^n blocchi (4 KiB –
8 MiB), salvate in 4 byte del profilo nel superblocco: lette al montaggio, riscritte solo se cambiano, a volume fermo o
allo smontaggio. In scrittura la finestra si dimezza se manca spazio contiguo. Il regolatore prova i gradini successivi
finché guadagna almeno il 5 %, guardando 4 gradini oltre il migliore (la curva in lettura ha avvallamenti), poi ogni
tanto riprova il gradino vicino. Il valore si salva solo a esplorazione finita.

### Finestre fisse contro adattiva (p1, 1 thread, mediane di 3, MiB/s)

| finestra (blocchi) | spenta | 1 | 4 | 16 | 64 | 256 | 1024 | 2048 | adattiva |
|---|---|---|---|---|---|---|---|---|---|
| lettura 2 GiB | 894 | 894 | 1528 | 1452 | 1812 | 1575 | 2560 | 2592 | 2497 |
| scrittura 1 GiB | 257 | 332 | 687 | 1190 | 1077 | 1248 | 1044 | 1190 | 1177 |

Valori imparati: lettura 1024–2048 blocchi, scrittura 16–128 (in scrittura da 16 in su si equivalgono).

### Benchmark multithread (p1, 3 ripetizioni, mediane; spenta / `wb_batch=256` / finestra)

| prova | 1 thread | 8 thread | 32 thread |
|---|---|---|---|
| seqwrite MiB/s | 330 / 697 / 690 | 334 / 1862 / 1754 | 315 / 1646 / 1545 |
| seqread MiB/s | 640 / 661 / 977 | 1263 / 2165 / 2166 | 1328 / 2062 / 2158 |
| verify MiB/s | 364 / 360 / 506 | 964 / 1321 / 1328 | 1082 / 1464 / 1460 |
| randwrite op/s | 21585 / 16120 / 23106 | 11514 / 16270 / 15195 | 9033 / 15277 / 14706 |
| create op/s | 26728 / 26741 / 25859 | 21228 / 16934 / 16182 | 13040 / 11425 / 11393 |

27 giri, tutti con `fsck` pulito. Con 8 e 32 thread la finestra vale quanto `wb_batch`; si distingue nella lettura a un
thread. `create` a 8 e 32 thread è più bassa di "spenta" sia con la finestra sia con i lotti, ma oscilla molto tra
esecuzioni (spenta a 8 thread: 12379 in quella precedente).

### Limiti

- **Carico misto:** nel benchmark la lettura salvata va da 1 a 16 blocchi, non 1024: con un solo valore per volume e
  accessi di tipo diverso il regolatore di lettura è instabile. Non ancora analizzato.
- L'esplorazione richiede qualche centinaio di MiB in sequenza nello stesso montaggio; se si smonta prima riparte da 1.
- Solo file PLAIN.

### Difetti trovati e corretti durante le misure

- `hfs_alloc_run` cercava la fine del buco libero scorrendo tutta la mappa a ogni chiamata (finestra di 1 blocco:
  31 MiB/s invece di 334).
- Il lotto di writeback restava della dimensione iniziale per tutta la chiamata, e il regolatore smetteva di misurare.
- Il cronometro di scrittura partiva dall'invio al disco, escludendo transazione e allocazione.
- La finestra fissa di prova (`window_force`) alimentava il regolatore.

Suite completa con la finestra accesa, normale e KASAN/lockdep: superata. La prova `window` sotto KASAN è passata dopo
aver allungato la fase di apprendimento del test (il driver non è cambiato).

### Analisi: perché nel carico misto la finestra di lettura resta bassa (23 dicembre 2026)

Metodo: modulo di prova con ogni decisione del regolatore nel log e le fasi di `mtbench` marcate (1 thread, p1), poi
finestre fisse sullo stesso carico (3 ripetizioni).

- **La curva in questo carico è piatta.** `seqread` a 1 thread, mediane: finestra 4 = 1083, 128 = 1075, 1024 =
  1188 MiB/s (un giro a 888). Con `dd` sullo stesso disco 4 → 1024 valeva 1528 → 2560. Causa probabile, non verificata:
  `mtbench` controlla ogni blocco letto ed è il consumatore a limitare.
- **Le misure sono rumorose.** A finestra costante una misura (32 MiB) ha deviazione standard del 26–35 % in lettura e
  del 33–45 % in scrittura sequenziale. Il regolatore decide con soglie del 2–5 % su una misura sola.
- Ne segue che su una curva piatta il valore salvato è quasi casuale (visti da 1 a 128 blocchi). Qui non costa, ma resta
  salvato: con 1 blocco una lettura tipo `dd` va a 894 invece di circa 2500 MiB/s, finché le prove di un gradino per
  volta (ogni 32 misure) non lo correggono.
- Le letture casuali **non** sono la causa: in tutta la fase `randread` c'è una sola decisione.

Rimedi proposti, non implementati: (1) mediana di più misure per gradino; (2) prove alternate corrente/vicino, per
annullare le variazioni del carico; (3) in caso di parità tenere la finestra più grande invece della più piccola.

## Posta sintetica su p1 (23 dicembre 2026)

20 000 messaggi, 297 MiB; VM con 32 vCPU; 3 ripetizioni, mediane, messaggi/s. Dati: `runs/mail/results.csv`.

| fase | HyperFS | ext4 | XFS | Btrfs |
|---|---|---|---|---|
| consegna (cp + sync) | 12 195 | 22 727 | 12 048 | 18 181 |
| lettura a freddo, 1 thread | 3 629 | 3 669 | 3 527 | 3 267 |
| lettura a freddo, 8 | 33 333 | 33 333 | 32 258 | 32 258 |
| lettura a freddo, 32 | 74 074 | 68 965 | 71 428 | 74 074 |
| dopo archiviazione PACKED, 1 / 8 / 32 | 3 220 / 20 618 / 29 850 | – | – | – |

Archiviazione (senza dizionari, un `hyperfs-ctl pack` per file): 20 000 file in 81-82 s; occupati poi 164 MiB (`df`).
Lo spazio prima dell'archiviazione e quello degli altri file system non è stato misurato. Contenuti verificati con md5,
fsck pulito. Indizio da verificare per il rallentamento: cache dei chunk di 4 MiB con ~75 000 espulsioni.

### Profilo della lettura PACKED (`bench/run-mailprof-p1.sh`, una ripetizione)

A 32 thread, con la cache dei chunk di 4 MiB: 77 % dei campioni di CPU in `osq_lock`, preso da `__mutex_lock` dentro
`packed_fill` (mutex unico `sbi->cclock`, attribuito dalla lettura del codice). Prova di controllo con
`chunk_cache_kb=0`, tempi per leggere tutti i messaggi (centesimi di secondo, risoluzione grossolana a 32 thread):

| thread | PLAIN | PACKED, cache 4 MiB | PACKED, cache spenta |
|---|---|---|---|
| 1 | 577 | 626 | 577 |
| 8 | 59 | 98 | 78 |
| 32 | 26 | 50 | 21 |

CPU occupata a 32 thread (tick su tutte le vCPU): 1479 con la cache, 505 senza. Nella prova a freddo la cache serve il
4 % circa dei chunk. A 8 thread resta un divario: fra le attese c'è la lettura sincrona dei blocchi in
`chunk_read_stored` (`__bread_gfp`).

### Cache dei chunk divisa per id (16 parti con la dimensione predefinita)

Stessa sessione, 3 ripetizioni, mediane in centesimi di secondo per leggere i 20 000 messaggi in PACKED
(`runs/mailprof-ccold`, `runs/mailprof-shard`, `runs/mailprof-shard-nocache`):

| thread | cache unica | cache divisa | cache spenta |
|---|---|---|---|
| 1 | 629 | 669 | 568 |
| 8 | 103 | 91 | 72 |
| 32 | 64 | 30 | 20 |

PLAIN nelle tre serie: 1 thread 549-596, 8 thread 58-64, 32 thread 26-27. A 1 thread la differenza fra cache unica e
divisa (629 e 669) ha intervalli che si toccano (625-650 e 633-672). Prove in VM (ccache, packed, dup, base, stress,
corrupt; ccache, packed, dup, stress con KASAN) superate. Anche divisa, la cache costa nella lettura a freddo: ogni
chunk viene copiato e inserito, e quasi nessuno viene riletto.

### Ammissione in cache solo alla seconda richiesta, a cache piena

PACKED, 3 ripetizioni, mediane in centesimi di secondo (`runs/mailprof-admit`; confronto `runs/mailprof-split2`, serie
girata poco prima con la sola cache divisa):

| thread | cache divisa | con filtro | PLAIN (serie col filtro) |
|---|---|---|---|
| 1 | 632 | 554 | 589 |
| 8 | 87 | 75 | 63 |
| 32 | 30 | 22 | 27 |

Riletture (`ccache`, un giro): con 64 MiB identiche a prima (9106 decompressioni, passate 500 e 270 ms); con 64 KiB i
successi scendono da 12 745 a 10 015, tempi invariati. Una prima versione, col filtro sempre attivo, portava la seconda
passata a 400 ms ed è stata scartata. Prove in VM, anche KASAN, superate.

### Il divario a 8 thread (`bench/run-mail8-p1.sh`, una ripetizione, profilo in `runs/mail8/hyperfs-r1.log`)

Nessun lock dominante. Quote inclusive dei campioni di CPU (le voci si sovrappongono):

| percorso | PLAIN | PACKED |
|---|---|---|
| lettura del file (`filemap_splice_read`) | 27 % | 58 % |
| decompressione (`ZSTD_decompressDCtx`) | - | 19 % |
| ricerche nel B-tree (`seek_leaf`) | 19 % | 17 % |
| indice dei chunk (`chunk_get`) | - | 8 % |
| lettura dei blocchi del chunk (`chunk_read_stored`) | - | 9 % |

Nelle serie di `runs/mailprof-admit` la CPU occupata a 8 thread è 551 tick in PACKED e 271 in PLAIN, per 75 e 63
centesimi di durata: i lettori PACKED passano quasi tutto il tempo sulla CPU. Le sospensioni in `chunk_read_stored`
sono poche, quindi l'attesa del disco, indicata prima come possibile causa, non è la principale. Ogni messaggio
richiede in media 3,8 decompressioni.

### Dimensione media dei chunk sulla posta (`bench/run-chunk-p1.sh`, `HYPERFS_PACK_CHUNK_KB`)

PACKED senza dizionari, un avvio per dimensione, mediana di 5 letture a freddo (centesimi di secondo), dati in
`runs/chunk4`, `chunk8`, `chunk16`. min = media/8, max = media x8 (64 KiB al massimo).

| chunk medio | 1 thread | 8 | 32 | chunk unici | riferimenti | byte memorizzati | occupati (df, KiB) |
|---|---|---|---|---|---|---|---|
| 4 KiB (predefinito) | 583 | 78 | 26 | 61 075 | 79 621 | 146 956 848 | 167 676 |
| 8 KiB | 507 | 69 | 22 | 37 724 | 46 712 | 148 098 997 | 165 836 |
| 16 KiB | 474 | 67 | 21 | 27 284 | 31 649 | 153 087 766 | 169 788 |

Tempo di archiviazione invariato (68-70 s). PLAIN non rimisurato in questa sessione (serie precedenti: 8 thread 58-64).
Il predefinito non è cambiato.

Il predefinito è poi passato a 8 KiB (1 / 8 / 64). Test unitari e prove in VM di PACKED e del demone superati, anche una
parte con KASAN, tranne `treelay` (fallisce allo stesso modo col modulo e gli strumenti di prima, con questo corpus).
Adeguate due prove: `seq` (file più grande) e `daemon-pack` (la coda casuale dei messaggi non veniva generata perché
nella VM `od` non produce nulla).

## Confronto rifatto con i predefiniti attuali (`wb_batch=256`, `group_commit`, `lazy_seal`)

Modulo al commit `88dbe39`. È stato rieseguito solo HyperFS, con lo stesso carico, kernel (6.19.9) e tipo di volume (immagine su file in VM, 32 CPU,
8 GB, 4 GiB e 64000 file) della prima tabella di questo documento; i valori di ext4 sono quelli di allora. Mediane di 3
ripetizioni, op/s o MiB/s; 18 esecuzioni, `fsck` pulito.

| prova | FS | 1 | 2 | 4 | 8 | 16 | 32 |
|---|---|---:|---:|---:|---:|---:|---:|
| scrittura sequenziale | HyperFS | 458 | 696 | 706 | 715 | 749 | 754 |
|  | ext4 | 584 | 892 | 969 | 981 | 981 | 970 |
| lettura sequenziale | HyperFS | 577 | 1177 | 1741 | 2117 | 2761 | 2853 |
|  | ext4 | 1850 | 4241 | 7110 | 8786 | 7804 | 8594 |
| lettura casuale 4K | HyperFS | 2352 | 4887 | 9904 | 20931 | 43272 | 71672 |
|  | ext4 | 2799 | 5748 | 12259 | 21578 | 48554 | 74111 |
| scrittura casuale 4K | HyperFS | 21299 | 22548 | 22888 | 22513 | 22137 | 22061 |
|  | ext4 | 49556 | 54755 | 57282 | 58879 | 59450 | 59362 |
| creazione file | HyperFS | 36187 | 33857 | 34026 | 27884 | 14892 | 15196 |
|  | ext4 | 30897 | 41872 | 53463 | 59275 | 66794 | 63956 |
| stat (da cache) | HyperFS | 899871 | 1578834 | 2578184 | 3727939 | 5127486 | 8084505 |
|  | ext4 | 852773 | 1490908 | 2415651 | 3803710 | 5932169 | 9389682 |
| lettura file piccoli | HyperFS | 2238 | 4110 | 7494 | 13497 | 20243 | 45060 |
|  | ext4 | 3770 | 4418 | 8431 | 19242 | 42085 | 65903 |
| cancellazione | HyperFS | 54625 | 50663 | 49405 | 47771 | 49485 | 47546 |
|  | ext4 | 68328 | 97612 | 171451 | 264996 | 311495 | 381333 |
| creazione, cartella comune | HyperFS | 35451 | 32863 | 30348 | 23893 | 17922 | 20045 |
|  | ext4 | 30715 | 32352 | 33112 | 31070 | 30272 | 32332 |
| cancellazione, cartella comune | HyperFS | 64227 | 53360 | 53260 | 50610 | 49349 | 49946 |
|  | ext4 | 63398 | 85839 | 102611 | 99269 | 84332 | 97343 |
| append + fdatasync | HyperFS | 300 | 266 | 353 | 485 | 340 | 300 |
|  | ext4 | 359 | 490 | 688 | 1014 | 2004 | 3296 |
| rilettura dopo scritture | HyperFS | 318 | 529 | 832 | 1018 | 1258 | 1273 |
|  | ext4 | 1630 | 2599 | 3448 | 3929 | 4669 | 4647 |

- La differenza da HyperFS della prima tabella **non è tutta merito dei predefiniti**: fra le due misure il modulo è
  cambiato anche per altro. L'effetto dei soli predefiniti, a parità di codice, è in `17-limiti-risolti.md`.
- La lettura di file piccoli a 1 thread è circa la metà di allora (2238 contro 4799 op/s). Il modulo precedente a queste
  ultime modifiche dà lo stesso valore (circa 2200): il calo viene da prima, e la causa non è stata cercata.
- Gli altri file system non sono stati rimisurati.

### Parametri sui file PLAIN

Stesse condizioni, mediane (min-max) di 3; 18 esecuzioni per `wb_batch=0` e finestra, `fsck` pulito.

| prova | thread | `wb_batch=0` | `wb_batch=256` (predefinito) | 256 + `adaptive_window` |
|---|---|---|---|---|
| scrittura sequenziale MiB/s | 1 | 595 (587-604) | 458 (306-731) | 698 (460-772) |
| scrittura sequenziale MiB/s | 8 | 465 (454-504) | 715 (706-732) | 721 (682-733) |
| scrittura sequenziale MiB/s | 32 | 414 (401-460) | 754 (753-778) | 635 (511-796) |
| lettura sequenziale MiB/s | 1 | 718 (642-742) | 577 (572-609) | 1037 (844-1105) |
| lettura sequenziale MiB/s | 8 | 990 (926-1182) | 2117 (2089-2311) | 2409 (2407-2509) |
| lettura sequenziale MiB/s | 32 | 1106 (1098-1234) | 2853 (2776-3316) | 2093 (1733-3092) |
| scrittura casuale op/s | 1 | 23695 (22017-25730) | 21299 (19960-27970) | 25124 (24650-25410) |
| scrittura casuale op/s | 8 | 11704 (11608-12845) | 22513 (21829-22600) | 23088 (21916-25057) |
| scrittura casuale op/s | 32 | 11267 (10171-11302) | 22061 (22003-22094) | 20827 (18184-23008) |
| creazione op/s | 1 | 36992 (35872-37064) | 36187 (32458-36511) | 36331 (36183-36392) |
| creazione op/s | 8 | 33642 (33206-33963) | 27884 (24787-28568) | 32422 (27881-33476) |
| creazione op/s | 32 | 16144 (15960-16849) | 15196 (14588-15629) | 17027 (16422-17674) |
| lettura file piccoli op/s | 1 | 2299 (2195-2512) | 2238 (2152-2266) | 2396 (2252-2537) |
| lettura file piccoli op/s | 8 | 15358 (15276-15822) | 13497 (12412-16387) | 19269 (18817-19293) |
| lettura file piccoli op/s | 32 | 46063 (37191-56304) | 45060 (38579-51382) | 55698 (39364-58248) |

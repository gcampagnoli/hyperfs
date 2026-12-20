# HyperFS — stato dello sviluppo (server di prova, 20/12/2026)

## Fatto

| Fase | Stato | Dove |
|---|---|---|
| F0 ambiente | Fatto: header 6.18.32 pronti (`make modules_prepare` in `/usr/src`), QEMU/KVM e busybox installati con emerge, kernel di debug in `<progetto>/kdebug` | `kmod/`, `tools/vm/` |
| F1 formato + libreria C++23 + strumenti | Fatto, uscita verificata | `include/hyperfs_format.h`, `user/` |
| F2 modulo in sola lettura | Fatto su kernel dist 6.18.32 in VM; kernel di debug: vedi sotto | `kmod/` |
| F3 scrittura | Da fare | |

### Formato (bozza v0, realizzata)
Come in `03-piano-v0.1.md`, con queste scelte concrete (tutte in `include/hyperfs_format.h`):
- Superblocchi nei blocchi 0 e 1, vince quello valido con generazione più alta; dati dal blocco 2.
- Nodi: intestazione da 32 byte con crc32c, foglie in stile btrfs (elementi in testa, dati dal fondo).
- Elementi: `INODE`, `DIR_ENTRY` (offset = FNV-1a 64 bit del nome ridotto a 62 bit, sondaggio lineare
  nelle collisioni; 62 bit perché `2 + offset` è il cookie di `readdir`, un `loff_t`), `FILE_EXTENT`
  (INLINE / PLAIN, al massimo 512 blocchi), `CSUM` (crc32c per blocco di ogni estensione PLAIN).
- crc32c = valore di `crc32c(~0, buf, len)` del kernel, senza inversione finale.
- File ≤ 2 KiB e symlink vanno INLINE.
- `used_blocks` è il segnaposto di fine area usata; la bitmap dello spazio libero arriva in F3.

### Strumenti (`user/`, CMake, C++23)
Un solo eseguibile `hyperfs` con sottocomandi, più i nomi `mkfs.hyperfs`, `fsck.hyperfs`,
`hyperfs-import`, `hyperfs-export`, `hyperfs-dump` (link simbolici creati da CMake).

```
cmake -S user -B user/build -DCMAKE_BUILD_TYPE=Release && cmake --build user/build
user/build/hyperfs-import cartella immagine.img   # costruisce il volume offline
user/build/fsck.hyperfs immagine.img              # B-tree, chiavi, nlink, estensioni, checksum dati
user/build/hyperfs-export immagine.img cartella-nuova
```
Verificato: `genera_prova.py` e una Maildir sintetica da 30000 file escono identici byte per byte
(contenuto, hard link, symlink, buchi, mtime in ns), `fsck` pulito, e un byte corrotto in un blocco
dati viene rilevato.

### Modulo (`kmod/`)
`make -C kmod` produce `hyperfs.ko`. Montaggio con `get_tree_bdev`, lookup, readdir, read (page cache
con `block_read_full_folio` e `mpage_readahead`), mmap in lettura, esecuzione di binari, symlink,
file speciali, statfs. Sempre in sola lettura: il montaggio forza `SB_RDONLY` e `remount,rw` dà `EROFS`.
Tutto ciò che arriva dal disco è validato (checksum dei nodi, limiti, livelli).

Limiti noti di F2, da chiudere più avanti:
- i checksum dei **dati** non sono ancora verificati dal kernel (li verificano `fsck` ed `export`);
  serve una `end_io` propria, da fare insieme alla scrittura;
- `hfs_get_block` fa una ricerca nell'albero per blocco: va aggiunta una cache delle estensioni;
- niente xattr, ACL, `DIR_INDEX`; il `..` di `readdir` usa il genitore del dentry.

## Come provare il modulo (mai sull'host)

```
tools/vm/run-vm-test.sh <cartella-di-lavoro>                       # kernel dist 6.18.32
KERNEL=... KO=... tools/vm/run-vm-test.sh <cartella-di-lavoro>     # kernel di debug
```
Lo script costruisce l'albero di prova, lo importa in un'immagine, la passa alla VM in sola lettura
e confronta metadati, dimensioni, symlink e sha256 con un manifesto prodotto sull'host.

## Kernel di debug
`<progetto>/kdebug/build-debug-kernel.sh` costruisce il 6.18.32 con KASAN, lockdep e DEBUG_ATOMIC_SLEEP
(sorgenti linux-6.18 + patch-6.18.32, senza genpatches). Prova F2 superata anche lì: nessun
KASAN/lockdep/BUG/WARNING nel dmesg (modulo compilato contro quel kernel in `kdebug/kmod-debug`).

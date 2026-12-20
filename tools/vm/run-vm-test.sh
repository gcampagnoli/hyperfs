#!/bin/bash
# Prova F2 del modulo in una macchina virtuale QEMU/KVM. Non tocca dati reali:
# crea un albero di prova, lo importa in un'immagine, e la passa alla VM in sola lettura.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-test.sh <cartella-di-lavoro-vuota-o-nuova>}
KVER=${KVER:-$(uname -r)}
KERNEL=${KERNEL:-/boot/vmlinuz-$KVER}
KO=${KO:-$TOP/kmod/hyperfs.ko}
HFS=$TOP/user/build
BB=$(command -v busybox)
mkdir -p "$W"; rm -rf "$W/src" "$W/initrd" "$W/manifest"
python3 "$TOP/tools/test/genera_prova.py" "$W/src" >/dev/null
mkdir "$W/src/bin"; cp "$BB" "$W/src/bin/busybox"
# file piccoli (inline) e uno con nome lungo, e una cartella con molte voci (readdir a piu' pagine)
printf 'ciao\n' > "$W/src/nuovi/piccolo.txt"
mkdir "$W/src/molti"; for i in $(seq 1 600); do echo "$i" > "$W/src/molti/file_numero_$i"; done
mkdir "$W/src/lunghi"; n=$(printf 'n%.0s' $(seq 1 250)); echo x > "$W/src/lunghi/$n"
"$HFS/hyperfs-import" -L vmtest "$W/src" "$W/vm.img" >/dev/null
"$HFS/fsck.hyperfs" "$W/vm.img" | tail -1

# manifesto (stesso formato prodotto dentro la VM)
mkdir -p "$W/manifest"
( cd "$W/src" && find . -exec stat -c '%n %f %h %u %g %Y' {} + | LC_ALL=C sort > "$W/manifest/meta.txt"
  find . -type f -exec stat -c '%n %s' {} + | LC_ALL=C sort > "$W/manifest/sizes.txt"
  find . -type l | LC_ALL=C sort | while read -r l; do echo "$l -> $(readlink "$l")"; done > "$W/manifest/links.txt"
  find . -type f -exec sha256sum {} + | LC_ALL=C sort -k2 > "$W/manifest/sha.txt"
  find . | wc -l > "$W/manifest/count.txt" )
cp "$W/src/vecchi/casuale.bin" "$W/manifest/casuale.bin"

# initramfs
mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt,manifest}
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"
# busybox dinamico: copia interprete e librerie con gli stessi percorsi
for l in $(ldd "$BB" | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")"; cp -L "$l" "$W/initrd$l"; done
install -m755 "$HERE/guest-init.sh" "$W/initrd/init"
cp -a "$W/manifest/." "$W/initrd/manifest/"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )

qemu-system-x86_64 -enable-kvm -cpu host -smp 2 -m 1G -nographic -no-reboot \
  -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=4 rdinit=/init" \
  -drive file="$W/vm.img",if=virtio,format=raw,readonly=on \
  -display none -serial mon:stdio 2>&1 | tee "$W/vm.log"
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" && echo ">>> PROVA SUPERATA" || { echo ">>> PROVA FALLITA"; exit 1; }

#!/bin/bash
# Scrittura parziale nei file PACKED. Uso: run-vm-overlay-test.sh <cartella-di-lavoro>
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-reflink-test.sh <cartella-di-lavoro>}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=${HFS:-$TOP/user/build}; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/src" "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
gcc -O2 -static -o "$W/initrd/fsops" "$TOP/tools/test/fsops.c"
echo base > "$W/src/base.txt"
"$HFS/hyperfs-import" ${MKFSARGS:-} --slack-mb 160 "$W/src" "$W/v.img" >/dev/null
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"; cp "$HFS/hyperfs-ctl" "$W/initrd/"
for b in "$BB" "$HFS/hyperfs-ctl"; do for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")" "$W/initrd/lib64"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done; done
cp "$HERE/guest-overlay-init.sh" "$W/initrd/init"; chmod 755 "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 1200 qemu-system-x86_64 $KVMOPT -smp 4 -m ${VM_MEM:-2G} -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=4 rdinit=/init" -drive file="$W/v.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tr -d '\r' > "$W/vm.log" || true
grep -aE '^(==|MUTATE|INFO|hyperfs|errore|pack|IDENTICI|FALLITO|HYPERFS)|BUG:|WARNING:|KASAN|ABORT|CHECKSUM|possible ' "$W/vm.log" || true
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA (VM)"; exit 1; }
echo "== fsck sull'host"
"$HFS/fsck.hyperfs" "$W/v.img" | tail -3
"$HFS/fsck.hyperfs" "$W/v.img" >/dev/null || { echo ">>> FSCK FALLITO"; exit 1; }
echo "== confronto byte per byte sull'immagine esportata"
"$HFS/hyperfs-export" "$W/v.img" "$W/out" >/dev/null
diff -r "$W/out/ref" "$W/out/c" || { echo ">>> CONTENUTO DIVERSO"; exit 1; }
echo ">>> PROVA SCRITTURA PARZIALE SUPERATA"

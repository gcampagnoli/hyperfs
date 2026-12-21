#!/bin/bash
# F10: aree di lancio su file PACKED: il demone li ripristina (programma lanciato spesso) e li ridispone.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-daemon-launch-test.sh <cartella-di-lavoro>}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
"$HFS/mkfs.hyperfs" ${MKFSARGS:-} -L daemon -s 128 "$W/d.img" >/dev/null
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"
cp "$HFS/hyperfs-ctltest" "$HFS/hyperfs-ctl" "$HFS/hyperfsd" "$W/initrd/"
for b in "$BB" "$HFS/hyperfsd"; do for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")"; cp -L "$l" "$W/initrd$l"; mkdir -p "$W/initrd/lib64"; cp -L "$l" "$W/initrd/lib64/"; done; done
install -m755 "$HERE/guest-daemon-launch-init.sh" "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 400 qemu-system-x86_64 $KVMOPT -smp 2 -m 512M -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=5 rdinit=/init" -drive file="$W/d.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tr -d '\r' > "$W/vm.log" || true
grep -aE '^(D\||FALLITO|programma|demone|HYPERFS)|BUG:|WARNING:|KASAN|ABORT|CHECKSUM' "$W/vm.log" | cut -c1-220
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA (VM)"; exit 1; }
L=$(grep -a '^D|' "$W/vm.log")
ok() { echo "$L" | grep -qE "$1" || { echo ">>> MANCA nel log del demone: $1"; exit 1; }; }
no() { echo "$L" | grep -qE "$1" && { echo ">>> NON DOVEVA comparire: $1"; exit 1; } || true; }
ok 'RIPRISTINATO /mnt/prog \(programma lanciato spesso'
ok 'RIPRISTINATO /mnt/data \(programma lanciato spesso'
ok 'RIDISPOSTO /mnt/data'
ok 'ordine fisico verificato \(FIBMAP\) per /mnt/data'
no 'ATTENZIONE'
no 'non riuscit'
"$HFS/fsck.hyperfs" "$W/d.img" | tail -2 || { echo ">>> FSCK FALLITO"; exit 1; }
echo ">>> PROVA F10 (LANCIO SU FILE PACKED) SUPERATA"

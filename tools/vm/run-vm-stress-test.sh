#!/bin/bash
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-stress-test.sh <cartella-di-lavoro>}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox)
mkdir -p "$W"; rm -rf "$W/initrd" "$W/s.img"
head -c 1048576 /dev/urandom > "$W/pat"
"$HFS/mkfs.hyperfs" ${MKFSARGS:-} -L stress -s 24 "$W/s.img" >/dev/null
mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"
for l in $(ldd "$BB" | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")"; cp -L "$l" "$W/initrd$l"; done
install -m755 "$HERE/guest-stress-init.sh" "$W/initrd/init"; cp "$W/pat" "$W/initrd/pat"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
qemu-system-x86_64 $KVMOPT -smp 4 -m ${VM_MEM:-1G} -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=5 rdinit=/init" -drive file="$W/s.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tee "$W/vm.log" | grep -aE '^(==|riempito|spazio|worker|FALLITO|RILETTURA|HYPERFS|\[ *[0-9.]+\] (hyperfs|BUG|WARN|KASAN))|BUG:|WARNING:|KASAN|possible|ABORT'
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA (VM)"; exit 1; }
"$HFS/fsck.hyperfs" "$W/s.img" | tail -2 || { echo ">>> FSCK FALLITO"; exit 1; }
echo ">>> PROVA DI STRESS SUPERATA"

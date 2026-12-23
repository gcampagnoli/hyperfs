#!/bin/bash
# Finestra adattiva. uso: run-vm-window-test.sh <cartella-di-lavoro>
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-window-test.sh <cartella-di-lavoro>}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
"$HFS/mkfs.hyperfs" ${MKFSARGS:-} -L window -s ${VOL_MB:-384} "$W/b.img" >/dev/null

cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"
for l in $(ldd "$BB" | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")"; cp -L "$l" "$W/initrd$l"; done
install -m755 "$HERE/guest-window-init.sh" "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 1800 qemu-system-x86_64 $KVMOPT -smp 4 -m 2G -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=5 rdinit=/init ${APPEND:-}" -drive file="$W/b.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tr -d '\r' > "$W/vm.log" || true
grep -aE "^(==|file|scritti|FALLITO|HYPERFS|[0-9]+$)|finestr|BUG:|WARNING:|KASAN|ABORT|CHECKSUM" "$W/vm.log" | cut -c1-200
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FINESTRA ADATTIVA FALLITA (VM)"; exit 1; }
"$HFS/fsck.hyperfs" "$W/b.img" | tail -3
echo ">>> PROVA FINESTRA ADATTIVA SUPERATA"

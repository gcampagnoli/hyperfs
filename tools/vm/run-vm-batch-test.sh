#!/bin/bash
# Writeback a lotti (wb_batch): contenuto confrontato con un riferimento, poi fsck. uso: run-vm-batch-test.sh <cartella-di-lavoro>
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-batch-test.sh <cartella-di-lavoro>}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
"$HFS/mkfs.hyperfs" ${MKFSARGS:-} -L batch -s ${VOL_MB:-512} "$W/b.img" >/dev/null
gcc -O2 -Wall -static -pthread -o "$W/initrd/wbtest" "$TOP/tools/test/wbtest.c"
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"
for l in $(ldd "$BB" | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")"; cp -L "$l" "$W/initrd$l"; done
install -m755 "$HERE/guest-batch-init.sh" "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 1800 qemu-system-x86_64 $KVMOPT -smp 4 -m 1G -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=5 rdinit=/init" -drive file="$W/b.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tr -d '\r' > "$W/vm.log" || true
grep -aE '^(PARAM|giro|DIVERSO|FALLITO|HYPERFS)|BUG:|WARNING:|KASAN|ABORT|CHECKSUM' "$W/vm.log"
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA WRITEBACK A LOTTI FALLITA (VM)"; exit 1; }
"$HFS/fsck.hyperfs" "$W/b.img" | tail -3
echo ">>> PROVA WRITEBACK A LOTTI SUPERATA"

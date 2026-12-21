#!/bin/bash
# hyperfsd archivia un file grande (oltre 16 MiB) a campate.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-daemon-pack-test.sh <cartella-di-lavoro>}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
"$HFS/mkfs.hyperfs" ${MKFSARGS:-} -L dbig -s 400 "$W/d.img" >/dev/null
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"
cp "$HFS/hyperfs-ctltest" "$HFS/hyperfs-ctl" "$HFS/hyperfsd" "$W/initrd/"
for b in "$BB" "$HFS/hyperfsd" "$HFS/hyperfs-ctl"; do for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")"; cp -L "$l" "$W/initrd$l"; mkdir -p "$W/initrd/lib64"; cp -L "$l" "$W/initrd/lib64/"; done; done
install -m755 "$HERE/guest-daemon-big-init.sh" "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 600 qemu-system-x86_64 $KVMOPT -smp 2 -m 1G -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=5 rdinit=/init" -drive file="$W/d.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tr -d '\r' > "$W/vm.log" || true
grep -aE '^(D\||FALLITO|PACKED|demone|scrittura|letture|m0 ripristinato|HYPERFS|generazione|telemetria|supporto)|BUG:|WARNING:|KASAN|ABORT|CHECKSUM' "$W/vm.log" | cut -c1-200 | grep -vE '^D\|.*(SIMULA|^D\| *$)' | tail -45
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA (VM)"; exit 1; }
"$HFS/fsck.hyperfs" "$W/d.img" | tail -3
echo ">>> PROVA DEL FILE GRANDE (DEMONE) SUPERATA"

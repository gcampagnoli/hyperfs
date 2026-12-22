#!/bin/bash
# Gara mmap / conversioni di foglia. Uso: run-vm-mmaprace-test.sh <cartella-di-lavoro>   (DURATA secondi)
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-mmaprace-test.sh <cartella-di-lavoro>}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
"$HFS/mkfs.hyperfs" ${MKFSARGS:-} -L mr -s ${VOL_MB:-128} "$W/m.img" >/dev/null
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"; cp "$HFS/hyperfs-ctl" "$HFS/hfs-mmaprace" "$W/initrd/"
for b in "$BB" "$HFS/hyperfs-ctl" "$HFS/hfs-mmaprace"; do for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")" "$W/initrd/lib64"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done; done
echo "DURATA=${DURATA:-120}" > "$W/initrd/conf"
install -m755 "$HERE/guest-mmaprace-init.sh" "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 1800 qemu-system-x86_64 $KVMOPT -smp 4 -m 768M -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=4 rdinit=/init" -drive file="$W/m.img",if=virtio,format=raw -display none \
  -serial mon:stdio < /dev/null 2>&1 | tr -d '\r' > "$W/vm.log" || true
grep -aE '^(MMAPRACE|INFO|FALLITO|HYPERFS)|hyperfs:|BUG:|WARNING:|KASAN' "$W/vm.log" | head -30
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA"; exit 1; }
"$HFS/fsck.hyperfs" "$W/m.img" | tail -3
echo ">>> PROVA GARA MMAP SUPERATA"

#!/bin/bash
# F6, prova F: latenza della posta con e senza ottimizzatore. Uso: run-vm-f6-test.sh <cartella-di-lavoro> <corpus-rappresentativo>
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso}; CORPUS=${2:?uso}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt} "$W/src"
cp -r "$CORPUS" "$W/src/corpus"
gcc -O2 -static -o "$W/mailload" "$TOP/tools/test/mailload.c"
"$HFS/hyperfs-import" ${MKFSARGS:-} --slack-mb ${SLACK_MB:-400} "$W/src" "$W/f.img" >/dev/null
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"; cp "$W/mailload" "$HFS/hyperfs-ctl" "$HFS/hyperfsd" "$W/initrd/"
for b in "$BB" "$HFS/hyperfsd"; do for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")"; cp -L "$l" "$W/initrd$l"; mkdir -p "$W/initrd/lib64"; cp -L "$l" "$W/initrd/lib64/"; done; done
sed "s/\${F6_SECS:-12}/${F6_SECS:-12}/" "$HERE/guest-f6-init.sh" > "$W/initrd/init"; chmod +x "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 900 qemu-system-x86_64 $KVMOPT -smp ${VM_CPUS:-2} -m ${VM_MEM:-1G} -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=5 rdinit=/init" -drive file="$W/f.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tr -d '\r' > "$W/vm.log" || true
grep -aE '^(==|RESULT|BURST|FALLITO|HYPERFS)|BUG:|WARNING:|KASAN|ABORT|CHECKSUM' "$W/vm.log"
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA F FALLITA (VM)"; exit 1; }
"$HFS/fsck.hyperfs" "$W/f.img" | tail -2

#!/bin/bash
# Il demone classifica il contenuto dei file inattivi (--identify) con i plugin di formato.
# Uso: run-vm-daemon-identify-test.sh <cartella-di-lavoro> <cartella-corpus>
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso}; CORPUS=${2:?uso}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=${HFS:-$TOP/user/build}; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
"$HFS/hyperfs-import" ${MKFSARGS:-} --slack-mb ${SLACK_MB:-200} "$CORPUS" "$W/c.img" | tail -1
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"; cp "$HFS/hyperfs-ctl" "$HFS/hyperfs-dictstat" "$HFS/hyperfsd" "$W/initrd/"
for b in "$BB" "$HFS/hyperfs-ctl" "$HFS/hyperfs-dictstat" "$HFS/hyperfsd"; do for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")" "$W/initrd/lib64"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done; done
mkdir -p "$W/initrd/formats"; cp "$HFS/formats/"*.so "$W/initrd/formats/"
for b in "$W/initrd/formats/"*.so; do for l in $(ldd "$b" | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done; done
install -m755 "$HERE/guest-daemon-identify-init.sh" "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 1800 qemu-system-x86_64 $KVMOPT -smp 2 -m ${VM_MEM:-1G} -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=5 rdinit=/init" -drive file="$W/c.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tr -d '\r' > "$W/vm.log" || true
grep -aE '^(FILE|D\||DIZ|STAT|PASSO|INFO|demone|CONTENUTO|FALLITO|HYPERFS)|BUG:|WARNING:|KASAN|ABORT|CHECKSUM' "$W/vm.log"
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA (VM)"; exit 1; }
"$HFS/fsck.hyperfs" "$W/c.img" | tail -3
grep -aq 'plugin caricato: headers' "$W/vm.log" || { echo ">>> plugin non caricato"; exit 1; }
grep -aq 'classificazione (file/byte):' "$W/vm.log" || { echo ">>> il demone non ha classificato"; exit 1; }
grep -aq 'non riuscit' "$W/vm.log" && { echo ">>> operazione del demone non riuscita"; exit 1; }
echo ">>> PROVA CLASSIFICAZIONE SUPERATA"

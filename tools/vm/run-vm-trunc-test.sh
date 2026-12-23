#!/bin/bash
# uso: run-vm-trunc-test.sh <cartella-di-lavoro> ; KO deve essere il modulo con il ritardo dentro hfs_truncate.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso}; KERNEL=${KERNEL:?}; KO=${KO:?}; HFS=$TOP/user/build; BB=$(command -v busybox)
mkdir -p "$W"; rm -rf "$W/initrd" "$W/t.img"
"$HFS/mkfs.hyperfs" -L trunc -s 512 "$W/t.img" >/dev/null
mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"
for l in $(ldd "$BB" | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")"; cp -L "$l" "$W/initrd$l"; done
install -m755 "$HERE/guest-trunc-init.sh" "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout -s KILL 120 qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 1G -nographic -no-reboot -kernel "$KERNEL" \
  -initrd "$W/initrd.img" -append "console=ttyS0 panic=-1 loglevel=5 rdinit=/init" \
  -drive file="$W/t.img",if=virtio,format=raw,cache=writeback -display none > "$W/log" 2>&1 < /dev/null &
q=$!
for i in $(seq 1 600); do grep -aq '^ORA' "$W/log" && break; sleep 0.1; done
kill -KILL $q 2>/dev/null; wait $q 2>/dev/null
grep -aq '^ORA' "$W/log" || { echo "la VM non e' arrivata al punto"; tail -5 "$W/log"; exit 1; }
out=$("$HFS/fsck.hyperfs" "$W/t.img" 2>&1); rc=$?
echo "$out" | tail -4
[ $rc = 0 ] && echo ">>> PROVA TRONCAMENTO SUPERATA" || { echo ">>> PROVA TRONCAMENTO FALLITA"; exit 1; }

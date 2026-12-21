#!/bin/bash
# F7: hyperfsd archivia e ripristina davvero (foglia PACKED), in VM su file immagine.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-daemon-pack-test.sh <cartella-di-lavoro>}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
"$HFS/mkfs.hyperfs" ${MKFSARGS:-} -L dpack -s 128 "$W/d.img" >/dev/null
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"
cp "$HFS/hyperfs-ctltest" "$HFS/hyperfs-ctl" "$HFS/hyperfsd" "$W/initrd/"
for b in "$BB" "$HFS/hyperfsd" "$HFS/hyperfs-ctl"; do for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")"; cp -L "$l" "$W/initrd$l"; mkdir -p "$W/initrd/lib64"; cp -L "$l" "$W/initrd/lib64/"; done; done
install -m755 "$HERE/guest-daemon-pack-init.sh" "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 400 qemu-system-x86_64 $KVMOPT -smp 2 -m 512M -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=5 rdinit=/init" -drive file="$W/d.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tr -d '\r' > "$W/vm.log" || true
grep -aE '^(D\||FALLITO|PACKED|demone|scrittura|letture|m0 ripristinato|HYPERFS|generazione|telemetria|supporto)|BUG:|WARNING:|KASAN|ABORT|CHECKSUM' "$W/vm.log" | cut -c1-200 | grep -vE '^D\|.*(SIMULA|^D\| *$)' | tail -45
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA (VM)"; exit 1; }
L=$(grep -a '^D|' "$W/vm.log")
ok() { echo "$L" | grep -qE "$1" || { echo ">>> MANCA nel log del demone: $1"; exit 1; }; }
no() { echo "$L" | grep -qE "$1" && { echo ">>> NON DOVEVA comparire: $1"; exit 1; } || true; }
ok 'parametri: inattivita.=3 periodi da 1 s, memoria demone max=200 MiB'
ok "affinita' NUMA: nodo 0"
ok 'ARCHIVIATO /mnt/Maildir/cur/m[0-9]'
ok 'RIPRISTINATO /mnt/Maildir/cur/m0'
ok '/mnt/Maildir/cur/m1 non e. piu. archiviato'
no 'ARCHIVIATO /mnt/db.sqlite'
ok 'ARCHIVIATO /mnt/prog'
"$HFS/fsck.hyperfs" "$W/d.img" | tail -3
echo ">>> PROVA F7 (DEMONE, ARCHIVIAZIONE REALE) SUPERATA"

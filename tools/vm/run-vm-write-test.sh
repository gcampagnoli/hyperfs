#!/bin/bash
# Prova F3: carico di scrittura nella VM, poi fsck + confronto byte per byte sull'host.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-write-test.sh <cartella-di-lavoro>}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}
KO=${KO:-$TOP/kmod/hyperfs.ko}
HFS=$TOP/user/build
BB=$(command -v busybox)
KVMOPT=${KVMOPT:--enable-kvm -cpu host}
mkdir -p "$W"; rm -rf "$W/src" "$W/exp" "$W/initrd" "$W/out" "$W/vmw.img"
python3 "$TOP/tools/test/genera_prova.py" "$W/src" >/dev/null
printf 'ciao\n' > "$W/src/nuovi/piccolo.txt"
head -c 1048576 /dev/urandom > "$W/pat"
"$HFS/hyperfs-import" ${MKFSARGS:-} -L vmw --slack-mb 48 "$W/src" "$W/vmw.img" >/dev/null
"$HFS/fsck.hyperfs" "$W/vmw.img" | tail -1

# albero atteso: stesse operazioni sull'host
cp -a "$W/src" "$W/exp"
sh "$HERE/workload.sh" "$W/exp" "$W/pat"

mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"
for l in $(ldd "$BB" | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")"; cp -L "$l" "$W/initrd$l"; done
install -m755 "$HERE/guest-write-init.sh" "$W/initrd/init"
cp "$HERE/workload.sh" "$W/initrd/workload.sh"; cp "$W/pat" "$W/initrd/pat"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )

qemu-system-x86_64 $KVMOPT -smp 2 -m ${VM_MEM:-1G} -nographic -no-reboot \
  -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=4 rdinit=/init" \
  -drive file="$W/vmw.img",if=virtio,format=raw \
  -display none -serial mon:stdio 2>&1 | tee "$W/vm.log" | grep -vE '^(===|[0-9a-f]{64} |\./)' | tail -30
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA (VM)"; exit 1; }

echo "== fsck sull'host"
"$HFS/fsck.hyperfs" "$W/vmw.img" | tail -3
echo "== confronto con l'albero atteso"
"$HFS/hyperfs-export" "$W/vmw.img" "$W/out" >/dev/null
diff -r --no-dereference -x fifo "$W/exp" "$W/out" || { echo ">>> CONTENUTO DIVERSO"; exit 1; }
echo "contenuto identico"
( cd "$W/exp" && find . -type l | LC_ALL=C sort | while read -r l; do echo "$l -> $(readlink "$l")"; done ) > "$W/la.txt"
( cd "$W/out" && find . -type l | LC_ALL=C sort | while read -r l; do echo "$l -> $(readlink "$l")"; done ) > "$W/lb.txt"
cmp "$W/la.txt" "$W/lb.txt" || { echo ">>> SYMLINK DIVERSI"; exit 1; }
( cd "$W/exp" && find . -exec stat -c '%n %f %h %s' {} + | LC_ALL=C sort ) > "$W/a.txt"
( cd "$W/out" && find . -exec stat -c '%n %f %h %s' {} + | LC_ALL=C sort ) > "$W/b.txt"
# le dimensioni delle directory dipendono dal file system: si confrontano solo i file
diff <(awk '$2 !~ /^4/' "$W/a.txt") <(awk '$2 !~ /^4/' "$W/b.txt") || { echo ">>> METADATI DIVERSI"; exit 1; }
echo "metadati identici"
"$HFS/fsck.hyperfs" "$W/vmw.img" >/dev/null || { echo ">>> FSCK FALLITO"; exit 1; }
echo ">>> PROVA DI SCRITTURA SUPERATA"

#!/bin/bash
# Crash delle funzioni nuove: la VM viene uccisa in momenti casuali, poi fsck; al riavvio si ricontrolla il contenuto.
# Copre l'atomicita' delle transazioni, non l'ordine delle scritture sul supporto. Uso: ... <cartella> [giri]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-newcrash-test.sh <cartella-di-lavoro> [giri]}; ROUNDS=${2:-20}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=${HFS:-$TOP/user/build}; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/src" "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
gcc -O2 -static -o "$W/initrd/fsops" "$TOP/tools/test/fsops.c"
echo base > "$W/src/base.txt"
"$HFS/hyperfs-import" ${MKFSARGS:-} --slack-mb 160 "$W/src" "$W/v.img" >/dev/null
FSMB=$(( $(stat -c %s "$W/v.img") / 1048576 )); truncate -s $((FSMB + 64))M "$W/v.img"
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"; cp "$HFS/hyperfs-ctl" "$W/initrd/"
for b in "$BB" "$HFS/hyperfs-ctl"; do for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")" "$W/initrd/lib64"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done; done
sed "2i SMALL_MB=$FSMB" "$HERE/guest-newcrash-init.sh" > "$W/initrd/init"; chmod 755 "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
RANDOM=${SEED:-1}
for r in $(seq 1 "$ROUNDS"); do
  qemu-system-x86_64 $KVMOPT -smp 4 -m 1G -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
    -append "console=ttyS0 panic=-1 loglevel=4 rdinit=/init" -drive file="$W/v.img",if=virtio,format=raw,cache=writeback \
    -display none -serial file:"$W/vm-$r.log" -monitor none </dev/null >/dev/null 2>&1 &
  pid=$!
  for i in $(seq 1 300); do grep -aqE 'PRONTO|FALLITO' "$W/vm-$r.log" 2>/dev/null && break; sleep 0.1; done
  sleep $(( RANDOM % 6 )).$(( RANDOM % 10 ))
  kill -9 $pid; wait $pid 2>/dev/null || true
  if ! grep -aq PRONTO "$W/vm-$r.log" || grep -aE 'FALLITO|BUG:|WARNING:|KASAN|ABORT|CHECKSUM|possible ' "$W/vm-$r.log"; then
    echo ">>> PROVA FALLITA (giro $r)"; exit 1; fi
  "$HFS/fsck.hyperfs" "$W/v.img" > "$W/fsck-$r.log" 2>&1 || { tail -8 "$W/fsck-$r.log"; echo ">>> FSCK FALLITO (giro $r)"; exit 1; }
  echo "giro $r: fsck pulito"
done
echo ">>> PROVA CRASH FUNZIONI NUOVE SUPERATA"

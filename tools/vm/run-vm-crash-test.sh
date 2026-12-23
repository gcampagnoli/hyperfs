#!/bin/bash
# Prova di consistenza ai crash: uccide la VM (kill -9) in punti casuali durante un carico di
# scrittura; dopo ogni morte fsck deve essere senza errori e i file "durable" devono esistere
# con il contenuto annunciato. Il volume viene rimontato (recupero orfani) a ogni giro.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-crash-test.sh <cartella-di-lavoro> [giri]}
ROUNDS=${2:-8}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}
KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}
HFS=$TOP/user/build
BB=$(command -v busybox)
mkdir -p "$W"; rm -rf "$W/initrd" "$W/crash.img" "$W/log"; mkdir -p "$W/log"
head -c 1048576 /dev/urandom > "$W/pat"
"$HFS/mkfs.hyperfs" ${MKFSARGS:-} -L crash -s 96 "$W/crash.img" >/dev/null
mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"
for l in $(ldd "$BB" | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")"; cp -L "$l" "$W/initrd$l"; done
install -m755 "$HERE/guest-crash-init.sh" "$W/initrd/init"; cp "$W/pat" "$W/initrd/pat"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
: > "$W/durable.txt"
fail=0
for i in $(seq 1 "$ROUNDS"); do
  T=$((6 + RANDOM % 14))
  timeout -s KILL $T qemu-system-x86_64 $KVMOPT -smp 2 -m 512M -nographic -no-reboot \
    -kernel "$KERNEL" -initrd "$W/initrd.img" -append "console=ttyS0 panic=-1 loglevel=5 rdinit=/init" \
    -drive file="$W/crash.img",if=virtio,format=raw,cache=writeback -display none \
    > "$W/log/$i.log" 2>&1
  grep -q MONTATO "$W/log/$i.log" || { echo "giro $i: la VM non ha montato il volume"; tail -5 "$W/log/$i.log"; fail=1; break; }
  if grep -aE 'BUG:|KASAN|WARNING:|Oops|possible (circular|recursive)|ABORT|inconsistent lock' "$W/log/$i.log"; then echo "giro $i: il kernel ha segnalato problemi"; fail=1; break; fi
  tr -d '\r' < "$W/log/$i.log" | grep -aE '^DURABLE f_[0-9]+ [0-9a-f]{64}$' >> "$W/durable.txt"
  out=$("$HFS/fsck.hyperfs" "$W/crash.img" 2>&1); rc=$?
  nd=$(tr -d '\r' < "$W/log/$i.log" | grep -acE '^DURABLE f_[0-9]+ [0-9a-f]{64}$')
  if [ $rc -ne 0 ]; then echo "giro $i (morta dopo ${T}s, $nd file durevoli): FSCK FALLITO"; echo "$out" | tail -8; fail=1; break; fi
  rm -rf "$W/out"; "$HFS/hyperfs-export" "$W/crash.img" "$W/out" >/dev/null 2>"$W/export.err" || { echo "giro $i: export fallito"; cat "$W/export.err"; fail=1; break; }
  [ "$(wc -l < "$W/durable.txt")" -gt 0 ] || { echo "giro $i: nessun file durevole registrato (verifica vuota)"; fail=1; break; }
  miss=0
  while read -r _ name sha; do
    got=$(sha256sum < "$W/out/durable/$name" 2>/dev/null | cut -d' ' -f1)
    [ -n "$got" ] && [ "$got" = "$sha" ] || { echo "giro $i: $name perso o diverso"; miss=1; }
  done < <(awk '{last[$2]=$0} END {for (n in last) print last[n]}' "$W/durable.txt")
  [ $miss = 0 ] || { fail=1; break; }
  echo "giro $i: morta dopo ${T}s, $nd file durevoli nuovi, $(wc -l < "$W/durable.txt") totali, fsck $(echo "$out" | tail -1)"
done
[ $fail = 0 ] && echo ">>> PROVA DI CRASH SUPERATA ($ROUNDS giri)" || { echo ">>> PROVA DI CRASH FALLITA"; exit 1; }

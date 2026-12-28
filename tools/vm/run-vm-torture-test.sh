#!/bin/bash
# Stress con modello esterno (R-F31).
#   run-vm-torture-test.sh crash  <cartella>    crash con riordino + confronto, fsck, export, recupero nel kernel
#   run-vm-torture-test.sh durata <cartella>    prova di durata (SECONDS_RUN, predefinito 72 ore)
# Variabili: SEED EPOCHS OPS FILL(%) DAEMON(0|1) VOL_MB SAMPLES KEEP SECONDS_RUN EVERY MEM KERNEL KO MKFSARGS
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$(cd "$HERE/../.." && pwd)
MODE=${1:?uso: run-vm-torture-test.sh crash|durata <cartella>}; W=${2:?manca la cartella di lavoro}
case $MODE in crash|durata) ;; *) echo "uso: run-vm-torture-test.sh crash|durata <cartella>" >&2; exit 2;; esac   # prima del rm -rf di $W
SEED=${SEED:-1}; EPOCHS=${EPOCHS:-30}; OPS=${OPS:-60}; FILL=${FILL:-0}; DAEMON=${DAEMON:-0}
SAMPLES=${SAMPLES:-60}; KEEP=${KEEP:-6}; SECONDS_RUN=${SECONDS_RUN:-259200}; EVERY=${EVERY:-200}
KVER=${KVER:-$(uname -r)}; KERNEL=${KERNEL:-/boot/vmlinuz-$KVER}; KO=${KO:-$TOP/kmod/hyperfs.ko}
DMLW=${DMLW:-/lib/modules/$KVER/kernel/drivers/md/dm-log-writes.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox)
if [ "$MODE" = durata ]; then VOL_MB=${VOL_MB:-256}; else VOL_MB=${VOL_MB:-96}; fi
rm -rf "$W"; mkdir -p "$W"
{ echo "data=$(date -Is)"; echo "commit=$(git -C "$TOP" rev-parse --short HEAD)$(git -C "$TOP" diff --quiet -- user kmod include tools || echo +modifiche)"
  echo "host=$(uname -srm)"; echo "kernel=$KERNEL"; echo "modulo=$(sha256sum < "$KO" | cut -c1-16)"; echo "qemu=$(qemu-system-x86_64 --version | head -1)"
  echo "modo=$MODE seed=$SEED epoche=$EPOCHS operazioni=$OPS riempimento=$FILL demone=$DAEMON volume=${VOL_MB}MiB mkfs=${MKFSARGS:-}"
  echo "campioni=$SAMPLES conservate=$KEEP secondi=$SECONDS_RUN ciclo_ogni=$EVERY"; } > "$W/meta.txt"

initrd() { # $1 = modo del guest
  rm -rf "$W/initrd"; mkdir -p "$W/initrd"/{bin,sbin,usr/bin,proc,sys,dev,tmp,mnt}
  cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"
  cp "$HFS/hfs-torture" "$HFS/hyperfs-ctl" "$HFS/hyperfsd" "$W/initrd/"; cp -L "$HFS/fsck.hyperfs" "$W/initrd/fsck.hyperfs"
  local extra=()
  if [ "$1" = crash ]; then cp "$DMLW" "$W/initrd/dm-log-writes.ko"; cp "$(command -v dmsetup)" "$W/initrd/sbin/dmsetup"; extra=("$(command -v dmsetup)"); fi
  for b in "$BB" "$HFS/hfs-torture" "$HFS/hyperfsd" "$HFS/hyperfs-ctl" "$HFS/fsck.hyperfs" "${extra[@]}"; do
    for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")" "$W/initrd/lib64"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done; done
  printf 'MODO=%s SEED=%s EPOCHS=%s SECONDS_RUN=%s FILL=%s OPS=%s DAEMON=%s EVERY=%s\n' "$1" "$SEED" "$EPOCHS" "$SECONDS_RUN" "$FILL" "$OPS" "$DAEMON" "$EVERY" > "$W/initrd/conf"
  install -m755 "$HERE/guest-torture-init.sh" "$W/initrd/init"
  for f in "$W"/keep*.state; do [ -e "$f" ] && cp "$f" "$W/initrd/"; done
  ( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
}
vm() { # $1 = tempo massimo, $2 = registro, il resto = dischi
  local t=$1 log=$2; shift 2
  local drives=(); for d in "$@"; do drives+=(-drive "file=$d,if=virtio,format=raw"); done
  timeout "$t" qemu-system-x86_64 $KVMOPT -smp 2 -m ${MEM:-1G} -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
    -append "console=ttyS0 panic=-1 loglevel=4 rdinit=/init" "${drives[@]}" -display none -serial mon:stdio < /dev/null 2>&1 | stdbuf -oL tr -d '\r' > "$log" || true
}
"$HFS/mkfs.hyperfs" ${MKFSARGS:-} -L torture -s $VOL_MB "$W/vol.img" >/dev/null

if [ "$MODE" = durata ]; then
  initrd durata
  vm $((SECONDS_RUN + 3600)) "$W/vm.log" "$W/vol.img"
  grep -aE '^(TORTURE|CICLO|AVANZAMENTO|FALLITO|HYPERFS)|BUG:|KASAN' "$W/vm.log" | tail -20
  grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA DI DURATA FALLITA"; exit 1; }
  "$HFS/fsck.hyperfs" "$W/vol.img" | tail -3
  echo ">>> PROVA DI DURATA SUPERATA"
  exit 0
fi

cp "$W/vol.img" "$W/base.img"; truncate -s 4G "$W/log.img"
initrd crash
vm 1800 "$W/vm.log" "$W/vol.img" "$W/log.img"
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { grep -aE 'FALLITO|BUG:|TORTURE' "$W/vm.log" | tail -10; echo ">>> PROVA FALLITA (VM di scrittura)"; exit 1; }
grep -aE '^(TORTURE|DEMONE)' "$W/vm.log" | sed 's/^/  /'
python3 "$TOP/tools/test/torture_replay.py" "$W/base.img" "$W/log.img" "$W/vm.log" --work "$W" --hfs "$HFS" --samples "$SAMPLES" --seed "$SEED" --keep "$KEEP" > "$W/replay.log" 2>&1 \
  || { grep -v ': ok$' "$W/replay.log" | tail -12; echo ">>> PROVA FALLITA (crash)"; exit 1; }
tail -1 "$W/replay.log"
imgs=(); for i in $(seq 1 "$KEEP"); do [ -e "$W/keep$i.img" ] && imgs+=("$W/keep$i.img"); done
initrd recover
vm 600 "$W/recover.log" "${imgs[@]}"
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/recover.log" || { grep -aE 'FALLITO|VERIFICATO|BUG:' "$W/recover.log" | tail -10; echo ">>> PROVA FALLITA (recupero nel kernel)"; exit 1; }
for i in "${imgs[@]}"; do "$HFS/fsck.hyperfs" "$i" > "$W/fsck.log" 2>&1 || { tail -5 "$W/fsck.log"; echo ">>> FSCK FALLITO dopo il recupero: $i"; exit 1; }; done
echo "  recuperate nel kernel e ricontrollate con fsck: ${#imgs[@]} immagini"
rm -f "$W/log.img" "$W/s.img" "$W"/keep*.img
echo ">>> PROVA R-F31 (CRASH CON MODELLO ESTERNO) SUPERATA"

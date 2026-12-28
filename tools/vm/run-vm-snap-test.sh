#!/bin/bash
# Snapshot.
# Uso: run-vm-dict-test.sh <cartella-di-lavoro> <cartella-corpus>
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso}; CORPUS=${2:?uso}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox)
[ -d "$CORPUS/u01" ] && [ -d "$CORPUS/u07" ] || { echo ">>> corpus non adatto: serve la cartella rappresentativo/ di tools/f6/gen_corpus.py (caselle u01..u07)" >&2; exit 2; }
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
"$HFS/hyperfs-import" ${MKFSARGS:-} --slack-mb ${SLACK_MB:-200} "$CORPUS" "$W/c.img" | tail -1
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"; cp "$HFS/hyperfs-ctl" "$HFS/hyperfs-dictstat" "$W/initrd/"
for b in "$BB" "$HFS/hyperfs-ctl" "$HFS/hyperfs-dictstat"; do for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")" "$W/initrd/lib64"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done; done
install -m755 "$HERE/guest-snap-init.sh" "$W/initrd/init"; sed -i "s|\${MODARGS}|${MODARGS:-}|" "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 1800 qemu-system-x86_64 $KVMOPT -smp 4 -m ${VM_MEM:-1G} -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=5 rdinit=/init" -drive file="$W/c.img",if=virtio,format=raw,discard=unmap,cache=none -display none \
  -serial mon:stdio 2>&1 | tr -d '\r' > "$W/vm.log" || true
grep -aE '^(FILE|STAT|PASSO|INFO|CONTENUTO|FALLITO|HYPERFS)|BUG:|WARNING:|KASAN|ABORT|CHECKSUM' "$W/vm.log"
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA (VM)"; exit 1; }
"$HFS/fsck.hyperfs" "$W/c.img" | tail -4
"$HFS/hyperfs-dump" "$W/c.img" | grep -a snapshot
echo "--- rollback offline allo snapshot s2 (su una copia)"
cp "$W/c.img" "$W/r.img"
rm -rf "$W/exp-snap" "$W/exp-roll"
"$HFS/hyperfs-export" --snapshot s2 "$W/c.img" "$W/exp-snap" | tail -1
"$HFS/hyperfs" rollback "$W/r.img" s2
"$HFS/fsck.hyperfs" "$W/r.img" | tail -3
"$HFS/hyperfs-export" "$W/r.img" "$W/exp-roll" | tail -1
diff -r "$W/exp-snap" "$W/exp-roll" && echo "ROLLBACK: contenuto identico allo snapshot"
echo ">>> PROVA SNAPSHOT SUPERATA"

#!/bin/bash
# Foglia PACKED con codec base64. Uso: run-vm-b64-test.sh <cartella-di-lavoro>
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=${HFS:-$TOP/user/build}; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
python3 -I "$HERE/make-b64-corpus.py" "$W/corpus"
"$HFS/hyperfs-import" --slack-mb 200 "$W/corpus" "$W/c.img" | tail -1
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"; cp "$HFS/hyperfs-ctl" "$HFS/hyperfs-b64reject" "$HFS/hyperfsd" "$W/initrd/"
for b in "$BB" "$HFS/hyperfs-ctl" "$HFS/hyperfs-b64reject" "$HFS/hyperfsd"; do for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")" "$W/initrd/lib64"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done; done
install -m755 "$HERE/guest-b64-init.sh" "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 1800 qemu-system-x86_64 $KVMOPT -smp 4 -m ${VM_MEM:-2G} -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=5 rdinit=/init" -drive file="$W/c.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tr -d '\r' > "$W/vm.log" || true
grep -aE '^(STAT|INFO|IDENTICO|CAMPATE|rifiutato|gruppo|FALLITO|HYPERFS)|BUG:|WARNING:|KASAN|ABORT|CHECKSUM' "$W/vm.log"
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA (VM)"; tail -15 "$W/vm.log"; exit 1; }
"$HFS/fsck.hyperfs" "$W/c.img" | tail -3
"$HFS/fsck.hyperfs" "$W/c.img" | grep -q '0 errori' || { echo ">>> fsck con errori"; exit 1; }
rm -rf "$W/export"; "$HFS/hyperfs-export" "$W/c.img" "$W/export" >/dev/null
python3 -I - "$W" <<'P'
import filecmp, os, sys
w = sys.argv[1]; n = 0
for f in os.listdir(w + "/export/mail"):
    if f.startswith(("m06", "m07", "m08", "copia")) or f == "grande":
        continue
    assert filecmp.cmp(f"{w}/export/mail/{f}", f"{w}/corpus/mail/{f}", shallow=False), f
    n += 1
print("export identico all'originale per", n, "file non modificati")
P
echo ">>> PROVA BASE64 SUPERATA"

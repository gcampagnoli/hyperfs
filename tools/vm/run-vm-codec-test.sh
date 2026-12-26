#!/bin/bash
# Codec caricabili come moduli. Uso: run-vm-codec-test.sh <cartella-di-lavoro>
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-reflink-test.sh <cartella-di-lavoro>}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=${HFS:-$TOP/user/build}; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/src" "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
gcc -O2 -static -o "$W/initrd/fsops" "$TOP/tools/test/fsops.c"
echo base > "$W/src/base.txt"
"$HFS/hyperfs-import" ${MKFSARGS:-} --slack-mb 160 "$W/src" "$W/v.img" >/dev/null
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"; cp "$HFS/hyperfs-ctl" "$W/initrd/"
for b in "$BB" "$HFS/hyperfs-ctl"; do for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")" "$W/initrd/lib64"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done; done
cp "$(dirname "$KO")/hyperfs_codec_hex.ko" "$W/initrd/"
# albero dei moduli come in un sistema installato: l'alias del codec lo scrive depmod da MODULE_ALIAS
KVER=$(modinfo -F vermagic "$KO" | cut -d' ' -f1); mkdir -p "$W/initrd/lib/modules/$KVER"
cp "$KO" "$(dirname "$KO")/hyperfs_codec_hex.ko" "$W/initrd/lib/modules/$KVER/"
touch "$W/initrd/lib/modules/$KVER/modules.order" "$W/initrd/lib/modules/$KVER/modules.builtin"
depmod -b "$W/initrd" "$KVER"
# il modprobe di un sistema vero (kmod): quello ridotto di busybox non legge gli alias
MP=$(readlink -f "$(command -v modprobe || echo /sbin/modprobe)"); cp "$MP" "$W/initrd/sbin/modprobe"
for l in $(ldd "$MP" | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")" "$W/initrd/lib64"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done
mkdir -p "$W/initrd/files"
python3 -I - "$W/initrd/files" <<'PY'
import random, sys
d = sys.argv[1]; r = random.Random(1)
b = r.randbytes(300000); h = b.hex()
open(d + '/originale.bin', 'wb').write(b)
open(d + '/lf.hex', 'w').write(''.join(h[i:i+64] + '\n' for i in range(0, len(h), 64)))
open(d + '/crlf.hex', 'wb').write(''.join(h[i:i+76] + '\r\n' for i in range(0, len(h), 76)).encode())
import base64
open(d + '/misto.txt', 'wb').write(b'testo prima\n' + base64.encodebytes(r.randbytes(90000)) + b'\nin mezzo\n' +
    ''.join(h[i:i+60] + '\n' for i in range(0, 100000, 60)).encode() + b'coda senza fine riga')
PY
cp "$HERE/guest-codec-init.sh" "$W/initrd/init"; chmod 755 "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 1200 qemu-system-x86_64 $KVMOPT -smp 4 -m ${VM_MEM:-2G} -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=4 rdinit=/init" -drive file="$W/v.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tr -d '\r' > "$W/vm.log" || true
grep -aE '^(==|INFO|alias|modprobe|hyperfs-ctl|IDENTICI|FALLITO|HYPERFS)|BUG:|WARNING:|KASAN|ABORT|CHECKSUM|possible ' "$W/vm.log" || true
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA (VM)"; exit 1; }
echo "== fsck sull'host"
"$HFS/fsck.hyperfs" "$W/v.img" | tail -3
"$HFS/fsck.hyperfs" "$W/v.img" >/dev/null || { echo ">>> FSCK FALLITO"; exit 1; }
echo "== confronto byte per byte sull'immagine esportata"
"$HFS/hyperfs-export" "$W/v.img" "$W/out" >/dev/null
diff -r "$W/out/ref" "$W/out/c" || { echo ">>> CONTENUTO DIVERSO"; exit 1; }
echo ">>> PROVA CODEC SUPERATA"

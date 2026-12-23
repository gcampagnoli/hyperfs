#!/bin/bash
# F21: dedup gerarchica ricorsiva (sequenze condivise annidate). Tutto in VM su file immagine, con fsck e confronto dell'host.
# Uso: run-vm-seq-test.sh <cartella-di-lavoro>
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-seq-test.sh <cartella-di-lavoro>}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt,orig} "$W/src"
python3 - "$W/src" <<'PY'
import os, random, sys
d = sys.argv[1]; R = random.Random(11)
words = ["alfa","beta","gamma","delta","omega","sigma","kappa","lambda","teta","rho","zeta","csi","pi","mu","nu","eta"]
def text(n): return " ".join(R.choice(words) + str(R.randrange(100000)) for _ in range(n)).encode()
base = text(760000)[:5_200_000]          # compressibile e con ~600 chunk da 8 KiB di media
for n in ("B1","B2","B3","B4","B5"): open(os.path.join(d, n), "wb").write(base)
open(os.path.join(d, "U1"), "wb").write(text(60000))
PY
cp "$W/src/B1" "$W/initrd/orig/B1"
"$HFS/hyperfs-import" ${MKFSARGS:-} --slack-mb 64 "$W/src" "$W/s.img" | tail -1
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"; cp "$HFS/hyperfs-ctl" "$W/initrd/"
for b in "$BB" "$HFS/hyperfs-ctl"; do for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")" "$W/initrd/lib64"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done; done
install -m755 "$HERE/guest-seq-init.sh" "$W/initrd/init"; sed -i "s|\${MODARGS}|${MODARGS:-}|" "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 900 qemu-system-x86_64 $KVMOPT -smp 2 -m 512M -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=5 rdinit=/init" -drive file="$W/s.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tr -d '\r' > "$W/vm.log" || true
grep -aE '^(INFO|PASSO|CONTENUTO|FALLITO|rifiutato|HYPERFS)|BUG:|WARNING:|KASAN|ABORT|CHECKSUM|circular' "$W/vm.log"
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA (VM)"; exit 1; }
echo "== fsck dell'host (sequenze, conteggi, profondita', BLAKE3 dei chunk)"
"$HFS/fsck.hyperfs" "$W/s.img" | tail -5
"$HFS/hyperfs-dump" --items "$W/s.img" | grep -a " SEQ " | head -4
echo "== lettura dell'host: i file con sequenze si esportano identici"
rm -rf "$W/exp"; "$HFS/hyperfs-export" "$W/s.img" "$W/exp" | tail -1
cmp "$W/exp/B6" "$W/src/B1" && cmp "$W/exp/B7" "$W/src/B1" && echo "ESPORTAZIONE IDENTICA (B6 e B7 con sequenze)"
echo ">>> PROVA F21 (DEDUP GERARCHICA) SUPERATA"

#!/bin/bash
# Misure di base PLAIN e PACKED (R-F31). uso: run-vm-baseline-test.sh <cartella-di-lavoro> <corpus di file piccoli>
# Il volume e' un file immagine sul disco dell'host aperto senza cache (cache=none): le letture a freddo arrivano al disco.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$(cd "$HERE/../.." && pwd)
W=${1:?uso: run-vm-baseline-test.sh <cartella> <corpus>}; CORPUS=${2:?manca il corpus}
KVER=${KVER:-$(uname -r)}; KERNEL=${KERNEL:-/boot/vmlinuz-$KVER}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox)
BIG_MB=${BIG_MB:-256}; RAND_MB=${RAND_MB:-16}
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt} "$W/data/small" "$W/data/big" "$W/data/rand"
cp -a "$CORPUS/." "$W/data/small/"
python3 - "$W/data" "$BIG_MB" "$RAND_MB" <<'PY'
import base64, os, random, sys
d, big, rnd = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
r = random.Random(31)          # contenuto ripetibile: testo comprimibile (~75%) senza blocchi duplicati
for name, mb in (('big/grande', big), ('rand/r', rnd)):
    with open(os.path.join(d, name), 'wb') as f:
        for _ in range(mb):
            f.write(base64.b64encode(r.randbytes(786432))[:1048576])
PY
bytes() { find "$1" -type f -printf '%s\n' | awk '{s+=$1} END {print s}'; }
bytes "$W/data" > "$W/initrd/bytes_total"; bytes "$W/data/small" > "$W/initrd/bytes_small"
bytes "$W/data/big" > "$W/initrd/bytes_big"; bytes "$W/data/rand" > "$W/initrd/bytes_rand"
tar -C "$W/data" -cf "$W/corpus.tar" small big rand
"$HFS/mkfs.hyperfs" ${MKFSARGS:-} -L base -s ${VOL_MB:-2048} "$W/vol.img" >/dev/null
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"; cp "$HFS/hyperfs-ctl" "$W/initrd/"
for b in "$BB" "$HFS/hyperfs-ctl"; do for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")" "$W/initrd/lib64"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done; done
install -m755 "$HERE/guest-baseline-init.sh" "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
sync
timeout 1800 qemu-system-x86_64 $KVMOPT -smp 4 -m 1G -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=4 rdinit=/init" -drive file="$W/vol.img",if=virtio,format=raw,cache=none \
  -drive file="$W/corpus.tar",if=virtio,format=raw -display none -serial mon:stdio < /dev/null 2>&1 | tr -d '\r' > "$W/vm.log" || true
{ echo "data=$(date -Is) commit=$(git -C "$TOP" rev-parse --short HEAD) kernel=$KVER disco_rotante=$(cat /sys/block/sda/queue/rotational 2>/dev/null)"
  echo "file_piccoli=$(find "$W/data/small" -type f | wc -l) byte_piccoli=$(cat "$W/initrd/bytes_small") grande_MB=$BIG_MB casuale_MB=$RAND_MB vm=4cpu,1G"
  grep -aoE '(MISURA|SPAZIO|INFO) .*' "$W/vm.log"; } > "$W/misure.txt"
cat "$W/misure.txt"
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { grep -aE 'FALLITO|BUG:' "$W/vm.log" | tail -5; echo ">>> MISURE FALLITE"; exit 1; }
"$HFS/fsck.hyperfs" "$W/vol.img" | tail -2
rm -rf "$W/data" "$W/corpus.tar" "$W/vol.img"
echo ">>> MISURE DI BASE COMPLETATE"

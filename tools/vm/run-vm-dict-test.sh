#!/bin/bash
# F8: dizionari persistiti (addestramento, uso in archiviazione, ricompressione, eliminazione), hyperfs-dictstat.
# Uso: run-vm-dict-test.sh <cartella-di-lavoro> <cartella-corpus>
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso}; CORPUS=${2:?uso}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
"$HFS/hyperfs-import" ${MKFSARGS:-} --slack-mb ${SLACK_MB:-200} "$CORPUS" "$W/c.img" | tail -1
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"; cp "$HFS/hyperfs-ctl" "$HFS/hyperfs-dictstat" "$W/initrd/"
for b in "$BB" "$HFS/hyperfs-ctl" "$HFS/hyperfs-dictstat"; do for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")" "$W/initrd/lib64"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done; done
install -m755 "$HERE/guest-dict-init.sh" "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 1800 qemu-system-x86_64 $KVMOPT -smp 2 -m ${VM_MEM:-1G} -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=5 rdinit=/init" -drive file="$W/c.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tr -d '\r' > "$W/vm.log" || true
grep -aE '^(FILE|DIZ|STAT|PASSO|INFO|CONTENUTO|FALLITO|HYPERFS)|BUG:|WARNING:|KASAN|ABORT|CHECKSUM' "$W/vm.log"
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA (VM)"; exit 1; }
"$HFS/fsck.hyperfs" "$W/c.img" | tail -3
echo "--- hyperfs-dictstat sull'immagine (sola lettura, offline)"
"$HFS/hyperfs-dictstat" "$W/c.img" --suggest | tee "$W/dictstat.txt"
"$HFS/hyperfs-dictstat" "$W/c.img" --json > "$W/dictstat.json"; python3 -c "import json,sys; d=json.load(open('$W/dictstat.json')); print('JSON ok, dizionari:', len(d['dicts']))"
echo "--- byte alterato nel dizionario: fsck e dictstat devono accorgersene"
python3 - "$W/c.img" "$HFS/hyperfs-dump" <<'PY'
import sys,subprocess,re
img=sys.argv[1]
out=subprocess.run([sys.argv[2],"--items",img],capture_output=True,text=True).stdout
m=re.search(r"DICT size=\d+ refs=\d+ zdict=\d+ blocchi=\d+\+(\d+)",out)
assert m, "dizionario non trovato"
blk=int(m.group(1))
with open(img,"r+b") as f:
    f.seek(blk*4096+100); b=f.read(1); f.seek(blk*4096+100); f.write(bytes([b[0]^0xff]))
print("alterato il blocco",blk)
PY
if "$HFS/fsck.hyperfs" "$W/c.img" >/tmp/fsck_bad.txt 2>&1; then echo "ERRORE: fsck non ha visto il dizionario alterato"; exit 1; else grep -m2 -i "dizionario" /tmp/fsck_bad.txt; echo "fsck: errore rilevato come previsto"; fi

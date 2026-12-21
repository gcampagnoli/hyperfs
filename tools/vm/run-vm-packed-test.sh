#!/bin/bash
# F7: foglia PACKED (archiviazione, lettura, ripristino, deduplicazione verificata, chunk corrotto). Tutto in VM su file immagine.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-packed-test.sh <cartella-di-lavoro>}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox); VM_MEM=${VM_MEM:-512M}
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt} "$W/src"
python3 - "$W/src" <<'PY'
import os, random, sys
d = sys.argv[1]; R = random.Random(7)
def words(n): return " ".join(R.choice(["alfa","beta","gamma","delta","omega","sigma","kappa","lambda","teta","rho"]) + str(R.randrange(1000)) for _ in range(n)) + "\n"
att1 = ("".join(words(12) for _ in range(900))).encode()          # ~ 100 KB testo ripetuto-ish
att2 = os.urandom(60000)
def mail(i, parts):
    body = (f"From: u{i}@example.org\nSubject: prova {i}\n\n").encode()
    for p in parts: body += p
    return body
files = {
 "m1": mail(1, [words(400).encode(), att1, words(200).encode()]),
 "m2": mail(2, [words(300).encode(), att1, att2]),
 "m3": mail(3, [att2, words(900).encode(), att1]),
 "m4": mail(4, [words(2000).encode()]),
 "m5": mail(5, [att1 * 2, words(100).encode()]),
 "rnd": os.urandom(300000),
 "one4k": (words(1000).encode() * 2)[:4096],
 "big": (words(30).encode() * 60000)[:3_000_000],
 "tiny": b"piccolo\n",
 "x1": words(9000).encode()[:40000],
 "x2": words(9000).encode()[:40000],
}
t = words(20000).encode()[:200000]
files["twin1"] = t; files["twin2"] = t
assert len(files["x1"]) == len(files["x2"]) and files["x1"] != files["x2"]
for n, b in files.items(): open(os.path.join(d, n), "wb").write(b)
PY
"$HFS/hyperfs-import" ${MKFSARGS:-} --slack-mb 64 "$W/src" "$W/p.img" >/dev/null
gcc -O2 -static -o "$W/packtest" "$TOP/tools/test/packtest.c"
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"; cp "$W/packtest" "$W/initrd/"
for b in "$BB" "$HFS/hyperfs-ctl"; do for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")"; cp -L "$l" "$W/initrd$l"; mkdir -p "$W/initrd/lib64"; cp -L "$l" "$W/initrd/lib64/"; done; done
cp "$HFS/hyperfs-ctl" "$W/initrd/"
run_vm() {  # $1 = fase
  { echo "#!/bin/busybox sh"; echo "PHASE=$1"; tail -n +2 "$HERE/guest-packed-init.sh"; } > "$W/initrd/init"; chmod +x "$W/initrd/init"
  ( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
  timeout 600 qemu-system-x86_64 $KVMOPT -smp 2 -m "$VM_MEM" -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
    -append "console=ttyS0 panic=-1 loglevel=5 rdinit=/init" -drive file="$W/p.img",if=virtio,format=raw -display none \
    -serial mon:stdio 2>&1 | tr -d '\r' | tee "$W/vm_$1.log" | grep -aE '^(==|  |archiviati|FALLITO|file illeggibili|rifiutato|HYPERFS|PACKED|lettura)|BUG:|WARNING:|KASAN|possible recursive|ABORT|CHECKSUM'
  grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm_$1.log" || { echo ">>> FASE $1 FALLITA (VM)"; exit 1; }
}
run_vm main
echo "== fsck dell'host (verifica chunk, segmenti, riferimenti, BLAKE3)"
"$HFS/fsck.hyperfs" "$W/p.img" | tail -3
"$HFS/hyperfs-dump" --items "$W/p.img" | grep -E "SEGMENT" | head -3 || true
echo "== danno a un segmento (un byte dentro un chunk)"
python3 - "$W/p.img" "$HFS" <<'PY'
import subprocess, sys, re
img, hfs = sys.argv[1], sys.argv[2]
out = subprocess.run([hfs + "/hyperfs-dump", "--items", img], capture_output=True, text=True).stdout
segs = [int(m.group(1)) for m in re.finditer(r"\(\d+, 8, (\d+)\)", out)]
s = segs[0]
with open(img, "r+b") as f:
    f.seek(s * 4096 + 100); b = f.read(1); f.seek(s * 4096 + 100); f.write(bytes([b[0] ^ 0xFF]))
print("byte alterato nel segmento", s)
PY
if "$HFS/fsck.hyperfs" "$W/p.img" >/dev/null 2>&1; then echo ">>> fsck NON ha visto il chunk corrotto"; exit 1; else echo "fsck: errore rilevato come previsto"; fi
run_vm corrupt
echo ">>> PROVA F7 (FOGLIA PACKED) SUPERATA"

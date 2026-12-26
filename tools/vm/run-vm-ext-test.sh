#!/bin/bash
# ACL, fallocate, O_DIRECT, handle per NFS, ridimensionamento. Uso: run-vm-ext-test.sh <cartella-di-lavoro>
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-ext-test.sh <cartella-di-lavoro>}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=${HFS:-$TOP/user/build}; BB=$(command -v busybox)
OPS=${OPS:-3000}
rm -rf "$W"; mkdir -p "$W/src" "$W/exp" "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
gcc -O2 -static -o "$W/initrd/fsops" "$TOP/tools/test/fsops.c"
echo base > "$W/src/base.txt"
"$HFS/hyperfs-import" ${MKFSARGS:-} --slack-mb 160 "$W/src" "$W/v.img" >/dev/null
# il dispositivo e' piu' grande del volume: serve al ridimensionamento
FSMB=$(( $(stat -c %s "$W/v.img") / 1048576 )); truncate -s $((FSMB + 192))M "$W/v.img"
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"; cp "$HFS/hyperfs-ctl" "$W/initrd/"
for b in setfacl getfacl; do cp "$(command -v $b)" "$W/initrd/bin/$b"; done
for b in "$BB" "$HFS/hyperfs-ctl" "$(command -v setfacl)" "$(command -v getfacl)"; do for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")" "$W/initrd/lib64"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done; done
sed "2i OPS=$OPS; SHRINK_MB=$FSMB" "$HERE/guest-ext-init.sh" > "$W/initrd/init"; chmod 755 "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 1500 qemu-system-x86_64 $KVMOPT -smp 4 -m ${VM_MEM:-1G} -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=4 rdinit=/init" -drive file="$W/v.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tr -d '\r' > "$W/vm.log" || true
grep -aE '^(==|FSOPS|HANDLE|FALLITO|blocchi|generazione|HYPERFS)|BUG:|WARNING:|KASAN|ABORT|CHECKSUM|possible ' "$W/vm.log" || true
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA (VM)"; exit 1; }
echo "== fsck sull'host"
"$HFS/fsck.hyperfs" "$W/v.img" | tail -3
"$HFS/fsck.hyperfs" "$W/v.img" >/dev/null || { echo ">>> FSCK FALLITO"; exit 1; }
echo "== confronto con lo stesso carico eseguito sull'host"
for s in 1 2 3; do mkdir -p "$W/exp/r$s"; "$W/initrd/fsops" run "$W/exp/r$s" $s $OPS; done
"$HFS/hyperfs-export" "$W/v.img" "$W/out" >/dev/null
for s in 1 2 3; do diff -r "$W/exp/r$s" "$W/out/r$s" || { echo ">>> CONTENUTO DIVERSO (r$s)"; exit 1; }; done
echo "contenuto identico"
getfacl -n "$W/out/acl/d/g" 2>/dev/null | grep -q 'user:1001:' || { echo ">>> ACL PERSA NELL'EXPORT"; exit 1; }
echo ">>> PROVA FUNZIONI SUPERATA"

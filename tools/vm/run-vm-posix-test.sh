#!/bin/bash
# fsx + xattr + confronto differenziale con tmpfs (sostituti di fsx/fsstress/attr).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-posix-test.sh <cartella-di-lavoro>}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt,ref}
gcc -O2 -static -o "$W/hfstest" "$TOP/tools/test/hfstest.c"
"$HFS/mkfs.hyperfs" ${MKFSARGS:-} -L posix -s ${IMG_MB:-160} "$W/p.img" >/dev/null
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"; cp "$W/hfstest" "$W/initrd/hfstest"
for l in $(ldd "$BB" | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")"; cp -L "$l" "$W/initrd$l"; done
sed "s/\${FSX_OPS:-20000}/${FSX_OPS:-20000}/; s/\${DIFF_OPS:-8000}/${DIFF_OPS:-8000}/" "$HERE/guest-posix-init.sh" > "$W/initrd/init"; chmod +x "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
qemu-system-x86_64 $KVMOPT -smp 2 -m ${VM_MEM:-1G} -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=5 rdinit=/init" -drive file="$W/p.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tee "$W/vm.log" | grep -aE '^(==|FSX_OK|DIFF_OK|XATTR_OK|FALLITO|DIVERGENZA|HYPERFS)|BUG:|WARNING:|KASAN|possible|ABORT|CHECKSUM|ultime|^  [0-9]+ '
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA (VM)"; exit 1; }
"$HFS/fsck.hyperfs" "$W/p.img" | tail -2 || { echo ">>> FSCK FALLITO"; exit 1; }
echo ">>> PROVA POSIX SUPERATA"

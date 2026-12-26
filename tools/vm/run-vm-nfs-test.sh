#!/bin/bash
# Esportazione NFSv4.2. Serve un kernel con CONFIG_NFSD e, sull'host, nfs-utils. Uso: run-vm-nfs-test.sh <cartella>
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-nfs-test.sh <cartella-di-lavoro>}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=${HFS:-$TOP/user/build}; BB=$(command -v busybox)
OPS=${OPS:-1500}
NFSBIN="$(command -v rpc.nfsd || echo /usr/sbin/rpc.nfsd) $(command -v rpc.mountd || echo /usr/sbin/rpc.mountd) $(command -v exportfs || echo /usr/sbin/exportfs)"
rm -rf "$W"; mkdir -p "$W/src" "$W/exp" "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
gcc -O2 -static -o "$W/initrd/fsops" "$TOP/tools/test/fsops.c"
echo base > "$W/src/base.txt"
"$HFS/hyperfs-import" ${MKFSARGS:-} --slack-mb 160 "$W/src" "$W/v.img" >/dev/null
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"
for b in $NFSBIN; do cp "$b" "$W/initrd/sbin/"; done
NSS=$(ldconfig -p 2>/dev/null | grep -o '/[^ ]*libnss_files\.so\.2' | head -1 || true)
[ -n "$NSS" ] || NSS=$(ls /lib64/libnss_files.so.2 /usr/lib64/libnss_files.so.2 2>/dev/null | head -1)
for b in "$BB" $NFSBIN $NSS; do for l in $(ldd "$b" 2>/dev/null | grep -o '/[^ ]*') ; do mkdir -p "$W/initrd$(dirname "$l")" "$W/initrd/lib64"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done; done
[ -n "$NSS" ] && cp -L "$NSS" "$W/initrd/lib64/"
sed "2i OPS=$OPS" "$HERE/guest-nfs-init.sh" > "$W/initrd/init"; chmod 755 "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 1500 qemu-system-x86_64 $KVMOPT -smp 4 -m ${VM_MEM:-2G} -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=4 rdinit=/init" -drive file="$W/v.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tr -d '\r' > "$W/vm.log" || true
grep -aE '^(==|FSOPS|FALLITO|HYPERFS)|BUG:|WARNING:|KASAN|possible ' "$W/vm.log" || true
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA (VM)"; exit 1; }
"$HFS/fsck.hyperfs" "$W/v.img" | tail -1
"$HFS/fsck.hyperfs" "$W/v.img" >/dev/null || { echo ">>> FSCK FALLITO"; exit 1; }
for s in 1 2; do mkdir -p "$W/exp/r$s"; "$W/initrd/fsops" run "$W/exp/r$s" $s $OPS >/dev/null; done
"$HFS/hyperfs-export" "$W/v.img" "$W/out" >/dev/null
for s in 1 2; do diff -r "$W/exp/r$s" "$W/out/r$s" || { echo ">>> CONTENUTO DIVERSO (r$s)"; exit 1; }; done
echo ">>> PROVA NFS SUPERATA"

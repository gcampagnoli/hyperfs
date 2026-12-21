#!/bin/bash
# F4: client C++ minimo per l'interfaccia ioctl (telemetria, contatori, scambio verificato).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-ctl-test.sh <cartella-di-lavoro>}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
mkdir "$W/src"; head -c 500 /dev/urandom > "$W/src/i1"; cp "$W/src/i1" "$W/src/i2"; head -c 100 /dev/urandom > "$W/src/q"
"$HFS/hyperfs-import" ${MKFSARGS:-} "$W/src" "$W/c.img" >/dev/null
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"; cp "$HFS/hyperfs-ctltest" "$W/initrd/"
for l in $(ldd "$BB" | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")"; cp -L "$l" "$W/initrd$l"; done
cp "$HFS/hyperfs-ctl" "$W/initrd/"; for l in $(ldd "$HFS/hyperfs-ctl" | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")" "$W/initrd/lib64"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done
install -m755 "$HERE/guest-ctl-init.sh" "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
qemu-system-x86_64 $KVMOPT -smp 2 -m 512M -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=5 rdinit=/init" -drive file="$W/c.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tee "$W/vm.log" | grep -aE '^(==|CTL_OK|hyperfs-ctl|FALLITO|generazione|telemetria|supporto|HYPERFS)|BUG:|WARNING:|KASAN|possible recursive|ABORT|CHECKSUM|controlli falliti'
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA (VM)"; exit 1; }
"$HFS/fsck.hyperfs" "$W/c.img" | tail -2 || { echo ">>> FSCK FALLITO"; exit 1; }
echo ">>> PROVA F4 (INTERFACCIA ioctl) SUPERATA"

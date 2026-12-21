#!/bin/bash
# Un blocco di dati alterato su disco deve dare EIO in lettura, senza toccare i blocchi sani.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-corrupt-test.sh <cartella-di-lavoro>}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/src" "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
head -c 12288 /dev/urandom > "$W/src/f"
"$HFS/hyperfs-import" ${MKFSARGS:-} "$W/src" "$W/c.img" >/dev/null
phys=$("$HFS/hyperfs-dump" --items "$W/c.img" | grep -m1 'plain' | sed 's/.*phys=\([0-9]*\).*/\1/')
printf 'X' | dd of="$W/c.img" bs=1 seek=$(( (phys + 1) * 4096 + 77 )) conv=notrunc 2>/dev/null
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"
for l in $(ldd "$BB" | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")"; cp -L "$l" "$W/initrd$l"; done
install -m755 "$HERE/guest-corrupt-init.sh" "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
qemu-system-x86_64 $KVMOPT -smp 2 -m 512M -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=4 rdinit=/init" -drive file="$W/c.img",if=virtio,format=raw,readonly=on \
  -display none -serial mon:stdio 2>&1 | tee "$W/vm.log" | grep -aE 'EIO|FALLITO|HYPERFS_TEST|CHECKSUM'
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" && echo ">>> PROVA DI CORRUZIONE SUPERATA" || { echo ">>> FALLITA"; exit 1; }

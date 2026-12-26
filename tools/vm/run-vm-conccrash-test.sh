#!/bin/bash
# Come run-vm-reorder-test.sh, con un carico concorrente (molti fsync insieme a modifiche, snapshot, archiviazioni).
# Richiede il kernel dist (ha dm-log-writes come modulo). Uso: run-vm-conccrash-test.sh <cartella> [campioni] [seme]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?Uso: run-vm-conccrash-test.sh <cartella-di-lavoro> [campioni] [seme]}
SAMPLES=${2:-40}; SEED=${3:-1}
KVER=${KVER:-$(uname -r)}; KERNEL=${KERNEL:-/boot/vmlinuz-$KVER}; KO=${KO:-$TOP/kmod/hyperfs.ko}
DMLW=${DMLW:-/lib/modules/$KVER/kernel/drivers/md/dm-log-writes.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=$TOP/user/build; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,usr/bin,proc,sys,dev,tmp,mnt}
head -c 1048576 /dev/urandom > "$W/pat"
"$HFS/mkfs.hyperfs" ${MKFSARGS:-} -L reorder -s 384 "$W/base.img" >/dev/null
cp "$W/base.img" "$W/vol.img"; truncate -s 4G "$W/log.img"
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"; cp "$DMLW" "$W/initrd/dm-log-writes.ko"
cp "$(command -v dmsetup)" "$W/initrd/sbin/dmsetup"; cp "$W/pat" "$W/initrd/pat"; cp "$HFS/hyperfs-ctl" "$W/initrd/hyperfs-ctl"
for b in "$BB" "$(command -v dmsetup)" "$HFS/hyperfs-ctl"; do for l in $(ldd "$b" | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")"; cp -L "$l" "$W/initrd$l"; mkdir -p "$W/initrd/lib64"; cp -L "$l" "$W/initrd/lib64/"; done; done
sed -e "s/\${ITER:-60}/${ITER:-60}/" -e "s/\${SNAPS:-1}/${SNAPS:-1}/" -e "s/\${MODARGS}/${MODARGS:-}/" "$HERE/guest-conccrash-init.sh" > "$W/initrd/init"; chmod +x "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 900 qemu-system-x86_64 $KVMOPT -smp 8 -m 2G -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=4 rdinit=/init" \
  -drive file="$W/vol.img",if=virtio,format=raw -drive file="$W/log.img",if=virtio,format=raw \
  -display none -serial mon:stdio > "$W/vm.log" 2>&1 || true
tr -d '\r' < "$W/vm.log" | grep -a '^DURABLE ' > "$W/durable.txt" || { echo "la VM non ha prodotto file durevoli"; tail -20 "$W/vm.log"; exit 1; }
grep -aq 'HYPERFS_GUEST_DONE' "$W/vm.log" || { echo "VM non terminata"; tail -20 "$W/vm.log"; exit 1; }
grep -aE 'FALLITO|BUG:|WARNING:' "$W/vm.log" && exit 1 || true
echo "guest: $(wc -l < "$W/durable.txt") file durevoli"
python3 "$TOP/tools/test/replay_log.py" "$W/base.img" "$W/log.img" --work "$W/replay" --hfs "$HFS" --durable "$W/durable.txt" --samples "$SAMPLES" --seed "$SEED"

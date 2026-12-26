#!/bin/bash
# Codec MP3 in VM su file immagine. Uso: run-vm-mp3-test.sh <cartella-di-lavoro> <cartella-con-almeno-11-mp3>
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-vm-mp3-test.sh <cartella-di-lavoro> <cartella-mp3>}; SRC=${2:?manca la cartella degli mp3}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}; KO=${KO:-$TOP/kmod/hyperfs.ko}
KVMOPT=${KVMOPT:--enable-kvm -cpu host}; HFS=${HFS:-$TOP/user/build}; BB=$(command -v busybox)
rm -rf "$W"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt,files}
"$HFS/mkfs.hyperfs" ${MKFSARGS:-} -L mp3 -s 400 "$W/v.img" >/dev/null
# dieci brani (i primi 3 MB di ciascuno) e uno per il demone
i=0; for f in "$SRC"/*.mp3; do i=$((i+1)); if [ $i -le 10 ]; then head -c 3000000 "$f" > "$W/initrd/files/b$(printf %02d $i).mp3"; else head -c 3000000 "$f" > "$W/initrd/files/demone.bin"; break; fi; done
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"
cp "$HFS/hyperfs-ctl" "$HFS/hyperfs-mp3" "$HFS/hyperfsd" "$W/initrd/"
copylibs() { for l in $(ldd "$1" 2>/dev/null | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")" "$W/initrd/lib64"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done; }
for b in "$BB" "$HFS/hyperfsd" "$HFS/hyperfs-ctl" "$HFS/hyperfs-mp3"; do copylibs "$b"; done
KVER=$(modinfo -F vermagic "$KO" | cut -d' ' -f1); mkdir -p "$W/initrd/lib/modules/$KVER"
cp "$KO" "$(dirname "$KO")/hyperfs_codec_mp3.ko" "$W/initrd/lib/modules/$KVER/"
touch "$W/initrd/lib/modules/$KVER/modules.order" "$W/initrd/lib/modules/$KVER/modules.builtin"
depmod -b "$W/initrd" "$KVER"
MP=$(readlink -f "$(command -v modprobe || echo /sbin/modprobe)"); cp "$MP" "$W/initrd/sbin/modprobe"; copylibs "$MP"
install -m755 "$HERE/guest-mp3-init.sh" "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
timeout 1200 qemu-system-x86_64 $KVMOPT -smp 8 -m ${VM_MEM:-3G} -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
  -append "console=ttyS0 panic=-1 loglevel=4 rdinit=/init" -drive file="$W/v.img",if=virtio,format=raw -display none \
  -serial mon:stdio 2>&1 | tr -d '\r' > "$W/vm.log" || true
grep -aE '^(==|INFO|mp3:|[0-9]+ |modprobe|hyperfs|IDENTICI|FALLITO|HYPERFS)|BUG:|WARNING:|KASAN|ABORT|CHECKSUM|possible ' "$W/vm.log" | cut -c1-220 || true
grep -q 'HYPERFS_TEST_RESULT=PASS' "$W/vm.log" || { echo ">>> PROVA FALLITA (VM)"; exit 1; }
echo "== fsck sull'host"
"$HFS/fsck.hyperfs" "$W/v.img" | tail -4
"$HFS/fsck.hyperfs" "$W/v.img" >/dev/null || { echo ">>> FSCK FALLITO"; exit 1; }
echo "== confronto byte per byte sull'immagine esportata (lettore di spazio utente)"
"$HFS/hyperfs-export" "$W/v.img" "$W/out" >/dev/null
diff -r "$W/out/ref" "$W/out/c" || { echo ">>> CONTENUTO DIVERSO"; exit 1; }
echo ">>> PROVA MP3 SUPERATA"

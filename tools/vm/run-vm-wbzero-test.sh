#!/bin/bash
# Truncate durante la scrittura in volo: il checksum su disco deve corrispondere ai dati scritti.
# uso: run-vm-wbzero-test.sh <cartella-di-lavoro> [ripetizioni]
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso}; N=${2:-1}; KVER=${KVER:-$(uname -r)}; KERNEL=${KERNEL:-/boot/vmlinuz-$KVER}; KO=${KO:-$TOP/kmod/hyperfs.ko}
HFS=$TOP/user/build; BB=$(command -v busybox); KVMOPT=${KVMOPT:--enable-kvm -cpu host}
mkdir -p "$W"; rm -rf "$W/initrd"; mkdir -p "$W/initrd"/{bin,sbin,proc,sys,dev,tmp,mnt}
head -c 77824 /dev/urandom > "$W/pat"
cp "$BB" "$W/initrd/bin/busybox"; cp "$KO" "$W/initrd/hyperfs.ko"; cp "$W/pat" "$W/initrd/pat"
gcc -O2 -Wall -Wextra -o "$W/initrd/wbzero" "$TOP/tools/test/wbzero.c" || exit 1
for b in "$BB" "$W/initrd/wbzero"; do for l in $(ldd "$b" | grep -o '/[^ ]*'); do mkdir -p "$W/initrd$(dirname "$l")" "$W/initrd/lib64"; cp -L "$l" "$W/initrd$l"; cp -L "$l" "$W/initrd/lib64/"; done; done
install -m755 "$HERE/guest-wbzero-init.sh" "$W/initrd/init"
( cd "$W/initrd" && find . | cpio -o -H newc --quiet | gzip -1 > "$W/initrd.img" )
bad=0 i=0 vuoti=0
while [ $i -lt "$N" ]; do
	i=$((i + 1))
	rm -rf "$W/t.img" "$W/vdb.img" "$W/out"; truncate -s 16M "$W/vdb.img"
	"$HFS/mkfs.hyperfs" -L wbzero -s 512 "$W/t.img" >/dev/null || exit 1
	timeout -s KILL 300 qemu-system-x86_64 $KVMOPT -smp 4 -m 1G -nographic -no-reboot -kernel "$KERNEL" -initrd "$W/initrd.img" \
	  -append "console=ttyS0 panic=-1 loglevel=4 rdinit=/init" \
	  -drive file="$W/t.img",if=virtio,format=raw,throttling.bps-write=262144,throttling.group=g \
	  -drive file="$W/vdb.img",if=virtio,format=raw,throttling.bps-write=262144,throttling.group=g \
	  -display none -serial mon:stdio > "$W/vm.log" 2>&1 < /dev/null
	if grep -aq "non e' rimasta in volo" "$W/vm.log" && [ $vuoti -lt "$N" ]; then
		echo "giro $i: scrittura non in volo, si ripete"; vuoti=$((vuoti + 1)); i=$((i - 1)); continue
	fi
	if ! grep -aq HYPERFS_GUEST_DONE "$W/vm.log" || grep -aq FALLITO "$W/vm.log"; then
		echo "giro $i: la VM non e' arrivata in fondo"; grep -a FALLITO "$W/vm.log"; tail -5 "$W/vm.log"; bad=$((bad + 1)); continue
	fi
	if ! out=$("$HFS/fsck.hyperfs" "$W/t.img" 2>&1); then
		echo "giro $i: fsck fallito"; echo "$out" | tail -4; bad=$((bad + 1)); continue
	fi
	# confronto byte per byte: il file e' quello intero oppure quello troncato, comunque un prefisso di pat
	"$HFS/hyperfs-export" "$W/t.img" "$W/out" >/dev/null 2>&1; s=$(stat -c %s "$W/out/f" 2>/dev/null || echo 0)
	if { [ "$s" = 77824 ] || [ "$s" = 10722 ]; } && cmp -s -n "$s" "$W/out/f" "$W/pat"; then
		echo "giro $i: ok (file di $s byte)"
	else
		echo "giro $i: contenuto diverso (file di $s byte)"; bad=$((bad + 1))
	fi
done
[ $bad = 0 ] && echo ">>> PROVA WBZERO SUPERATA ($N giri)" || { echo ">>> PROVA WBZERO FALLITA: $bad su $N"; exit 1; }

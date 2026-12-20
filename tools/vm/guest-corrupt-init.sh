#!/bin/busybox sh
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
insmod /hyperfs.ko && mount -t hyperfs -o ro /dev/vda /mnt || fail mount
dd if=/mnt/f of=/dev/null bs=4096 skip=0 count=1 2>/dev/null || fail "blocco 0 (sano) non leggibile"
dd if=/mnt/f of=/dev/null bs=4096 skip=2 count=1 2>/dev/null || fail "blocco 2 (sano) non leggibile"
if dd if=/mnt/f of=/dev/null bs=4096 skip=1 count=1 2>/tmp/e; then fail "blocco corrotto letto senza errore"; fi
grep -qi 'input/output' /tmp/e || { cat /tmp/e; fail "errore diverso da EIO"; }
dmesg | grep -q 'CHECKSUM DATI ERRATO' || fail "nessun avviso nel log"
echo "EIO sul blocco corrotto, blocchi sani leggibili"
RES=PASS

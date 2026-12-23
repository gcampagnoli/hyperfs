#!/bin/busybox sh
# Writeback a lotti: scritture casuali confrontate con una copia in tmpfs, a freddo e dopo il rimontaggio.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /ref; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev; mount -t tmpfs -o size=200m tmp /ref
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; dmesg | grep hyperfs | tail; exit 1; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
echo "PARAM wb_batch=$(cat /sys/module/hyperfs/parameters/wb_batch 2>/dev/null)"
echo 5 > /proc/sys/vm/dirty_background_ratio
for i in 1 2 3 4; do
  /wbtest run /mnt /ref 8 8 || fail "scritture (giro $i)"
  sync; echo 3 > /proc/sys/vm/drop_caches
  /wbtest cmp /mnt /ref 8 || fail "confronto a freddo (giro $i)"
  umount /mnt && mount -t hyperfs /dev/vda /mnt || fail rimontaggio
  /wbtest cmp /mnt /ref 8 || fail "confronto dopo il rimontaggio (giro $i)"
  echo "giro $i ok"
done
umount /mnt || fail umount
dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|possible recursive|inconsistent lock|Oops|ABORT|CHECKSUM' && fail "messaggi del kernel inattesi"
RES=PASS

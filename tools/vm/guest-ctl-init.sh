#!/bin/busybox sh
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
echo "== client C++: fase 1"
/hyperfs-ctltest /mnt phase1 /tmp/state || fail "fase 1"
/hyperfs-ctl /mnt info || fail "hyperfs-ctl info"
sync; umount /mnt || fail umount
mount -t hyperfs /dev/vda /mnt || fail remount
echo "== client C++: fase 2 (dopo il rimontaggio)"
/hyperfs-ctltest /mnt phase2 /tmp/state || fail "fase 2"
umount /mnt || fail umount2
rmmod hyperfs || fail rmmod
dmesg | grep -iE 'BUG|WARNING|KASAN|lockdep|Oops|ABORT|CHECKSUM' || true
RES=PASS

#!/bin/busybox sh
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /ref; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
mount -t tmpfs -o size=256m tmpfs /ref || fail "tmpfs"
echo "== xattr"; HFS_STRICT=1 /hfstest xattr /mnt || fail xattr
echo "== fsx"
for seed in 1 2 3; do /hfstest fsx /mnt/fsx_$seed ${FSX_OPS:-20000} $seed || fail "fsx seme $seed"; done
echo "== confronto differenziale con tmpfs"
mkdir -p /mnt/t /ref/t
for seed in 1 2 3 4; do /hfstest diff /mnt/t /ref/t ${DIFF_OPS:-8000} $seed || fail "diff seme $seed"; done
echo "== rimontaggio e nuovo confronto"
sync; umount /mnt || fail umount
mount -t hyperfs /dev/vda /mnt || fail remount
/hfstest diff /mnt/t /ref/t 0 1 || fail "dopo il rimontaggio"
echo 3 > /proc/sys/vm/drop_caches
/hfstest diff /mnt/t /ref/t 0 1 || fail "a freddo"
umount /mnt || fail umount2
rmmod hyperfs || fail rmmod
dmesg | grep -iE 'BUG|WARNING|KASAN|lockdep|Oops|ABORT|possible|CHECKSUM' || true
RES=PASS

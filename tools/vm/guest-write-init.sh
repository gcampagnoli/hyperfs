#!/bin/busybox sh
# init della VM per la prova di scrittura: monta rw, esegue il carico, rimonta, stampa il manifesto.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
manifest() {
  ( cd /mnt && find . -type f -exec sha256sum {} + | LC_ALL=C sort -k2 > $1.sha
    find . -exec stat -c '%n %f %h %u %g' {} + | LC_ALL=C sort > $1.meta
    find . -type f -exec stat -c '%n %s' {} + | LC_ALL=C sort > $1.size
    find . -type l | LC_ALL=C sort | while read l; do echo "$l -> $(readlink "$l")"; done > $1.links )
}
dump() { for e in sha meta size links; do echo "=== $1.$e"; cat /tmp/$1.$e; done; }

insmod /hyperfs.ko || fail insmod
mkdir -p /mnt
mount -t hyperfs /dev/vda /mnt || fail mount
grep -q ' /mnt hyperfs rw' /proc/mounts || fail "non montato rw"
echo "== carico di scrittura"
sh /workload.sh /mnt /pat || fail "workload"
echo "== df"; df /mnt
echo "== manifesto da cache"; manifest /tmp/cache
echo 3 > /proc/sys/vm/drop_caches
echo "== manifesto a freddo (prima dell'umount)"; manifest /tmp/cold
for e in sha meta size links; do cmp /tmp/cache.$e /tmp/cold.$e || fail "cache/freddo diversi ($e)"; done
umount /mnt || fail umount
mount -t hyperfs /dev/vda /mnt || fail remount
echo "== manifesto dopo rimontaggio"; manifest /tmp/re
for e in sha meta size links; do cmp /tmp/cache.$e /tmp/re.$e || fail "rimontaggio diverso ($e)"; done
umount /mnt || fail umount2
rmmod hyperfs || fail rmmod
for e in sha meta size links; do echo "=== re.$e"; cat /tmp/re.$e; done > /tmp/all
cat /tmp/all
echo "== dmesg"; dmesg | grep -iE 'BUG|WARNING|KASAN|lockdep|Oops|hyperfs|ABORT' || true
RES=PASS

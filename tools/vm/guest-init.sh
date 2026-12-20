#!/bin/busybox sh
# init della macchina virtuale di prova: carica hyperfs.ko, monta l'immagine, confronta col manifesto.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }

echo "== insmod"; insmod /hyperfs.ko || fail insmod
grep -q hyperfs /proc/filesystems || fail "filesystem non registrato"
mkdir -p /mnt
echo "== mount"; mount -t hyperfs -o ro /dev/vda /mnt || fail mount
cd /mnt
echo "== statfs"; df /mnt

echo "== metadati"
find . -exec stat -c '%n %f %h %u %g %Y' {} + | LC_ALL=C sort > /tmp/meta.txt
diff /manifest/meta.txt /tmp/meta.txt || fail "metadati diversi"
find . -type f -exec stat -c '%n %s' {} + | LC_ALL=C sort > /tmp/sizes.txt
diff /manifest/sizes.txt /tmp/sizes.txt || fail "dimensioni diverse"
find . -type l | LC_ALL=C sort | while read l; do echo "$l -> $(readlink "$l")"; done > /tmp/links.txt
diff /manifest/links.txt /tmp/links.txt || fail "symlink diversi"

echo "== contenuto (sha256)"
find . -type f -exec sha256sum {} + | LC_ALL=C sort -k2 > /tmp/sha.txt
diff /manifest/sha.txt /tmp/sha.txt || fail "contenuto diverso"

echo "== directory"
ls -A . >/dev/null || fail readdir
N=$(find . | wc -l); [ "$N" = "$(cat /manifest/count.txt)" ] || fail "numero voci $N"

echo "== esecuzione da volume (mmap exec)"
[ -x ./bin/busybox ] && { ./bin/busybox echo "esecuzione ok" || fail exec; }

echo "== mmap lettura / pread con offset"
dd if=vecchi/casuale.bin bs=4096 skip=100 count=3 2>/dev/null | sha256sum | cut -d' ' -f1 > /tmp/p1
dd if=/manifest/casuale.bin bs=4096 skip=100 count=3 2>/dev/null | sha256sum | cut -d' ' -f1 > /tmp/p2
cmp /tmp/p1 /tmp/p2 || fail "pread diverso"
# sparse: il buco centrale deve leggersi come zeri
dd if=nuovi/sparso.img bs=1M skip=2 count=1 2>/dev/null | tr -d '\0' | wc -c | grep -qx 0 || fail "buco non azzerato"

echo "== scrittura rifiutata"
if touch /mnt/x 2>/dev/null; then fail "scrittura riuscita su volume ro"; fi
mount -o remount,rw /mnt 2>/dev/null   # busybox ripiega su ro se il kernel dice EROFS
grep " /mnt hyperfs " /proc/mounts | grep -q "[ ,]rw[ ,]" && fail "volume diventato rw"
if touch /mnt/x 2>/dev/null; then fail "scrittura riuscita dopo remount"; fi

echo "== rilettura a freddo"
cd /; echo 3 > /proc/sys/vm/drop_caches; cd /mnt
find . -type f -exec sha256sum {} + | LC_ALL=C sort -k2 > /tmp/sha2.txt
diff /manifest/sha.txt /tmp/sha2.txt || fail "contenuto diverso a freddo"

cd /; umount /mnt || fail umount
rmmod hyperfs || fail rmmod
echo "== dmesg (avvisi del kernel)"
dmesg | grep -iE 'BUG|WARNING|KASAN|lockdep|Oops|hyperfs' || true
RES=PASS

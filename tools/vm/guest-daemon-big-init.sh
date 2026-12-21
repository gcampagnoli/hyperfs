#!/bin/busybox sh
# hyperfsd archivia un file piu' grande del vecchio limite di 16 MiB, a campate, e lo ripristina quando torna in uso.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp/ref; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
leaf() { /hyperfs-ctl /mnt stats "$1" | sed -n 's/.*foglia \([0-9]*\).*/\1/p'; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
i=0; while [ $i -lt 40 ]; do cat /bin/busybox >> /mnt/grande.bin; i=$((i+1)); done
head -c 30000000 /dev/urandom | od -An -tx1 | head -c 12000000 >> /mnt/grande.bin      # parte poco ripetitiva
cp /mnt/grande.bin /tmp/ref/grande; sync
SZ=$(stat -c %s /mnt/grande.bin); echo "INFO grande.bin = $SZ byte"
[ "$SZ" -gt 40000000 ] || fail "il file doveva superare di molto 16 MiB"
/hyperfsd run /mnt --period 1 --run-for 14 --idle-periods 3 --min-size 100 --pack-span-mb 4 --restore-hits 2 \
  --archive apply --restore apply --groups off --launch off --compact off --dict-train off > /tmp/d.log 2>&1
echo "demone uscito con $?"; sed 's/^/D| /' /tmp/d.log | cut -c1-220
[ "$(leaf /mnt/grande.bin)" = 2 ] || fail "il file grande doveva essere archiviato"
grep -qE "ARCHIVIATO /mnt/grande.bin.* in [0-9]+ campate" /tmp/d.log || fail "non archiviato a campate"
grep -q "non riuscit" /tmp/d.log && fail "operazione del demone non riuscita"
/hyperfs-ctl /mnt info | grep -E "^PACKED" | sed 's/^/INFO /'
echo 3 > /proc/sys/vm/drop_caches; umount /mnt && mount -t hyperfs /dev/vda /mnt || fail remount
cmp /mnt/grande.bin /tmp/ref/grande || fail "contenuto diverso"; echo "CONTENUTO_IDENTICO"
echo "ripristino: il demone riporta PLAIN il file letto spesso"
/hyperfsd run /mnt --period 1 --run-for 12 --idle-periods 30 --min-size 100 --restore-hits 2 --window 4 \
  --archive apply --restore apply --groups off --launch off --compact off --dict-train off > /tmp/d2.log 2>&1 &
D=$!; n=0; while [ $n -lt 8 ]; do cat /mnt/grande.bin >/dev/null; sleep 1.2; [ "$(leaf /mnt/grande.bin)" = 0 ] && break; n=$((n+1)); done; wait $D
sed 's/^/D2| /' /tmp/d2.log | grep -E "RIPRISTINATO|non riuscit" | cut -c1-200
[ "$(leaf /mnt/grande.bin)" = 0 ] || fail "il file grande non e' stato ripristinato"
cmp /mnt/grande.bin /tmp/ref/grande || fail "contenuto diverso dopo il ripristino"; echo "CONTENUTO_IDENTICO dopo il ripristino"
sync; umount /mnt || fail umount
RES=PASS

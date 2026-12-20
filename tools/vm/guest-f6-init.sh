#!/bin/busybox sh
# Prova F: traffico di posta + ottimizzatore (analyze) sullo stesso volume.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
SECS=${F6_SECS:-12}
echo "== P0: solo traffico"
/mailload /mnt/ml $SECS P0 || fail P0
sync; /hyperfs-ctl /mnt drop-cache /mnt/ml 2>/dev/null

echo "== P1: traffico + ottimizzatore senza cortesia"
/hyperfsd analyze /mnt/corpus 4 --loop > /tmp/d1.log 2>&1 &
D=$!
sleep 3
/mailload /mnt/ml $SECS P1 || fail P1
kill $D; wait $D 2>/dev/null
sed 's/^/D1| /' /tmp/d1.log | grep -E "PROGRESS|PASSATA" | tail -400
sync

echo "== P2: traffico + ottimizzatore con cortesia (priorita' minima + sospensione)"
/hyperfsd analyze /mnt/corpus 4 --loop --throttle /mnt > /tmp/d2.log 2>&1 &
D=$!
sleep 3
/mailload /mnt/ml $SECS P2 || fail P2
kill $D; wait $D 2>/dev/null
sed 's/^/D2| /' /tmp/d2.log | grep -E "PROGRESS|PASSATA|SOSPESO|RIPRESO" | tail -600
sync
umount /mnt || fail umount
dmesg | grep -iE 'BUG|WARNING|KASAN|lockdep|Oops|ABORT|CHECKSUM' || true
RES=PASS

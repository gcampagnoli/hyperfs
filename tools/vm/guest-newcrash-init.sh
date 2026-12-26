#!/bin/busybox sh
# Carico per la prova di crash delle funzioni nuove: cloni, scritture su file PACKED (base), fallocate, ACL di cartella,
# cancellazioni, ridimensionamento. I file sorgente non si toccano mai: a ogni avvio devono essere intatti.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
fail() { echo "FALLITO: $*"; poweroff -f; }
ctl() { /hyperfs-ctl /mnt "$@"; }
insmod /hyperfs.ko || fail insmod
mount -t hyperfs /dev/vda /mnt || fail mount
if [ ! -f /mnt/src.sha ]; then
  mkdir -p /mnt/s /mnt/w
  dd if=/dev/urandom of=/mnt/s/plain bs=64k count=64 2>/dev/null
  i=0; while [ $i -lt 2000 ]; do echo "riga $i: testo che si comprime bene, $((i % 7))"; i=$((i + 1)); done > /tmp/txt
  for i in 1 2 3 4 5 6 7 8; do echo "parte $i"; cat /tmp/txt; done > /mnt/s/packed
  sync; ctl pack /mnt/s/packed >/dev/null || fail pack
  ( cd /mnt && sha256sum s/plain s/packed > src.sha.tmp && sync && mv src.sha.tmp src.sha ); sync
fi
( cd /mnt && sha256sum -c src.sha >/dev/null ) || fail "file sorgente cambiato"
find /mnt/w -type f -exec cat {} + >/dev/null || fail "un file di lavoro non si legge"
echo "PRONTO"
n=0
while :; do
  n=$((n + 1)); f=/mnt/w/f$((n % 7))
  case $((n % 9)) in
    0) /fsops clone /mnt/s/plain $f 2>/dev/null ;;
    1) rm -f $f; /fsops clone /mnt/s/packed $f 2>/dev/null ;;
    2) dd if=/dev/urandom of=$f bs=1000 count=3 seek=$((n % 200)) conv=notrunc 2>/dev/null ;;
    3) rm -f $f; cp /mnt/s/packed $f; sync; ctl pack $f >/dev/null 2>&1; echo x | dd of=$f bs=1 seek=$((n * 37 % 100000)) conv=notrunc 2>/dev/null ;;
    4) /fsops clone /mnt/s/plain $f 8192 65536 $((n % 50 * 4096)) 2>/dev/null ;;
    5) fallocate -o $((n % 30 * 4096)) -l 100000 $f 2>/dev/null; fallocate -p -o $((n % 17 * 4096)) -l 20000 $f 2>/dev/null ;;
    6) truncate -s $((n * 911 % 300000)) $f 2>/dev/null ;;
    7) rm -f $f ;;
    8) if [ $((n % 2)) = 0 ]; then ctl resize >/dev/null 2>&1; else ctl resize $SMALL_MB >/dev/null 2>&1; fi; sync ;;
  esac
done

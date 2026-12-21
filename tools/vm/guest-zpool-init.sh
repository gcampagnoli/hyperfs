#!/bin/busybox sh
# Pool di spazi di lavoro zstd: letture PACKED parallele a freddo con 1 e con 4 decompressioni concorrenti.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
now() { awk '{print int($1*100)}' /proc/uptime; }
zinfo() { /hyperfs-ctl /mnt info | sed -n 's/^decompressione: \([0-9]*\) spazi di lavoro su \([0-9]*\), \([0-9]*\) attese/\'$1'/p'; }
check() { cd /mnt; find . -type f -print0 | xargs -0 sha256sum | sort -k2 > /tmp/cur.sha; cd /; cmp /tmp/b /tmp/cur.sha || fail "contenuto diverso ($1)"; echo "CONTENUTO_IDENTICO $1"; }
insmod /hyperfs.ko zstd_workers=1 && mount -t hyperfs /dev/vda /mnt || fail mount
cd /mnt; find . -type f -print0 | xargs -0 sha256sum | sort -k2 > /tmp/b; find . -type f | sed 's|^\./|/mnt/|' | sort > /tmp/all; cd /
echo "PASSO 1: archivia tutto (PACKED) con il demone-less ctl"
while read -r f; do /hyperfs-ctl /mnt pack "$f" >/dev/null 2>&1; done < /tmp/all
sync; /hyperfs-ctl /mnt info | grep -E "^PACKED" | sed 's/^/INFO /'
n=$(wc -l < /tmp/all); q=$((n/4+1))
split -l $q /tmp/all /tmp/part.
ls /tmp/part.* | sed 's/^/INFO parte /' | head -4
par() {   # lettura a freddo con 4 lettori su 4 CPU
  umount /mnt || fail umount; echo 3 > /proc/sys/vm/drop_caches; mount -t hyperfs /dev/vda /mnt || fail remount
  t0=$(now); c=0
  for p in /tmp/part.*; do /hyperfs-ctl /mnt readcpu $c $(cat $p) >/dev/null & c=$((c+1)); done; wait
  t1=$(now); echo $((t1-t0))
}
for W in 1 4; do
  umount /mnt; rmmod hyperfs; insmod /hyperfs.ko zstd_workers=$W || fail "insmod $W"; mount -t hyperfs /dev/vda /mnt || fail mount
  T=$(par); echo "STAT zstd_workers=$W lettura_parallela_4_CPU=${T}0ms spazi=$(zinfo 1)/$(zinfo 2) attese=$(zinfo 3)"
  [ "$(zinfo 1)" -le "$W" ] || fail "spazi allocati oltre il tetto"
  [ "$W" -ne 1 ] || [ "$(zinfo 3)" -gt 0 ] || echo "STAT nota: nessuna attesa con un solo spazio (letture poco concorrenti)"
  check "workers=$W"
done
umount /mnt; rmmod hyperfs
RES=PASS

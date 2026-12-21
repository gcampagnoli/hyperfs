#!/bin/busybox sh
# hyperfsd archivia e riordina fisicamente i file per gruppo di lettura.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
stored() { /hyperfs-ctl /mnt info | sed -n 's/^PACKED:.* \([0-9]*\) memorizzati/\1/p'; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
cd /mnt; find . -type f -print0 | xargs -0 sha256sum | sort -k2 > /tmp/b; cd /
echo "PASSO 1: il demone con --relayout apply"
/hyperfsd run /mnt --period 1 --run-for ${RUNFOR:-60} --idle-periods 2 --min-size 1024 --window 4 \
  --archive apply --restore off --groups sim --launch off --compact off --dict-train off --relayout apply > /tmp/d.log 2>&1
echo "demone uscito con $?"
sed 's/^/D| /' /tmp/d.log | grep -E "RIORDINATO|SIMULA riordino|gruppi:|riordino|non riuscit" | cut -c1-240
/hyperfs-ctl /mnt info | grep -E "^(PACKED|letture)" | sed 's/^/INFO /'
grep -q "RIORDINATO" /tmp/d.log || fail "il demone non ha riordinato"
echo 3 > /proc/sys/vm/drop_caches
cd /mnt; find . -type f -print0 | xargs -0 sha256sum | sort -k2 > /tmp/cur.sha; cd /
cmp /tmp/b /tmp/cur.sha || fail "contenuto diverso"; echo "CONTENUTO_IDENTICO"
umount /mnt || fail umount
RES=PASS

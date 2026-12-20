#!/bin/busybox sh
# F7: archivia un intero corpus con hyperfs-ctl pack e misura lo spazio reale (confronto con le stime di F6).
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
used() { /hyperfs-ctl /mnt info | sed -n 's/.*usati \([0-9]*\)).*/\1/p'; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
cd /mnt
find . -type f | sort > /tmp/files
echo "FILE $(wc -l < /tmp/files)"
find . -type f -print0 | xargs -0 sha256sum > /tmp/base.sha
sync; echo 3 > /proc/sys/vm/drop_caches
echo "BLOCCHI_PRIMA $(used)"
T0=$(date +%s)
ok=0; no=0
while read -r f; do if /hyperfs-ctl /mnt pack "/mnt/$f" >/dev/null 2>/tmp/err; then ok=$((ok+1)); else no=$((no+1)); echo "$(stat -c %s "/mnt/$f") $(cat /tmp/err)" >> /tmp/skipped; fi; done < /tmp/files
[ -f /tmp/skipped ] && { echo "SALTATI_MOTIVI $(cut -d" " -f2- /tmp/skipped | sort | uniq -c | tr "\n" ";")"; echo "SALTATI_DIM_MAX $(cut -d" " -f1 /tmp/skipped | sort -n | tail -1)"; }
T1=$(date +%s)
sync
echo "ARCHIVIATI $ok SALTATI $no TEMPO_S $((T1-T0))"
echo "BLOCCHI_DOPO $(used)"
/hyperfs-ctl /mnt info | tail -1 | sed 's/^/INFO /'
echo 3 > /proc/sys/vm/drop_caches
T2=$(date +%s)
find . -type f -print0 | xargs -0 sha256sum > /tmp/now.sha
T3=$(date +%s)
echo "LETTURA_S $((T3-T2))"
sort -k2 /tmp/base.sha > /tmp/b; sort -k2 /tmp/now.sha > /tmp/n
cmp /tmp/b /tmp/n || fail "contenuto diverso dopo l'archiviazione"
echo "CONTENUTO_IDENTICO"
cd /; umount /mnt || fail umount
mount -t hyperfs /dev/vda /mnt || fail remount
cd /mnt; find . -type f -print0 | xargs -0 sha256sum | sort -k2 > /tmp/n2
cmp /tmp/b /tmp/n2 || fail "contenuto diverso dopo il rimontaggio"
cd /; umount /mnt
dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|possible recursive|inconsistent lock|Oops|ABORT|CHECKSUM' && fail "messaggi del kernel inattesi"
RES=PASS

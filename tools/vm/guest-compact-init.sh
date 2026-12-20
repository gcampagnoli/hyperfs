#!/bin/busybox sh
# F9: compattamento dei segmenti. Archivia tutto, cancella 2 file su 3, ricomprime con un dizionario, compatta.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
used() { /hyperfs-ctl /mnt info | sed -n 's/.*usati \([0-9]*\)).*/\1/p'; }
check() { cd /mnt; find . -type f -print0 | xargs -0 sha256sum | sort -k2 > /tmp/cur.sha; cd /; cmp /tmp/want.sha /tmp/cur.sha || fail "contenuto diverso ($1)"; echo "CONTENUTO_IDENTICO $1"; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
cd /mnt; find . -type f | sort > /tmp/files; cd /
echo "PASSO 1: archivia tutto"
while read -r f; do /hyperfs-ctl /mnt pack "/mnt/$f" >/dev/null 2>&1; done < /tmp/files
sync; echo "STAT blocchi_archiviato $(used)"
echo "PASSO 2: cancella 2 file su 3"
awk 'NR%3==0' /tmp/files > /tmp/keep; awk 'NR%3!=0' /tmp/files > /tmp/del
while read -r f; do rm -f "/mnt/$f"; done < /tmp/del
sync; echo "STAT blocchi_dopo_cancellazione $(used)"
cd /mnt; while read -r f; do sha256sum "$f"; done < /tmp/keep | sort -k2 > /tmp/want.sha; cd /
check "dopo cancellazione"
/hyperfs-ctl /mnt info | grep PACKED | sed 's/^/INFO /'
echo "PASSO 3: compattamento (prova a vuoto)"
/hyperfs-ctl /mnt compact --dry-run | sed 's/^/STAT /'
B0=$(used)
echo "PASSO 4: compattamento"
/hyperfs-ctl /mnt compact --min-dead 20 > /tmp/o 2>&1 || fail "compact: $(cat /tmp/o)"; sed 's/^/STAT /' /tmp/o
echo "STAT blocchi_dopo_compattamento $(used)"
[ "$(used)" -lt "$B0" ] || fail "il compattamento non ha liberato spazio"
/hyperfs-ctl /mnt info | grep PACKED | sed 's/^/INFO /'
echo 3 > /proc/sys/vm/drop_caches
check "dopo compattamento"
echo "PASSO 5: secondo compattamento (idempotenza: poco o niente da fare)"
/hyperfs-ctl /mnt compact --min-dead 20 | sed 's/^/STAT /'
umount /mnt || fail umount
mount -t hyperfs /dev/vda /mnt || fail remount
check "dopo rimontaggio"
echo "PASSO 6: i file sopravvissuti si ripristinano e si riarchiviano dopo il compattamento"
f=$(head -1 /tmp/keep); echo extra >> "/mnt/$f"; echo extra >> /tmp/dummy
cd /mnt; sha256sum "$f" > /tmp/one.sha; cd /
/hyperfs-ctl /mnt pack "/mnt/$f" >/dev/null 2>&1; cd /mnt; sha256sum -c /tmp/one.sha >/dev/null || fail "file riarchiviato diverso"; cd /
sed -i "s|  \./|  ./|" /tmp/want.sha; cd /mnt; sha256sum "$f" | while read h n; do grep -v " $n\$" /tmp/want.sha > /tmp/w2; echo "$h  $n" >> /tmp/w2; sort -k2 /tmp/w2 > /tmp/want.sha; done; cd /
check "dopo modifica e riarchiviazione"
sync; umount /mnt || fail umount
dmesg | grep -E -A25 'BUG:|WARNING:|KASAN|possible circular|possible recursive|inconsistent lock|Oops|ABORT|CHECKSUM' && fail "messaggi del kernel inattesi"
RES=PASS

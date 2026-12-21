#!/bin/busybox sh
# Cache dei chunk decompressi: letture casuali a 4 KiB su file PACKED con cache spenta, piccola e ampia.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
now() { awk '{print int($1*100)}' /proc/uptime; }
cinfo() { /hyperfs-ctl /mnt info | sed -n 's/^chunk decompressi: \([0-9]*\) decompressioni; cache \([0-9]*\) byte, \([0-9]*\) successi, \([0-9]*\) mancati, \([0-9]*\) espulsi/\'$1'/p'; }
check() { cd /mnt; find . -type f -print0 | xargs -0 sha256sum | sort -k2 > /tmp/cur.sha; cd /; cmp /tmp/b /tmp/cur.sha || fail "contenuto diverso ($1)"; echo "CONTENUTO_IDENTICO $1"; }
insmod /hyperfs.ko chunk_cache_kb=0 && mount -t hyperfs /dev/vda /mnt || fail mount
cd /mnt; find . -type f -print0 | xargs -0 sha256sum | sort -k2 > /tmp/b; find . -type f | sed 's|^\./|/mnt/|' | sort > /tmp/all; cd /
while read -r f; do /hyperfs-ctl /mnt pack "$f" >/dev/null 2>&1; done < /tmp/all
sync; /hyperfs-ctl /mnt info | grep -E "^PACKED" | sed 's/^/INFO /'
run() {   # $1 = tetto KiB. Due passate casuali, con la page cache svuotata fra l'una e l'altra
  umount /mnt; rmmod hyperfs; insmod /hyperfs.ko chunk_cache_kb=$1 || fail "insmod $1"; mount -t hyperfs /dev/vda /mnt || fail mount
  echo 3 > /proc/sys/vm/drop_caches
  t0=$(now); /hyperfs-ctl /mnt readrand 0 1 $(cat /tmp/all) >/dev/null; t1=$(now)
  d1=$(cinfo 1); echo 3 > /proc/sys/vm/drop_caches
  /hyperfs-ctl /mnt readrand 0 2 $(cat /tmp/all) >/dev/null; t2=$(now)
  echo "STAT chunk_cache_kb=$1 passata1=$(( (t1-t0)*10 ))ms passata2=$(( (t2-t1)*10 ))ms decompressioni=$(cinfo 1) (dopo p1: $d1) cache=$(cinfo 2)B successi=$(cinfo 3) mancati=$(cinfo 4) espulsi=$(cinfo 5)"
}
run 0
D0=$(cinfo 1); [ "$(cinfo 3)" -eq 0 ] && [ "$(cinfo 2)" -eq 0 ] || fail "cache spenta ma usata"
run 64
[ "$(cinfo 2)" -le 65536 ] || fail "cache oltre il tetto di 64 KiB: $(cinfo 2)"
[ "$(cinfo 5)" -gt 0 ] || fail "nessuna espulsione con tetto di 64 KiB"
check "cache 64 KiB"
run 65536
D2=$(cinfo 1); echo "STAT decompressioni totali: cache spenta $D0, cache ampia $D2"
[ "$D2" -lt "$D0" ] || fail "la cache ampia non ha ridotto le decompressioni"
[ "$(cinfo 3)" -gt 0 ] || fail "nessun successo con cache ampia"
check "cache ampia"
echo "tetto a caldo: azzerare la cache non rompe niente"
echo 0 > /sys/module/hyperfs/parameters/chunk_cache_kb
echo 3 > /proc/sys/vm/drop_caches; /hyperfs-ctl /mnt readrand 0 3 $(cat /tmp/all) >/dev/null
check "cache spenta a caldo"
umount /mnt; rmmod hyperfs
RES=PASS

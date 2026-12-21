#!/bin/busybox sh
# Misure di base (R-F31): lo stesso contenuto letto PLAIN e PACKED, a cache fredda. vda = volume, vdb = tar del corpus.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
busy() { awk '/^cpu /{print $2+$3+$4+$7+$8+$9}' /proc/stat; }      # centesimi di secondo di CPU occupata (tutti i core)
rsect() { awk '{print $3}' /sys/block/vda/stat; }; wsect() { awk '{print $7}' /sys/block/vda/stat; }
cold() { sync; umount /mnt && mount -t hyperfs /dev/vda /mnt || fail remount; echo 3 > /proc/sys/vm/drop_caches; }
# misura $1 = nome, $2 = byte logici, il resto = comando
m() { n=$1; bytes=$2; shift 2; u0=$(cut -d' ' -f1 /proc/uptime); c0=$(busy); r0=$(rsect); w0=$(wsect)
  "$@" > /tmp/m.out 2>&1 || { tail -3 /tmp/m.out; fail "$n"; }
  u1=$(cut -d' ' -f1 /proc/uptime); c1=$(busy); r1=$(rsect); w1=$(wsect)
  awk -v n="$n" -v b=$bytes -v t0=$u0 -v t1=$u1 -v c0=$c0 -v c1=$c1 -v r=$((r1-r0)) -v w=$((w1-w0)) 'BEGIN{t=t1-t0; if(t<0.01)t=0.01;
    printf "MISURA %s s=%.2f MB_s=%.1f cpu_s=%.2f letti_MB=%.1f scritti_MB=%.1f\n", n, t, b/t/1e6, (c1-c0)/100, r*512/1e6, w*512/1e6}'; }
used() { df -k /mnt | awk 'NR==2{print $3}'; }
mkdir /mnt/small /mnt/big /mnt/rand
E0=$(used)
extract() { tar -xf /dev/vdb -C /mnt && sync; }
m scrittura_PLAIN $(cat /bytes_total) extract
P=$(used); echo "SPAZIO PLAIN_KiB=$((P-E0))"
allsmall() { find /mnt/small -type f -exec cat {} + | wc -c; }
seqbig() { dd if=/mnt/big/grande bs=1M 2>/dev/null | wc -c; }
reads() { # $1 = PLAIN|PACKED
  i=1; while [ $i -le 3 ]; do
    cold; m "$1_piccoli_$i" $(cat /bytes_small) allsmall
    cold; m "$1_grande_$i" $(cat /bytes_big) seqbig
    cold; m "$1_casuale4k_$i" $(cat /bytes_rand) /hyperfs-ctl /mnt readrand 0 $i /mnt/rand/r
    i=$((i+1)); done; }
(cd /mnt && find . -type f -exec sha256sum {} + | sort -k2) > /tmp/sum
reads PLAIN
packall() { find /mnt -type f | while read f; do /hyperfs-ctl /mnt pack "$f" >/dev/null || exit 1; done; sync; }
m archiviazione $(cat /bytes_total) packall
K=$(used); echo "SPAZIO PACKED_KiB=$((K-E0))"
/hyperfs-ctl /mnt info | grep -iE 'chunk|segment' | head -4 | sed 's/^/INFO /'
reads PACKED
cold; (cd /mnt && find . -type f -exec sha256sum {} + | sort -k2) | cmp - /tmp/sum || fail "contenuto diverso dopo l'archiviazione"
dmesg | grep -E 'BUG:|WARNING:|KASAN|Oops' && fail "messaggi del kernel inattesi"
umount /mnt || fail umount
RES=PASS

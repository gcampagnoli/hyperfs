#!/bin/busybox sh
# Spazio esaurito + scrittori paralleli con verifica di rilettura.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount

echo "== ENOSPC"
free0=$(df -k /mnt | awk 'NR==2{print $4}')
i=0; while dd if=/pat bs=64k count=16 of=/mnt/fill_$i 2>/tmp/err; do i=$((i+1)); [ $i -gt 400 ] && fail "mai ENOSPC"; done
grep -qi 'space' /tmp/err || { cat /tmp/err; fail "errore diverso da ENOSPC"; }
echo "riempito con $i file da 1 MiB; libero ora: $(df -k /mnt | awk 'NR==2{print $4}') KiB (prima $free0)"
grep -q ' /mnt hyperfs rw' /proc/mounts || fail "il volume non e' piu' rw dopo ENOSPC"
for f in /mnt/fill_*; do cmp -n 1048576 $f /pat >/dev/null 2>&1 || [ "$(wc -c < $f)" -lt 1048576 ] || fail "dati di $f diversi"; done
rm -f /mnt/fill_*; sync
free1=$(df -k /mnt | awk 'NR==2{print $4}')
[ "$free1" -ge $((free0 - 64)) ] || fail "spazio non restituito: $free1 contro $free0"
echo "spazio restituito: $free1 KiB"
dd if=/pat of=/mnt/dopo bs=64k count=8 2>/dev/null || fail "scrittura dopo ENOSPC"
rm -f /mnt/dopo

echo "== scrittori paralleli"
worker() {
  w=$1; d=/mnt/par$w; mkdir -p $d; end=$(( $(cut -d. -f1 /proc/uptime) + 20 )); n=0
  while [ $(cut -d. -f1 /proc/uptime) -lt $end ]; do
    n=$((n+1)); k=$(( (n * 7 + w) % 190 )); c=$((1 + n % 12))
    dd if=/pat bs=4096 skip=$k count=$c of=$d/f$((n % 25)) 2>/dev/null
    want=$(dd if=/pat bs=4096 skip=$k count=$c 2>/dev/null | sha256sum)
    have=$(sha256sum < $d/f$((n % 25)))
    [ "$want" = "$have" ] || { echo "RILETTURA DIVERSA worker $w giro $n"; echo BAD > /tmp/bad; }
    case $((n % 5)) in 0) mv -f $d/f$((n % 25)) $d/g$((n % 7));; 1) rm -f $d/g$((n % 7));; 2) truncate -s $((n * 13 % 40000)) $d/f$(( (n+3) % 25 )) 2>/dev/null;; 3) mkdir -p $d/s$((n % 4)); ln -f $d/f$((n % 25)) $d/s$((n % 4))/l 2>/dev/null;; esac
  done
  echo "worker $w: $n giri"
}
for w in 1 2 3 4; do worker $w & done
( end=$(( $(cut -d. -f1 /proc/uptime) + 20 )); while [ $(cut -d. -f1 /proc/uptime) -lt $end ]; do sync; sleep 1; done ) &
wait
[ -e /tmp/bad ] && fail "letture diverse nei worker"
echo "== umount"; umount /mnt || fail umount
rmmod hyperfs || fail rmmod
dmesg | grep -iE 'BUG|WARNING|KASAN|lockdep|Oops|hyperfs|ABORT|possible' || true
RES=PASS

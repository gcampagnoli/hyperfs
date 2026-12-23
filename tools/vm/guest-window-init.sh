#!/bin/busybox sh
# Finestra adattiva: apprendimento e salvataggio, poi volume frammentato e quasi pieno (finestra che si dimezza).
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /ref; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev; mount -t tmpfs -o size=600m tmp /ref
echo 4 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; dmesg | grep hyperfs | tail; exit 1; }
P=/sys/module/hyperfs/parameters
drop() { sync; echo 3 > /proc/sys/vm/drop_caches; }
OFF=$(tr ' ' '\n' < /proc/cmdline | grep -c '^finestra=spenta$')
insmod /hyperfs.ko adaptive_window=$((1 - OFF)) && mount -t hyperfs /dev/vda /mnt || fail mount
dd if=/dev/urandom of=/ref/big bs=1M count=64 2>/dev/null
echo "== apprendimento"
for i in 1 2 3 4; do
  cp /ref/big /mnt/a$i || fail "scrittura a$i"; drop
  cmp /ref/big /mnt/a$i || fail "lettura a$i"
done
for i in 1 2 3 4; do drop; cmp /ref/big /mnt/a$i || fail "rilettura a$i"; done
# il valore si salva solo a esplorazione finita, che va fatta in un solo montaggio: servono circa 2,5 GiB
i=0; while [ $i -lt 44 ]; do cp /ref/big /mnt/w || fail "scrittura w"; sync; rm /mnt/w; sync; i=$((i+1)); done
umount /mnt || fail umount
dmesg | grep 'finestre salvate' | tail -1
mount -t hyperfs /dev/vda /mnt || fail rimontaggio
[ $OFF = 1 ] || dmesg | grep -q 'finestre caricate' || fail "finestre non ricaricate"
dmesg | grep 'finestre caricate' | tail -1
for i in 1 2 3 4; do cmp /ref/big /mnt/a$i || fail "a$i dopo il rimontaggio"; done
rm /mnt/a?; sync
echo "== frammentazione"
dd if=/dev/urandom of=/ref/s bs=4096 count=3 2>/dev/null
n=0; while cp /ref/s /mnt/s$n 2>/dev/null; do n=$((n+1)); [ $((n % 500)) = 0 ] && sync; done
sync; echo "file piccoli: $n"
i=0; while [ $i -lt $n ]; do rm -f /mnt/s$i; i=$((i+2)); done
sync
df -k /mnt | tail -1
echo 256 > $P/window_force
echo "== riempimento con finestra di 256 blocchi su buchi piccoli"
cat /ref/big /ref/big /ref/big /ref/big > /ref/huge
cat /ref/huge > /mnt/huge 2>/dev/null
sync
sz=$(stat -c %s /mnt/huge); echo "scritti $sz byte prima di ENOSPC"
df -k /mnt | tail -1
[ "$sz" -gt 1000000 ] || fail "scritto troppo poco"
drop; cmp -n $sz /ref/huge /mnt/huge || fail "contenuto di huge"
[ $OFF = 1 ] || dmesg | grep -q 'finestra di scrittura ridotta' || fail "la finestra non si e' mai ridotta"
echo "== riduzioni (blocchi di arrivo): $(dmesg | sed -n 's/.*ridotta da [0-9]* a \([0-9]*\) .*/\1/p' | sort -n | uniq -c | tr '\n' ' ')"
umount /mnt && mount -t hyperfs /dev/vda /mnt || fail rimontaggio2
cmp -n $sz /ref/huge /mnt/huge || fail "huge dopo il rimontaggio"
i=1; while [ $i -lt $n ]; do cmp -s /ref/s /mnt/s$i || fail "s$i"; i=$((i+2)); done
umount /mnt || fail umount-finale
dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|possible recursive|inconsistent lock|Oops|ABORT|CHECKSUM|sleeping function' && fail "messaggi del kernel inattesi"
RES=PASS

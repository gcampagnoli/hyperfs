#!/bin/busybox sh
# Cancellazione differita: a volume pieno, lo spazio di file appena cancellati deve essere subito
# riutilizzabile senza sync; poi smontaggio con la coda piena.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
insmod /hyperfs.ko lazy_delete=1 && mount -t hyperfs /dev/vda /mnt || fail mount
[ "$(cat /sys/module/hyperfs/parameters/lazy_delete)" = Y ] || fail "lazy_delete spento"
fill() { i=0; while dd if=/pat bs=64k count=4 of=/mnt/$1_$i 2>/dev/null; do i=$((i+1)); [ $i -gt 2000 ] && fail "mai ENOSPC"; done; rm -f /mnt/$1_$i; echo $i; }
n=$(fill a); echo "== riempito: $n file"
for giro in $(seq 1 40); do
  k=$(( (giro * 37) % (n - 8) ))
  for j in 0 1 2 3; do rm -f /mnt/a_$((k + j)); done
  for j in 0 1 2 3; do
    dd if=/pat bs=64k count=3 of=/mnt/a_$((k + j)) 2>/tmp/err || { cat /tmp/err; fail "giro $giro: ENOSPC con spazio appena liberato"; }
    cmp -n 196608 /mnt/a_$((k + j)) /pat || fail "giro $giro: dati diversi"
  done
done
echo "== 40 giri di riuso immediato superati"
# molti file piccoli cancellati e ricreati da 4 processi insieme
rm -f /mnt/a_*
w() { d=/mnt/w$1; mkdir -p $d; for r in $(seq 1 8); do for f in $(seq 1 150); do echo "$r $f" > $d/$f || echo KO > /tmp/bad; done; [ "$(cat $d/150)" = "$r 150" ] || echo KO > /tmp/bad; rm -f $d/*; done; }
for p in 1 2 3 4; do w $p & done; wait
[ -e /tmp/bad ] && fail "errori nei processi paralleli"
echo "== processi paralleli superati"
for f in $(seq 1 500); do echo x > /mnt/u$f; done; rm -f /mnt/u*
umount /mnt || fail umount
mount -t hyperfs /dev/vda /mnt || fail rimontaggio
[ "$(ls /mnt | grep -c '^u')" = 0 ] || fail "file cancellati ricomparsi"
umount /mnt && rmmod hyperfs || fail smontaggio
dmesg | grep -E 'BUG|WARNING:|KASAN|circular locking|recursive locking|inconsistent lock|Oops|ABORT|blocked for more' && exit 1
dmesg | grep -q 'recuperati .* inode orfani' && fail "lo smontaggio ha lasciato orfani"
RES=PASS

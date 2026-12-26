#!/bin/busybox sh
# Reflink: cloni di file PLAIN, piccoli (inline) e PACKED, parziali e nello stesso file, dedupe, snapshot, rimontaggio
# (i riferimenti ai blocchi si ricostruiscono), liberazione a volume pieno. Le copie di riferimento stanno in RAM.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /snap /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
drop() { sync; echo 3 > /proc/sys/vm/drop_caches; }
ctl() { /hyperfs-ctl /mnt "$@"; }
mnt() { mount -t hyperfs /dev/vda /mnt || fail "mount"; }
remount() { umount /mnt || fail umount; mnt; }
used() { sync; df -k /mnt | tail -1 | awk '{print $3}'; }
# ogni file di /tmp/ref deve essere uguale al file omonimo del volume
check() { drop; for f in /tmp/ref/*; do cmp $f /mnt/c/${f##*/} || fail "$1: ${f##*/} diverso"; done; echo "IDENTICI $1"; }
rnd() { dd if=/dev/urandom of=$1 bs=$2 count=$3 2>/dev/null; }

insmod /hyperfs.ko || fail insmod
mnt
mkdir /mnt/c /tmp/ref

echo "== clone intero, piccolo, parziale, stesso file"
rnd /mnt/c/a 64k 128; cp /mnt/c/a /tmp/ref/a
U0=$(used)
/fsops clone /mnt/c/a /mnt/c/b || fail "clone"; cp /tmp/ref/a /tmp/ref/b
U1=$(used); echo "INFO spazio del clone di 8 MiB: $((U1 - U0)) KiB"
[ $((U1 - U0)) -lt 1024 ] || fail "il clone occupa spazio come una copia"
echo "due righe" > /mnt/c/small; /fsops clone /mnt/c/small /mnt/c/small2 || fail "clone di un file piccolo"
cp /mnt/c/small /tmp/ref/small; cp /mnt/c/small /tmp/ref/small2
# parziale: dentro un file piu' grande, a cavallo di estensioni
rnd /mnt/c/p 4k 300; cp /mnt/c/p /tmp/ref/p
/fsops clone /mnt/c/a /mnt/c/p 40960 409600 81920 || fail "clone parziale"
dd if=/tmp/ref/a of=/tmp/ref/p bs=4k skip=10 seek=20 count=100 conv=notrunc 2>/dev/null
# coda non allineata oltre la fine
rnd /mnt/c/odd 1000 77; cp /mnt/c/odd /tmp/ref/odd
/fsops clone /mnt/c/odd /mnt/c/odd2 || fail "clone con coda"; cp /tmp/ref/odd /tmp/ref/odd2
# stesso file
/fsops clone /mnt/c/p /mnt/c/p 0 65536 1228800 || fail "clone nello stesso file"
dd if=/tmp/ref/p of=/tmp/p.head bs=64k count=1 2>/dev/null; cat /tmp/p.head >> /tmp/ref/p
# sorgente con buchi e preallocati
fallocate -l 1M /mnt/c/h; rnd /tmp/x 4k 4; dd if=/tmp/x of=/mnt/c/h bs=4k seek=40 conv=notrunc 2>/dev/null
cp /mnt/c/h /tmp/ref/h; rnd /mnt/c/h2 64k 16; /fsops clone /mnt/c/h /mnt/c/h2 || fail "clone con buchi"; cp /tmp/ref/h /tmp/ref/h2
check "dopo i cloni"

echo "== le scritture non passano da un file all'altro"
rnd /tmp/x 4k 16
for f in b p; do dd if=/tmp/x of=/mnt/c/$f bs=4k seek=33 conv=notrunc 2>/dev/null; dd if=/tmp/x of=/tmp/ref/$f bs=4k seek=33 conv=notrunc 2>/dev/null; done
check "dopo le scritture"

echo "== dedupe"
rnd /tmp/y 64k 32; cp /tmp/y /mnt/c/d1; cp /tmp/y /mnt/c/d2; cp /tmp/y /tmp/ref/d1; cp /tmp/y /tmp/ref/d2; sync
U0=$(used)
/fsops dedupe /mnt/c/d1 0 2097152 /mnt/c/d2 0 | grep -q '^uguali 2097152' || fail "dedupe"
U1=$(used); echo "INFO spazio liberato dal dedupe di 2 MiB: $((U0 - U1)) KiB"
[ $((U0 - U1)) -gt 1500 ] || fail "il dedupe non ha liberato spazio"
/fsops dedupe /mnt/c/d1 0 1048576 /mnt/c/a 0 | grep -q '^diversi' || fail "dedupe di dati diversi"
check "dopo il dedupe"

echo "== clone di un file PACKED"
i=0; while [ $i -lt 3000 ]; do echo "riga $i: testo ripetitivo che si comprime e si deduplica bene, $((i % 7))"; i=$((i + 1)); done > /tmp/txt
for i in 1 2 3 4 5 6 7 8; do cat /tmp/txt; done > /mnt/c/arc; cp /mnt/c/arc /tmp/ref/arc; sync
ctl pack /mnt/c/arc || fail pack
U0=$(used)
/fsops clone /mnt/c/arc /mnt/c/arc2 || fail "clone PACKED"; cp /tmp/ref/arc /tmp/ref/arc2
/fsops clone /mnt/c/arc /mnt/c/arc3 || fail "clone PACKED 2"; cp /tmp/ref/arc /tmp/ref/arc3
U1=$(used); echo "INFO spazio dei due cloni PACKED: $((U1 - U0)) KiB"
[ $((U1 - U0)) -lt 256 ] || fail "il clone PACKED ha ripristinato il file"
check "cloni PACKED"
echo modificato >> /mnt/c/arc2; echo modificato >> /tmp/ref/arc2
rm /mnt/c/arc /tmp/ref/arc
check "cloni PACKED dopo modifica e cancellazione"

echo "== snapshot"
ctl snap-create s1 || fail snap-create
mkdir /tmp/snapref; cp /tmp/ref/* /tmp/snapref/
rm /mnt/c/a /tmp/ref/a
/fsops clone /mnt/c/b /mnt/c/b2 || fail "clone dopo lo snapshot"; cp /tmp/ref/b /tmp/ref/b2
rnd /mnt/c/d1 4k 100; cp /mnt/c/d1 /tmp/ref/d1
check "dopo lo snapshot"
mount -t hyperfs -o snapshot=s1 /dev/vda /snap || fail "mount snapshot"
for f in /tmp/snapref/*; do cmp $f /snap/c/${f##*/} || fail "snapshot: ${f##*/}"; done
umount /snap

echo "== rimontaggio: i riferimenti si ricostruiscono"
remount; check "dopo il rimontaggio"
ctl snap-delete s1 || fail snap-delete
check "dopo snap-delete"
rm /mnt/c/d1 /tmp/ref/d1; rm /mnt/c/b /tmp/ref/b
remount

echo "== volume pieno: i blocchi condivisi non si riusano finche' serve un file"
dd if=/dev/urandom of=/mnt/fill bs=64k 2>/dev/null; sync
dd if=/dev/urandom of=/mnt/fill2 bs=4k 2>/dev/null; sync
check "a volume pieno"
/fsops clone /mnt/c/b2 /mnt/c/b3 || fail "clone a volume quasi pieno"; cp /tmp/ref/b2 /tmp/ref/b3
rm /mnt/fill /mnt/fill2; sync
dd if=/dev/urandom of=/mnt/fill bs=64k 2>/dev/null; sync
check "dopo aver riscritto lo spazio libero"
rm /mnt/fill; rm /mnt/c/b2 /tmp/ref/b2; sync
dd if=/dev/urandom of=/mnt/fill bs=64k 2>/dev/null; sync
check "dopo la cancellazione dell'originale"
rm /mnt/fill
remount; check "fine"
# le copie di riferimento tornano sul volume per l'esportazione sull'host
mkdir /mnt/ref; cp /tmp/ref/* /mnt/ref/
sync
dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|possible recursive|inconsistent lock|Oops|hung task|CHECKSUM' && fail "messaggi del kernel inattesi"
umount /mnt
RES=PASS

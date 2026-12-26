#!/bin/busybox sh
# Scrittura parziale nei file PACKED: la base resta nei chunk, si scrivono solo i blocchi toccati. Riletture, mmap,
# O_DIRECT, allungamenti, snapshot, rimontaggio, ripristino completo, clone, nuova archiviazione. Riferimenti in RAM.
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
# 16 MiB che si comprimono bene (righe diverse fra loro)
i=0; while [ $i -lt 4000 ]; do echo "riga $i: testo ripetitivo che si comprime bene, $((i % 7))"; i=$((i + 1)); done > /tmp/txt
i=0; while [ $i -lt 48 ]; do echo "parte $i"; cat /tmp/txt; i=$((i + 1)); done > /tmp/base
for f in a b c d e t; do cp /tmp/base /mnt/c/$f; cp /tmp/base /tmp/ref/$f; done; sync
for f in a b c d e t; do ctl pack /mnt/c/$f >/dev/null || fail "pack $f"; done; sync
check "archiviati"

echo "== una scrittura piccola costa poco"
U0=$(used)
echo X | dd of=/mnt/c/a bs=1 seek=5000000 conv=notrunc 2>/dev/null; echo X | dd of=/tmp/ref/a bs=1 seek=5000000 conv=notrunc 2>/dev/null
echo coda >> /mnt/c/a; echo coda >> /tmp/ref/a
U1=$(used); echo "INFO spazio per due scritture in un file di $(( $(stat -c %s /tmp/base) / 1024 )) KiB: $((U1 - U0)) KiB"
[ $((U1 - U0)) -lt 256 ] || fail "la scrittura ha ripristinato il file"
check "dopo la prima scrittura"

echo "== scritture casuali (buffered, mmap, O_DIRECT, allungamenti)"
for s in 1 2 3; do /fsops mutate /mnt/c/b /tmp/ref/b $s 60 || fail "mutate b $s"; check "giro $s"; done
/fsops mutate /mnt/c/c /tmp/ref/c 7 150 || fail "mutate c"
/fsops mutate /mnt/c/d /tmp/ref/d 8 40 || fail "mutate d"
/fsops mutate /mnt/c/e /tmp/ref/e 9 40 || fail "mutate e"
check "prima dello snapshot"

echo "== snapshot e rimontaggio"
ctl snap-create s1 || fail snap-create
mkdir /tmp/snapref; cp /tmp/ref/* /tmp/snapref/
/fsops mutate /mnt/c/c /tmp/ref/c 10 80 || fail "mutate dopo lo snapshot"
remount; check "dopo il rimontaggio"
mount -t hyperfs -o snapshot=s1 /dev/vda /snap || fail "mount snapshot"
for f in /tmp/snapref/*; do cmp $f /snap/c/${f##*/} || fail "snapshot: ${f##*/}"; done
umount /snap
ctl snap-delete s1 || fail snap-delete

echo "== ripristino, accorciamento, clone, nuova archiviazione, cancellazione"
ctl unpack /mnt/c/d >/dev/null || fail "unpack di un file con base"
truncate -s 100000 /mnt/c/e && truncate -s 100000 /tmp/ref/e || fail "accorciamento"
truncate -s 17000000 /mnt/c/t; truncate -s 17000000 /tmp/ref/t
check "ripristinati"
/fsops clone /mnt/c/b /mnt/c/b2 || fail "clone di un file con base"; cp /tmp/ref/b /tmp/ref/b2
ctl pack /mnt/c/c > /tmp/o 2>&1 || { cat /tmp/o; echo "== dettaglio"; fail "nuova archiviazione"; }
/fsops mutate /mnt/c/c /tmp/ref/c 11 30 || fail "mutate dopo la nuova archiviazione"
echo nuovo > /mnt/c/a; echo nuovo > /tmp/ref/a
remount; check "fine"
rm /mnt/c/b2 /tmp/ref/b2
# resta un file con base (c) per fsck ed esportazione sull'host
mkdir /mnt/ref; cp /tmp/ref/* /mnt/ref/
sync
dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|possible recursive|inconsistent lock|Oops|hung task|CHECKSUM' && fail "messaggi del kernel inattesi"
umount /mnt
RES=PASS

#!/bin/busybox sh
# ACL POSIX, fallocate, O_DIRECT, handle NFS, ridimensionamento a caldo. Lo stesso carico casuale (stesso seme) gira
# sull'host: l'immagine esportata si confronta byte per byte.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
printf 'root:x:0:0::/:/bin/sh\nu1:x:1000:1000::/:/bin/sh\nu2:x:1001:1001::/:/bin/sh\n' > /etc/passwd
printf 'root:x:0:\ng1:x:1000:\ng2:x:1001:\n' > /etc/group
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
drop() { sync; echo 3 > /proc/sys/vm/drop_caches; }
ctl() { /hyperfs-ctl /mnt "$@"; }
mnt() { mount -t hyperfs /dev/vda /mnt || fail "mount"; }
remount() { umount /mnt || fail umount; mnt; }

insmod /hyperfs.ko || fail insmod
mnt

echo "== carico casuale: fallocate, O_DIRECT, mmap, truncate"
for s in 1 2 3; do mkdir /mnt/r$s; /fsops run /mnt/r$s $s $OPS || fail "carico $s"; done

echo "== ACL POSIX"
mkdir /mnt/acl && chmod 755 /mnt/acl
echo segreto > /mnt/acl/f && chmod 600 /mnt/acl/f
/fsops as 1000 1000 cat /mnt/acl/f 2>/dev/null && fail "letto senza permesso"
setfacl -m u:1000:r /mnt/acl/f || fail setfacl
[ "$(/fsops as 1000 1000 cat /mnt/acl/f)" = segreto ] || fail "l'ACL utente non vale"
/fsops as 1001 1001 cat /mnt/acl/f 2>/dev/null && fail "letto da un altro utente"
setfacl -d -m u:1001:rwx,g:1000:rx,o::- /mnt/acl || fail "setfacl default"
( umask 077; mkdir /mnt/acl/d; echo ereditato > /mnt/acl/d/g; mknod /mnt/acl/d/p p; ln -s g /mnt/acl/d/l )
getfacl -n /mnt/acl/d/g | grep -q 'user:1001:rwx' || fail "ACL non ereditata dal file"
getfacl -n /mnt/acl/d | grep -q 'default:user:1001:rwx' || fail "ACL di default non ereditata dalla cartella"
[ "$(/fsops as 1001 1001 cat /mnt/acl/d/g)" = ereditato ] || fail "l'ACL ereditata non vale"
/fsops as 1002 1002 cat /mnt/acl/d/g 2>/dev/null && fail "other doveva essere negato"
chmod 600 /mnt/acl/d/g
getfacl -n /mnt/acl/d/g | grep -q '^mask::---' || fail "chmod non ha aggiornato la maschera"
/fsops as 1001 1001 cat /mnt/acl/d/g 2>/dev/null && fail "dopo chmod 600 l'utente con ACL legge ancora"
getfattr_names() { getfacl -n -R -p /mnt/acl; }
getfattr_names > /tmp/acl.before
drop; remount
getfattr_names > /tmp/acl.after
cmp /tmp/acl.before /tmp/acl.after || { diff /tmp/acl.before /tmp/acl.after; fail "ACL diverse dopo il rimontaggio"; }
[ "$(/fsops as 1000 1000 cat /mnt/acl/f)" = segreto ] || fail "ACL persa dopo il rimontaggio"
setfacl -b /mnt/acl/f || fail "setfacl -b"
/fsops as 1000 1000 cat /mnt/acl/f 2>/dev/null && fail "l'ACL tolta vale ancora"

echo "== handle (esportazione)"
mkdir -p /mnt/h/a/b/c && echo profondo > /mnt/h/a/b/c/file
/fsops handle-save /tmp/handles /mnt/h/a/b/c/file /mnt/h/a/b/c /mnt/h/a || fail handle-save
drop; remount
/fsops handle-open /mnt /tmp/handles > /tmp/hout; cat /tmp/hout
grep -q 'file profondo$' /tmp/hout || fail "handle del file"
grep -q 'cartella /mnt/h/a/b/c$' /tmp/hout || fail "handle della cartella profonda (get_parent)"
grep -q 'cartella /mnt/h/a$' /tmp/hout || fail "handle della cartella"
# dopo la tabella dei genitori: spostare e ricreare
mkdir /mnt/h/z; mv /mnt/h/a/b /mnt/h/z/b2
drop
/fsops handle-open /mnt /tmp/handles > /tmp/hout; cat /tmp/hout
grep -q 'cartella /mnt/h/z/b2/c$' /tmp/hout || fail "handle dopo lo spostamento"
rm -r /mnt/h/z/b2; drop
/fsops handle-open /mnt /tmp/handles > /tmp/hout; cat /tmp/hout
[ "$(grep -c ESTALE /tmp/hout)" = 2 ] || fail "gli handle cancellati devono dare ESTALE"

echo "== preallocazione a volume pieno"
fallocate -l 16M /mnt/pre || fail fallocate
dd if=/dev/zero of=/mnt/fill bs=1M 2>/dev/null; sync
dd if=/dev/urandom of=/mnt/fill2 bs=4k 2>/dev/null; sync
dd if=/dev/urandom of=/tmp/pre.data bs=1M count=16 2>/dev/null
dd if=/tmp/pre.data of=/mnt/pre bs=64k conv=notrunc,fsync || fail "scrittura nei blocchi preallocati a volume pieno"
drop
cmp /tmp/pre.data /mnt/pre || fail "contenuto preallocato diverso"
rm /mnt/fill /mnt/fill2 /mnt/pre; sync
fallocate -l 4096M /mnt/troppo 2>/dev/null && fail "preallocazione oltre il volume"
rm -f /mnt/troppo; sync

echo "== ridimensionamento a caldo"
ctl info | head -1
ctl resize || fail "crescita"
ctl resize $SHRINK_MB || fail "riduzione subito dopo la crescita (coda libera)"
ctl info | head -1
ctl resize || fail "seconda crescita"
# piu' dati di quanti ne stessero prima
dd if=/dev/urandom of=/tmp/big bs=1M count=48 2>/dev/null
for i in 1 2 3 4; do cp /tmp/big /mnt/big$i || fail "scrittura dopo la crescita"; done
sync
ctl info | head -1
ctl resize 8 && fail "riduzione sotto i dati accettata"
ctl resize $SHRINK_MB && fail "riduzione con dati in coda accettata"
drop; remount
for i in 1 2 3 4; do cmp /tmp/big /mnt/big$i || fail "contenuto dopo il ridimensionamento"; done
rm /mnt/big*; sync
sync
dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|possible recursive|inconsistent lock|Oops|hung task|CHECKSUM' && fail "messaggi del kernel inattesi"
umount /mnt
RES=PASS

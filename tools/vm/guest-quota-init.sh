#!/bin/busybox sh
# Quote utenti/gruppi: limiti hard e soft (con grazia), write/mmap non privilegiate, truncate, rm, chown, rimontaggio.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
chmod 1777 /tmp
printf 'root:x:0:0::/:/bin/sh\nu1:x:1000:100::/tmp:/bin/sh\nu2:x:1001:100::/tmp:/bin/sh\n' > /etc/passwd
printf 'root:x:0:\nstaff:x:100:\nother:x:200:u1\n' > /etc/group
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
as() { u=$1; shift; su -s /bin/sh $u -c "$*"; }
get() { /hyperfs-ctl /mnt quota-get $1 $2; }
used_b() { get $1 $2 | sed -n 's/.*: blocchi \([0-9]*\) .*/\1/p'; }
used_i() { get $1 $2 | sed -n 's/.*, inode \([0-9]*\) .*/\1/p'; }
insmod /hyperfs.ko quota_grace_s=3 && mount -t hyperfs /dev/vda /mnt || fail mount
mkdir /mnt/s; chmod 777 /mnt/s
echo "PASSO 1: uso contato senza limiti (100 KiB e 3 file di u1)"
as u1 "dd if=/dev/zero of=/mnt/s/a bs=4096 count=25 2>/dev/null; touch /mnt/s/b /mnt/s/c"
echo "STAT u1: $(get user 1000)"
[ "$(used_b user 1000)" = 25 ] && [ "$(used_i user 1000)" = 3 ] || fail "uso di u1 errato"
[ "$(used_b group 100)" = 25 ] && [ "$(used_i group 100)" = 3 ] || fail "uso del gruppo errato"
echo "PASSO 2: limite hard di blocchi (utente 1000: 50)"
/hyperfs-ctl /mnt quota-set user 1000 0 50 0 0 || fail quota-set
as u1 "dd if=/dev/urandom of=/mnt/s/big bs=4096 count=100 2>/tmp/e1"; grep -qi "quota" /tmp/e1 || fail "atteso EDQUOT: $(cat /tmp/e1)"
[ "$(used_b user 1000)" = 50 ] || fail "uso oltre il limite: $(used_b user 1000)"
[ "$(stat -c %s /mnt/s/big)" = $((25*4096)) ] || fail "scritti $(stat -c %s /mnt/s/big) byte invece di 25 blocchi"
echo "STAT dopo EDQUOT: $(get user 1000)"
as u1 "dd if=/dev/zero of=/mnt/s/a bs=4096 count=25 conv=notrunc 2>/dev/null" || fail "riscrittura in posto rifiutata"
as u1 "truncate -s 1000000 /mnt/s/b" 2>/dev/null && fail "truncate oltre il limite accettato"
[ "$(used_b user 1000)" = 50 ] || fail "addebito sbagliato dopo truncate rifiutato"
echo "PASSO 3: cancellare e troncare restituiscono"
rm /mnt/s/big; sync; [ "$(used_b user 1000)" = 25 ] || fail "rm non restituisce: $(used_b user 1000)"
: > /mnt/s/a; [ "$(used_b user 1000)" = 0 ] || fail "truncate non restituisce"
[ "$(used_i user 1000)" = 3 ] || fail "inode: $(used_i user 1000)"
echo "PASSO 4: limite di inode (u2: 3)"
/hyperfs-ctl /mnt quota-set user 1001 0 0 0 3 || fail quota-set
as u2 "touch /mnt/s/x1 /mnt/s/x2 /mnt/s/x3"; as u2 "touch /mnt/s/x4" 2>/tmp/e2 && fail "quarto inode accettato"
grep -qi "quota" /tmp/e2 || fail "atteso EDQUOT inode: $(cat /tmp/e2)"
as u2 "mkdir /mnt/s/xd" 2>/dev/null && fail "mkdir oltre il limite accettata"
rm /mnt/s/x3; as u2 "touch /mnt/s/x4" || fail "dopo rm un inode deve essere disponibile"
echo "PASSO 5: limite di gruppo (staff: 40 blocchi), comune a u1 e u2"
/hyperfs-ctl /mnt quota-set user 1001 0 0 0 0; /hyperfs-ctl /mnt quota-set user 1000 0 0 0 0
/hyperfs-ctl /mnt quota-set group 100 0 40 0 0 || fail quota-set
as u1 "dd if=/dev/zero of=/mnt/s/g1 bs=4096 count=30 2>/dev/null" || fail "g1"
as u2 "dd if=/dev/zero of=/mnt/s/g2 bs=4096 count=30 2>/tmp/e3"; grep -qi quota /tmp/e3 || fail "il gruppo doveva rifiutare"
[ "$(used_b group 100)" = 40 ] || fail "uso del gruppo $(used_b group 100)"
[ "$(used_b user 1001)" = 10 ] || fail "u2 addebitato $(used_b user 1001)"
echo "PASSO 6: chown/chgrp trasferiscono, e rispettano il limite del destinatario"
rm /mnt/s/g2
/hyperfs-ctl /mnt quota-set user 1001 0 10 0 0
as u1 "dd if=/dev/zero of=/mnt/s/mine bs=4096 count=8 2>/dev/null" || fail mine
/hyperfs-ctl /mnt quota-set group 200 0 5 0 0
as u1 "chgrp 200 /mnt/s/mine" 2>/tmp/e4 && fail "chgrp oltre il limite del gruppo destinatario accettato"
grep -qi quota /tmp/e4 || fail "atteso EDQUOT su chgrp: $(cat /tmp/e4)"
[ "$(stat -c %g /mnt/s/mine)" = 100 ] || fail "il gruppo e' cambiato nonostante il rifiuto"
rm /mnt/s/mine; /hyperfs-ctl /mnt quota-set group 200 0 0 0 0
chown 1001 /mnt/s/g1 || fail "chown di root"
[ "$(used_b user 1001)" = 30 ] || fail "root deve poter fare chown oltre il limite: $(used_b user 1001)"
[ "$(used_b user 1000)" = 0 ] || fail "u1 doveva restituire i blocchi: $(used_b user 1000)"
chgrp 200 /mnt/s/g1; [ "$(used_b group 200)" = 30 ] && [ "$(used_b group 100)" = 0 ] || fail "chgrp non trasferisce: $(used_b group 200)/$(used_b group 100)"
[ "$(used_b user 1001)" = 30 ] || fail "chgrp non deve toccare l'utente"
echo "PASSO 7: limite soft con grazia di 3 s"
/hyperfs-ctl /mnt quota-set user 1000 10 0 0 0; /hyperfs-ctl /mnt quota-set group 100 0 0 0 0
as u1 "dd if=/dev/zero of=/mnt/s/s1 bs=4096 count=20 2>/dev/null" || fail "oltre il soft entro la grazia si deve poter scrivere"
get user 1000 | sed 's/^/STAT /'; get user 1000 | grep -q "OLTRE IL SOFT" || fail "soft non segnalato"
sleep 4
as u1 "dd if=/dev/zero of=/mnt/s/s2 bs=4096 count=1 2>/tmp/e5"; grep -qi quota /tmp/e5 || fail "grazia scaduta: atteso EDQUOT"
rm /mnt/s/s1 /mnt/s/s2; as u1 "dd if=/dev/zero of=/mnt/s/s3 bs=4096 count=5 2>/dev/null" || fail "tornati sotto il soft si scrive"
echo "PASSO 8: privilegi"
as u1 "/hyperfs-ctl /mnt quota-set user 1000 0 0 0 0" 2>/dev/null && fail "un utente ha cambiato le quote"
as u1 "/hyperfs-ctl /mnt quota-get user 1000" >/dev/null || fail "un utente deve vedere le proprie"
as u1 "/hyperfs-ctl /mnt quota-get user 1001" >/dev/null 2>&1 && fail "un utente ha visto le quote altrui"
as u1 "/hyperfs-ctl /mnt quota-report" >/dev/null 2>&1 && fail "report non riservato"
echo "PASSO 9: rimontaggio: limiti persistiti e uso ricalcolato identico"
/hyperfs-ctl /mnt quota-set user 1000 0 500 0 100; /hyperfs-ctl /mnt quota-set group 100 0 1000 0 0
sync; /hyperfs-ctl /mnt quota-report > /tmp/r1; sed 's/^/STAT /' /tmp/r1
umount /mnt || fail umount; mount -t hyperfs /dev/vda /mnt || fail remount
/hyperfs-ctl /mnt quota-report > /tmp/r2
cmp /tmp/r1 /tmp/r2 || { sed 's/^/STAT dopo: /' /tmp/r2; fail "quote diverse dopo il rimontaggio"; }
echo "PASSO 10: file aperto e cancellato conta finche' e' aperto"
as u1 "exec 3>/mnt/s/o; dd if=/dev/zero bs=4096 count=10 >&3 2>/dev/null; rm /mnt/s/o; /hyperfs-ctl /mnt quota-get user 1000" > /tmp/o1
sed 's/^/STAT /' /tmp/o1; grep -q "blocchi 15 " /tmp/o1 || fail "file aperto e cancellato non contato"
sync; [ "$(used_b user 1000)" = 5 ] || fail "dopo la chiusura i blocchi tornano: $(used_b user 1000)"
umount /mnt || fail umount
RES=PASS

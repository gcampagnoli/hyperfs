#!/bin/busybox sh
# F7: hyperfsd con archive=apply / restore=apply sulla foglia PACKED.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp/ref; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
leaf() { /hyperfs-ctl /mnt stats "$1" | sed -n 's/.*foglia \([0-9]*\).*/\1/p'; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount

mkdir -p /mnt/Maildir/cur
i=0; while [ $i -lt 40 ]; do
  { echo "Return-Path: <u$i@example.org>"; echo "Subject: prova $i"; echo; n=0; while [ $n -lt 60 ]; do echo "riga $n del messaggio $i con un po' di testo ripetuto per riempire la posta"; n=$((n+1)); done; head -c 300 /dev/urandom | od -An -tx1; } > /mnt/Maildir/cur/m$i
  cp /mnt/Maildir/cur/m$i /tmp/ref/m$i
  i=$((i+1))
done
{ printf 'SQLite format 3\000'; head -c 20000 /dev/zero; } > /mnt/db.sqlite; cp /mnt/db.sqlite /tmp/ref/db
{ printf '\377\330\377\340'; head -c 60000 /dev/urandom; } > /mnt/foto.jpg; cp /mnt/foto.jpg /tmp/ref/foto
head -c 100000 /dev/urandom > /mnt/blob.bin; cp /mnt/blob.bin /tmp/ref/blob
head -c 30000 /bin/busybox > /mnt/dati.ldb; cp /mnt/dati.ldb /tmp/ref/ldb
cp /hyperfs-ctltest /mnt/prog; chmod 755 /mnt/prog; cp /mnt/prog /tmp/ref/prog
sync
/hyperfs-ctl /mnt info | tail -1

/hyperfsd run /mnt --period 1 --run-for 24 --idle-hours 0.00083 --max-mem 200 --numa auto --restore-hits 2 --window 4 --min-size 100 \
  --archive apply --restore apply --groups sim --launch off --compact apply --compact-min-dead 5 --state /tmp/state > /tmp/d.log 2>&1 &
DPID=$!
sleep 7                       # i file inattivi vengono archiviati
/hyperfs-ctl /mnt info | tail -1
[ "$(leaf /mnt/Maildir/cur/m0)" = 2 ] && [ "$(leaf /mnt/Maildir/cur/m1)" = 2 ] || fail "m0/m1 non archiviati prima delle prove"
echo "scrittura su m1 (file archiviato): il kernel lo riporta PLAIN"
echo "riga aggiunta" >> /mnt/Maildir/cur/m1; echo "riga aggiunta" >> /tmp/ref/m1
[ "$(leaf /mnt/Maildir/cur/m1)" = 0 ] || fail "m1 scritto dovrebbe essere PLAIN subito"
echo "letture di m0 in periodi diversi: il demone lo ripristina"
n=0; while [ $n -lt 5 ]; do cat /mnt/Maildir/cur/m0 > /dev/null; sleep 1.3; [ "$(leaf /mnt/Maildir/cur/m0)" = 0 ] && break; n=$((n+1)); done
[ "$(leaf /mnt/Maildir/cur/m0)" = 0 ] || fail "m0 non e' stato ripristinato dal demone"
echo "cancellazione di 15 messaggi archiviati: il demone compatta i segmenti"
n=15; while [ $n -lt 30 ]; do rm -f /mnt/Maildir/cur/m$n /tmp/ref/m$n; n=$((n+1)); done
echo "m0 ripristinato; ora si lascia il demone libero di riarchiviare (isteresi)"
sleep 5
wait $DPID; DRC=$?; echo "demone uscito con $DRC"
sed 's/^/D| /' /tmp/d.log | cut -c1-200
[ $DRC = 0 ] || fail "il demone e' uscito con $DRC"
/hyperfs-ctl /mnt info | tail -1
packed=0; plain=0
for i in $(seq 0 14); do if [ "$(leaf /mnt/Maildir/cur/m$i)" = 2 ]; then packed=$((packed+1)); else plain=$((plain+1)); fi; done
echo "PACKED=$packed PLAIN=$plain"
[ "$packed" -ge 10 ] || fail "troppo pochi file archiviati dal demone ($packed)"
[ "$(leaf /mnt/db.sqlite)" != 2 ] || fail "il database e' stato archiviato"
[ "$(leaf /mnt/prog)" = 2 ] || fail "l'eseguibile inattivo doveva essere archiviato (politica: tutto tranne database e incomprimibili)"
[ "$(leaf /mnt/foto.jpg)" != 2 ] || fail "il file JPEG (incomprimibile) e' stato archiviato"
[ "$(leaf /mnt/blob.bin)" != 2 ] || fail "il file casuale (incomprimibile per campionamento) e' stato archiviato"
[ "$(leaf /mnt/dati.ldb)" != 2 ] || fail "il database (.ldb) e' stato archiviato"
grep -q "COMPATTATO" /tmp/d.log || fail "il demone non ha compattato dopo le cancellazioni"
grep -q "incomprimibile" /tmp/d.log || fail "il demone non ha segnalato l'incomprimibile"
grep -q "non riuscito" /tmp/d.log && fail "operazione del demone non riuscita: $(grep 'non riuscito' /tmp/d.log | head -2)"
echo 3 > /proc/sys/vm/drop_caches
for i in $(seq 0 14) $(seq 30 39); do cmp /mnt/Maildir/cur/m$i /tmp/ref/m$i || fail "m$i diverso dal riferimento"; done
cmp /mnt/db.sqlite /tmp/ref/db || fail "db diverso"; cmp /mnt/prog /tmp/ref/prog || fail "prog diverso"; cmp /mnt/foto.jpg /tmp/ref/foto || fail "foto diversa"; cmp /mnt/blob.bin /tmp/ref/blob || fail blob; cmp /mnt/dati.ldb /tmp/ref/ldb || fail ldb
sync; umount /mnt || fail umount
mount -t hyperfs /dev/vda /mnt || fail remount
for i in $(seq 0 14) $(seq 30 39); do cmp /mnt/Maildir/cur/m$i /tmp/ref/m$i || fail "m$i diverso dopo il rimontaggio"; done
umount /mnt || fail umount2
dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|possible recursive|inconsistent lock|Oops|ABORT|CHECKSUM' && fail "messaggi del kernel inattesi"
RES=PASS

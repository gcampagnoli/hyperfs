#!/bin/busybox sh
# Prenotazione dello spazio: a volume pieno write()/mmap devono fallire subito, e cio' che e' stato accettato deve arrivare su disco.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
resv() { /hyperfs-ctl /mnt info | sed -n 's/^prenotati per pagine sporche: \([0-9]*\) blocchi; scritture rifiutate per spazio: \([0-9]*\)/\'$1'/p'; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
head -c 48000000 /dev/urandom > /tmp/pat
echo "PASSO 1: scrittura bufferizzata oltre la capacita' (volume ~24 MiB, dati 48 MB)"
dd if=/tmp/pat of=/mnt/big bs=65536 2>/tmp/dd.err; echo "dd rc=$?"; tail -2 /tmp/dd.err | sed 's/^/INFO /'
S=$(stat -c %s /mnt/big); echo "STAT accettati=$S byte"
grep -qi "space" /tmp/dd.err || fail "dd non ha ricevuto ENOSPC: i dati sono stati accettati senza spazio"
sync || fail "sync fallita: dati accettati e poi persi"
echo "STAT dopo sync: prenotati=$(resv 1) rifiutate=$(resv 2)"
[ "$(resv 1)" -eq 0 ] || fail "prenotazioni rimaste dopo sync: $(resv 1)"
head -c $S /tmp/pat > /tmp/p1; cmp /tmp/p1 /mnt/big || fail "contenuto accettato diverso dal scritto"
echo "CONTENUTO_IDENTICO passo1 ($S byte)"
dmesg | grep -iE "hyperfs.*(errore|abort|ENOSPC)" | head -3 | sed 's/^/DMESG /'
echo "PASSO 2: riscrittura in posto a volume pieno (COW: serve un blocco nuovo per pagina)"
dd if=/dev/urandom of=/tmp/new bs=65536 count=64 2>/dev/null
dd if=/tmp/new of=/mnt/big bs=65536 conv=notrunc 2>/tmp/dd2.err; echo "dd rc=$?"
sync || fail "sync fallita dopo riscrittura"
echo "STAT dopo riscrittura: prenotati=$(resv 1)"
[ "$(resv 1)" -eq 0 ] || fail "prenotazioni rimaste"
cmp -n 4194304 /tmp/new /mnt/big >/dev/null 2>&1 && echo "INFO riscrittura completa" || { head -c 4194304 /mnt/big | cmp - /tmp/new >/dev/null 2>&1 && echo "INFO riscrittura completa" || echo "INFO riscrittura parziale (ENOSPC a meta')"; }
echo "PASSO 3: pagine sporche cancellate prima del writeback liberano la prenotazione"
rm -f /mnt/big; sync
dd if=/tmp/pat of=/mnt/tmp1 bs=65536 count=40 2>/dev/null; echo "STAT con 2.5 MB sporchi: prenotati=$(resv 1)"
rm -f /mnt/tmp1; echo "STAT dopo rm senza sync: prenotati=$(resv 1)"
[ "$(resv 1)" -eq 0 ] || fail "prenotazione non rilasciata da unlink"
dd if=/tmp/pat of=/mnt/tmp2 bs=65536 count=40 2>/dev/null; : > /mnt/tmp2; echo "STAT dopo troncamento a 0: prenotati=$(resv 1)"
[ "$(resv 1)" -eq 0 ] || fail "prenotazione non rilasciata da truncate"
rm -f /mnt/tmp2; sync
echo "PASSO 4: quattro scrittori concorrenti fino a riempire"
for i in 1 2 3 4; do ( dd if=/tmp/pat of=/mnt/w$i bs=65536 2>/dev/null ) & done; wait
sync || fail "sync fallita dopo scrittori concorrenti"
for i in 1 2 3 4; do S=$(stat -c %s /mnt/w$i); head -c $S /tmp/pat > /tmp/p1; cmp /tmp/p1 /mnt/w$i || fail "w$i diverso"; echo "STAT w$i=$S"; done
echo "CONTENUTO_IDENTICO passo4; prenotati=$(resv 1)"
[ "$(resv 1)" -eq 0 ] || fail "prenotazioni rimaste dopo i concorrenti"
rm -f /mnt/w?; sync
echo "PASSO 5: scritture via mmap a volume pieno (SIGBUS invece di perdita)"
rm -f /mnt/sparso; truncate -s 32M /mnt/sparso || fail "truncate"; sync
dd if=/tmp/pat of=/mnt/fill bs=65536 count=300 2>/dev/null; sync
/hyperfs-ctl /mnt mmaptouch /mnt/sparso 33554432 | tee /tmp/mm.out | sed 's/^/INFO /'
grep -q "msync ok" /tmp/mm.out || fail "msync fallita"
BUS=$(sed -n 's/.*SIGBUS \([0-9]*\).*/\1/p' /tmp/mm.out); OKP=$(sed -n 's/pagine scritte \([0-9]*\),.*/\1/p' /tmp/mm.out)
[ "$BUS" -gt 0 ] && [ "$OKP" -gt 0 ] || fail "atteso un volume quasi pieno: alcune pagine accettate (ok=$OKP) e alcune SIGBUS (bus=$BUS)"
sync || fail "sync fallita dopo mmap"
echo "STAT prenotati dopo mmap=$(resv 1)"; [ "$(resv 1)" -eq 0 ] || fail "prenotazioni rimaste dopo mmap"
umount /mnt && mount -t hyperfs /dev/vda /mnt || fail remount
GOOD=$(/hyperfs-ctl /mnt mmapverify /mnt/sparso 33554432 | sed -n 's/.* \([0-9]*\)$/\1/p'); echo "STAT dopo rimontaggio: pagine accettate=$OKP pagine presenti=$GOOD"
[ "$GOOD" -eq "$OKP" ] || fail "pagine accettate via mmap perse: $OKP accettate, $GOOD presenti"
rm -f /mnt/fill /mnt/sparso; sync
echo "PASSO 6: dopo aver liberato, si scrive di nuovo normalmente"
dd if=/tmp/pat of=/mnt/ok bs=65536 count=64 2>/dev/null || fail "scrittura dopo liberazione"
sync; head -c 4194304 /tmp/pat > /tmp/p1; cmp /tmp/p1 /mnt/ok || fail "contenuto"; echo "CONTENUTO_IDENTICO passo6"
umount /mnt || fail umount
RES=PASS

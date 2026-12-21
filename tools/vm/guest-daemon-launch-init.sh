#!/bin/busybox sh
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount

# dati: posta (da archiviare in simulazione), un database (mai), il programma (aree di lancio)
mkdir -p /mnt/Maildir/cur
i=0; while [ $i -lt 40 ]; do
  if [ $((i % 2)) = 0 ]; then H="List-Id: <alfa.example.org>"; X="X-Mailer: Alfa 1.0 per la lista di prova"; else H="X-Fattura: beta.example.org"; X="X-Mailer: Beta 2.0 sistema di fatturazione"; fi
  { echo "Return-Path: <u$i@example.org>"; echo "$H"; echo "$X"; echo "Subject: prova $i"; echo; head -c 400 /dev/urandom | od -An -tx1; n=0; while [ $n -lt 20 ]; do echo "riga $n del messaggio $i con un po' di testo ripetuto per riempire"; n=$((n+1)); done; } > /mnt/Maildir/cur/m$i
  i=$((i+1))
done
{ printf 'SQLite format 3\000'; head -c 8000 /dev/zero; } > /mnt/db.sqlite
cp /hyperfs-ctltest /mnt/prog; chmod 755 /mnt/prog
head -c 1638400 /dev/urandom > /mnt/data       # 400 pagine che l'"applicazione" legge in ordine sparso
sync
# file archiviati PRIMA dell'avvio del demone: il lancio ripetuto deve riportarli PLAIN e poi ridisporli
leaf() { /hyperfs-ctl /mnt stats "$1" | sed -n 's/.*foglia \([0-9]*\).*/\1/p'; }
/hyperfs-ctl /mnt pack /mnt/prog || fail "pack prog"
/hyperfs-ctl /mnt pack /mnt/data || fail "pack data"
[ "$(leaf /mnt/prog)" = 2 ] && [ "$(leaf /mnt/data)" = 2 ] || fail "prog/data dovevano essere PACKED"
/mnt/prog x --noop || fail "prog non parte da PACKED"
/hyperfs-ctl /mnt drop-cache /mnt/prog
echo "prog e data archiviati (PACKED)"
ORIG=$(sha256sum < /mnt/prog); DATA=$(sha256sum < /mnt/data)
echo "programma: $(wc -c < /mnt/prog) byte"

/hyperfsd run /mnt --period 1 --run-for 45 --idle-periods 3 --window 4 --min-size 100 --restore-hits 1000 \
  --archive apply --restore apply --launch apply --min-launches 3 --state /tmp/state > /tmp/d.log 2>&1 &
DPID=$!
sleep 2
n=0; while [ $n -lt 5 ]; do
  /hyperfs-ctl /mnt drop-cache /mnt/prog || fail "drop-cache"
  /hyperfs-ctl /mnt drop-cache /mnt/data || fail "drop-cache data"
  /mnt/prog x --touch /mnt/data 7 || fail "esecuzione di prog"
  sleep 4
  n=$((n+1))
done
# ripristino simulato: tre letture in periodi diversi di un file archiviato
n=0; while [ $n -lt 3 ]; do cat /mnt/Maildir/cur/m0 > /dev/null; sleep 1.2; n=$((n+1)); done
# aspetta che il demone finisca la ridisposizione
t=0; while [ $t -lt 30 ]; do grep -q "ordine fisico verificato" /tmp/d.log && break; sleep 1; t=$((t+1)); done
sleep 2
kill -TERM $DPID; wait $DPID; DRC=$?; echo "demone uscito con $DRC"
sed 's/^/D| /' /tmp/d.log
[ $DRC = 0 ] || fail "il demone e' uscito con $DRC"
[ "$(leaf /mnt/prog)" = 0 ] && [ "$(leaf /mnt/data)" = 0 ] || fail "prog/data dovevano essere stati riportati PLAIN dal lancio (foglie $(leaf /mnt/prog)/$(leaf /mnt/data))"
[ "$(sha256sum < /mnt/prog)" = "$ORIG" ] || fail "contenuto di prog cambiato"
/mnt/prog x --noop || fail "prog non parte dopo la ridisposizione"
[ "$(sha256sum < /mnt/data)" = "$DATA" ] || fail "contenuto di data cambiato"
/hyperfs-ctl /mnt drop-cache /mnt/prog; /mnt/prog x --noop || fail "prog non parte a freddo"
[ "$(sha256sum < /mnt/prog)" = "$ORIG" ] || fail "contenuto di prog cambiato a freddo"
/hyperfs-ctl /mnt drop-cache /mnt/data; [ "$(sha256sum < /mnt/data)" = "$DATA" ] || fail "contenuto di data cambiato a freddo"
/mnt/prog x --touch /mnt/data 7 || fail "applicazione dopo la ridisposizione"
[ ! -e /mnt/.hyperfs-staging/*.tmp ] 2>/dev/null || fail "file di appoggio rimasti"
sync; umount /mnt || fail umount
rmmod hyperfs || fail rmmod
dmesg | grep -iE 'BUG|WARNING|KASAN|lockdep|Oops|ABORT|CHECKSUM' || true
RES=PASS

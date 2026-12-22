#!/bin/busybox sh
# Gara mmap / conversioni di foglia: scritture via mmap mentre altri processi archiviano gli stessi file.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
BRUTTI='hyperfs: ABORT|BUG:|WARNING:|KASAN:|possible .*(deadlock|locking)|inconsistent lock|pagina sporca su file'
fail() { echo "FALLITO: $*"; dmesg | grep -E "$BRUTTI|hyperfs" | tail -12; exit 1; }
. /conf
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
for n in a b c d; do ( /hfs-mmaprace /mnt $DURATA $n > /tmp/$n.log 2>&1; echo $? > /tmp/$n.rc ) & done
sleep 1
# due impacchettatori in concorrenza: l'errore atteso (file aperto, gia' archiviato, cambiato) si ignora
for w in 1 2; do ( ok=0; while [ ! -e /tmp/fine ]; do for n in a b c d; do /hyperfs-ctl /mnt pack /mnt/$n >/dev/null 2>&1 && ok=$((ok+1)); done; done; echo $ok > /tmp/pack$w ) & done
# un lettore che svuota la cache: legge mentre il file passa da PACKED a PLAIN e viceversa
( while [ ! -e /tmp/fine ]; do for n in a b c d; do [ -e /mnt/$n ] || continue; echo 1 > /proc/sys/vm/drop_caches; cat /mnt/$n > /dev/null 2>>/tmp/r.err; done; done ) &
while [ $(ls /tmp/*.rc 2>/dev/null | wc -l) -lt 4 ]; do sleep 2; dmesg | grep -q 'hyperfs: ABORT' && fail ABORT; done
touch /tmp/fine; wait
cat /tmp/[abcd].log
echo "INFO archiviazioni riuscite: $(cat /tmp/pack1) + $(cat /tmp/pack2)"
grep -q FALLITO /tmp/[abcd].log && fail modello
[ ! -s /tmp/r.err ] || { sort /tmp/r.err | uniq -c | head -5; fail "errori di lettura concorrente"; }
dmesg | grep -qE "$BRUTTI" && fail dmesg
[ $(($(cat /tmp/pack1) + $(cat /tmp/pack2))) -gt $((DURATA / 2)) ] || fail "troppo poche archiviazioni per provare la gara"
# lettura sequenziale di un file archiviato mentre la prima scrittura lo ripristina
seq 1 1200000 > /mnt/big || fail big; cp /mnt/big /tmp/ref; sync
printf 1 | dd of=/tmp/ref bs=1 conv=notrunc 2>/dev/null
i=0; lett=0; while [ $i -lt 30 ]; do
  /hyperfs-ctl /mnt pack /mnt/big >/dev/null 2>&1 || fail "pack big"
  echo 3 > /proc/sys/vm/drop_caches
  ( cmp /mnt/big /tmp/ref >/tmp/cmp.out 2>&1; echo $? > /tmp/cmp.rc ) &
  usleep $((i * 700))
  printf 1 | dd of=/mnt/big bs=1 conv=notrunc 2>/tmp/dd.err || { cat /tmp/dd.err /tmp/cmp.out; df -k /mnt; sync; echo "dopo sync:"; df -k /mnt; fail "scrittura big al giro $i"; }
  wait
  grep -qiE 'error|clean|structure' /tmp/cmp.out && { cat /tmp/cmp.out; lett=$((lett+1)); }
  i=$((i+1)); done
[ $lett = 0 ] || fail "letture concorrenti al ripristino fallite: $lett su 30"
cmp /mnt/big /tmp/ref || fail "contenuto big"
dmesg | grep -qE "$BRUTTI" && fail dmesg
sync; umount /mnt || fail umount
RES=PASS

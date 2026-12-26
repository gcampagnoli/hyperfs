#!/bin/busybox sh
# File PACKED senza limite di dimensione: archiviazione a campate, stato intermedio, scarto, ripristino.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
leaf() { /hyperfs-ctl /mnt stats "$1" | sed -n 's/.*foglia \([0-9]*\).*/\1/p'; }
chunks() { /hyperfs-ctl /mnt info | sed -n 's/^PACKED: [0-9]* file, \([0-9]*\) chunk.*/\1/p'; }
stored() { /hyperfs-ctl /mnt info | sed -n 's/^PACKED:.* \([0-9]*\) memorizzati/\1/p'; }
now() { awk '{print int($1*100)}' /proc/uptime; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
SZ=$(stat -c %s /mnt/big.bin); echo "INFO big.bin = $SZ byte (vecchio limite: 16777216)"
[ "$SZ" -gt 50000000 ] || fail "il file di prova doveva essere grande"
sha256sum /mnt/big.bin | cut -d' ' -f1 > /tmp/sha.big
cp /mnt/big.bin /tmp/ref.big 2>/dev/null || true; rm -f /tmp/ref.big

echo "PASSO 1: archiviazione a campate di 8 MiB"
t0=$(now); HYPERFS_PACK_SPAN_KB=8192 /hyperfs-ctl /mnt pack /mnt/big.bin | tee /tmp/p.out | sed 's/^/INFO /'; t1=$(now)
grep -q "campate" /tmp/p.out || fail "pack"
N=$(sed -n 's/.* \([0-9]*\) campate/\1/p' /tmp/p.out); echo "STAT campate=$N tempo=$(( (t1-t0)*10 ))ms"
[ "$N" -ge 10 ] || fail "attese almeno 10 campate, trovate $N"
[ "$(leaf /mnt/big.bin)" = 2 ] || fail "big.bin non e' PACKED"
echo "STAT memorizzati=$(stored) chunk=$(chunks)"
echo 3 > /proc/sys/vm/drop_caches; umount /mnt && mount -t hyperfs /dev/vda /mnt || fail remount
[ "$(sha256sum /mnt/big.bin | cut -d' ' -f1)" = "$(cat /tmp/sha.big)" ] || fail "contenuto diverso dopo l'archiviazione a campate"
echo "CONTENUTO_IDENTICO passo1 (a freddo, PACKED)"

echo "PASSO 2: lettura casuale dentro il file PACKED grande"
/hyperfs-ctl /mnt readrand 0 5 /mnt/big.bin | sed 's/^/INFO /'

echo "PASSO 3: ripristino di un file PACKED grande (scrittura in mezzo)"
t0=$(now); printf 'X' | dd of=/mnt/big.bin bs=1 seek=50000000 conv=notrunc 2>/dev/null; t1=$(now)
echo "STAT ripristino+scrittura: $(( (t1-t0)*10 ))ms"
[ "$(leaf /mnt/big.bin)" = 0 ] || fail "big.bin doveva tornare PLAIN dopo la scrittura"
printf 'X' | dd of=/tmp/x bs=1 2>/dev/null; sha256sum /mnt/big.bin | cut -d' ' -f1 > /tmp/sha.big2
# la scrittura tiene i chunk come base: il resto della prova parte da un file ripristinato
t0=$(now); /hyperfs-ctl /mnt unpack /mnt/big.bin >/dev/null || fail "ripristino"; t1=$(now); echo "STAT ripristino completo: $(( (t1-t0)*10 ))ms"
[ "$(sha256sum /mnt/big.bin | cut -d' ' -f1)" = "$(cat /tmp/sha.big2)" ] || fail "contenuto diverso dopo il ripristino"
sync

echo "PASSO 4: stato intermedio: tre campate archiviate, il file resta PLAIN e leggibile"
C0=$(chunks)
/hyperfs-ctl /mnt pack-stage /mnt/big.bin 3 8192 | sed 's/^/INFO /'
[ "$(leaf /mnt/big.bin)" = 0 ] || fail "durante l'archiviazione a campate il file deve restare PLAIN"
C1=$(chunks); echo "STAT chunk prima=$C0 dopo 3 campate=$C1"; [ "$C1" -gt "$C0" ] || fail "nessun chunk creato dallo stato intermedio"
echo 3 > /proc/sys/vm/drop_caches
[ "$(sha256sum /mnt/big.bin | cut -d' ' -f1)" = "$(cat /tmp/sha.big2)" ] || fail "file illeggibile in stato intermedio"
echo "CONTENUTO_IDENTICO passo4 (stato intermedio)"
/hyperfs-ctl /mnt pack-abort /mnt/big.bin || fail "abort"
echo "STAT chunk dopo abort=$(chunks)"; [ "$(chunks)" -eq "$C0" ] || fail "l'abort non ha restituito i chunk ($(chunks) invece di $C0)"

echo "PASSO 5: una scrittura scarta lo stato intermedio"
/hyperfs-ctl /mnt pack-stage /mnt/big.bin 2 8192 | tail -1 | sed 's/^/INFO /'
[ "$(chunks)" -gt "$C0" ] || fail "stato intermedio assente"
printf 'Y' | dd of=/mnt/big.bin bs=1 seek=100 conv=notrunc 2>/dev/null
echo "STAT chunk dopo la scrittura=$(chunks)"; [ "$(chunks)" -eq "$C0" ] || fail "la scrittura non ha scartato lo stato intermedio"
sha256sum /mnt/big.bin | cut -d' ' -f1 > /tmp/sha.big3

echo "PASSO 6: troncamento e cancellazione scartano lo stato intermedio"
cp /mnt/big.bin /mnt/copia.bin; sync
C2=$(chunks)
/hyperfs-ctl /mnt pack-stage /mnt/copia.bin 2 8192 | tail -1 | sed 's/^/INFO /'
truncate -s 30000000 /mnt/copia.bin; echo "STAT chunk dopo troncamento=$(chunks)"; [ "$(chunks)" -eq "$C2" ] || fail "il troncamento non ha scartato"
/hyperfs-ctl /mnt pack-stage /mnt/copia.bin 2 8192 | tail -1 | sed 's/^/INFO /'
rm -f /mnt/copia.bin; sync; echo "STAT chunk dopo cancellazione=$(chunks)"; [ "$(chunks)" -eq "$C2" ] || fail "la cancellazione non ha scartato"

echo "PASSO 7: ripartire da capo dopo uno stato intermedio, poi archiviare per intero"
/hyperfs-ctl /mnt pack-stage /mnt/big.bin 2 8192 | tail -1 | sed 's/^/INFO /'
HYPERFS_PACK_SPAN_KB=4096 /hyperfs-ctl /mnt pack /mnt/big.bin | sed 's/^/INFO /'
[ "$(leaf /mnt/big.bin)" = 2 ] || fail "non PACKED dopo la riarchiviazione"
echo 3 > /proc/sys/vm/drop_caches; umount /mnt && mount -t hyperfs /dev/vda /mnt || fail remount2
[ "$(sha256sum /mnt/big.bin | cut -d' ' -f1)" = "$(cat /tmp/sha.big3)" ] || fail "contenuto diverso dopo la riarchiviazione"
echo "CONTENUTO_IDENTICO passo7"

echo "PASSO 8: lascia uno stato intermedio nel volume (per fsck sull'immagine) e ripristina il resto"
cp /mnt/big.bin /mnt/resto.bin; sync
/hyperfs-ctl /mnt pack-stage /mnt/resto.bin 2 8192 | tail -1 | sed 's/^/INFO /'
sync; umount /mnt || fail umount
RES=PASS

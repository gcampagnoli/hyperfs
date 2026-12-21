#!/bin/busybox sh
# Dedup dei file incomprimibili: copie identiche e file quasi uguali si archiviano a chunk RAW; il file unico resta com'e'.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp/ref; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
leaf() { /hyperfs-ctl /mnt stats "$1" | sed -n 's/.*foglia \([0-9]*\).*/\1/p'; }
used() { /hyperfs-ctl /mnt info | sed -n 's/.*usati \([0-9]*\)).*/\1/p'; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
mkdir -p /mnt/a /mnt/b /mnt/c
# "foto": intestazione JPEG + contenuto casuale (incomprimibile); la copia identica sta in un'altra cartella
( printf '\377\330\377\340'; head -c 600000 /dev/urandom ) > /mnt/a/foto1.jpg
cp /mnt/a/foto1.jpg /mnt/b/foto1_copia.jpg
# un video quasi uguale a un altro: stessa coda, testa diversa (i chunk si risincronizzano dopo la modifica)
( printf '\000\000\000\030ftypmp42'; head -c 1500000 /dev/urandom ) > /mnt/a/video1.mp4
( printf '\000\000\000\030ftypmp42'; head -c 120000 /dev/urandom; tail -c +120013 /mnt/a/video1.mp4 ) > /mnt/b/video1_montato.mp4
# file unico: nessun duplicato
( printf '\377\330\377\340'; head -c 800000 /dev/urandom ) > /mnt/c/unica.jpg
# piccolo duplicato (sotto la soglia di 16 KiB: non si considera)
( printf '\377\330\377\340'; head -c 8000 /dev/urandom ) > /mnt/c/mini1.jpg; cp /mnt/c/mini1.jpg /mnt/c/mini2.jpg
for f in a/foto1.jpg b/foto1_copia.jpg a/video1.mp4 b/video1_montato.mp4 c/unica.jpg c/mini1.jpg c/mini2.jpg; do mkdir -p /tmp/ref/$(dirname $f); cp /mnt/$f /tmp/ref/$f; done
sync
U0=$(used); echo "STAT blocchi usati prima=$U0"
echo "PASSO 1: demone con --dedup sim: non cambia nulla"
/hyperfsd run /mnt --period 1 --run-for 10 --idle-periods 2 --min-size 100 --window 4 \
  --archive apply --restore off --groups off --launch off --compact off --dict-train off --dedup sim > /tmp/s.log 2>&1
sed 's/^/D| /' /tmp/s.log | grep -E "SIMULA dedup|resta com|DEDUP" | cut -c1-230
grep -q "SIMULA dedup" /tmp/s.log || fail "la simulazione non ha segnalato nulla"
for f in a/foto1.jpg b/foto1_copia.jpg a/video1.mp4 b/video1_montato.mp4 c/unica.jpg; do [ "$(leaf /mnt/$f)" = 0 ] || fail "$f non doveva cambiare in simulazione"; done
echo "PASSO 2: demone con --dedup apply"
/hyperfsd run /mnt --period 1 --run-for 14 --idle-periods 2 --min-size 100 --window 4 \
  --archive apply --restore off --groups off --launch off --compact off --dict-train off --dedup apply > /tmp/d.log 2>&1
echo "demone uscito con $?"; sed 's/^/D| /' /tmp/d.log | grep -E "DEDUP|resta com|non riuscit" | cut -c1-260
grep -q "non riuscit" /tmp/d.log && fail "operazione del demone non riuscita"
for f in a/foto1.jpg b/foto1_copia.jpg a/video1.mp4 b/video1_montato.mp4; do [ "$(leaf /mnt/$f)" = 2 ] || fail "$f doveva essere archiviato (dedup)"; done
[ "$(leaf /mnt/c/unica.jpg)" = 0 ] || fail "il file unico doveva restare com'e'"
[ "$(leaf /mnt/c/mini1.jpg)" = 0 ] || fail "il piccolo duplicato doveva restare com'e'"
sync; sync
U1=$(used); echo "STAT blocchi usati dopo=$U1 (liberati $((U0-U1)))"
# 600000 byte della copia di foto + ~1.38 MB condivisi del video: devono tornare almeno 1.5 MB (366 blocchi)
[ $((U0-U1)) -ge 366 ] || fail "la dedup doveva liberare almeno 366 blocchi, liberati $((U0-U1))"
/hyperfs-ctl /mnt info | grep -E "^PACKED" | sed 's/^/INFO /'
echo 3 > /proc/sys/vm/drop_caches; umount /mnt && mount -t hyperfs /dev/vda /mnt || fail remount
for f in a/foto1.jpg b/foto1_copia.jpg a/video1.mp4 b/video1_montato.mp4 c/unica.jpg c/mini1.jpg c/mini2.jpg; do cmp /mnt/$f /tmp/ref/$f || fail "$f diverso"; done
echo "CONTENUTO_IDENTICO"
echo "PASSO 3: una scrittura sul file con copia ripristina solo quello"
printf 'ZZ' | dd of=/mnt/b/foto1_copia.jpg bs=1 seek=1000 conv=notrunc 2>/dev/null
[ "$(leaf /mnt/b/foto1_copia.jpg)" = 0 ] || fail "dopo la scrittura doveva tornare PLAIN"
cmp /mnt/a/foto1.jpg /tmp/ref/a/foto1.jpg || fail "l'originale e' cambiato"
dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|Oops|ABORT|CHECKSUM' && fail "messaggi del kernel inattesi"
sync; umount /mnt || fail umount
RES=PASS

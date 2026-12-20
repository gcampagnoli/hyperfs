#!/bin/busybox sh
# F7: foglia PACKED. Archiviazione, lettura, ripristino implicito (scrittura/truncate/mmap), dedup verificata.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
leaf() { /hyperfs-ctl /mnt stats "$1" | sed -n 's/.*foglia \([0-9]*\).*/\1/p'; }
drop() { sync; echo 3 > /proc/sys/vm/drop_caches; }
shasum_all() { ( cd /mnt && for f in $FILES; do echo "$(sha256sum < $f) $f"; done ); }

if [ "$PHASE" = corrupt ]; then
  insmod /hyperfs.ko && mount -t hyperfs -o ro /dev/vda /mnt || fail "mount (immagine corrotta)"
  bad=0
  for f in $(ls /mnt); do /packtest readall /mnt/$f >/dev/null 2>&1 || bad=$((bad+1)); done
  echo "file illeggibili: $bad"
  [ "$bad" -ge 1 ] || fail "nessun file ha segnalato il chunk corrotto"
  [ "$bad" -lt "$(ls /mnt | wc -l)" ] || fail "tutti i file illeggibili: il danno doveva restare locale"
  dmesg | grep -q "CHECKSUM CHUNK ERRATO" || fail "il kernel non ha segnalato il crc del chunk"
  dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|possible recursive|inconsistent lock|Oops' && fail "messaggi del kernel inattesi"
  umount /mnt
  RES=PASS; exit 0
fi

insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
FILES=$(ls /mnt)
echo "== riferimento (sha256 prima di archiviare)"
shasum_all > /tmp/base.sha
/hyperfs-ctl /mnt info | tail -1

echo "== archiviazione (PACK)"
n=0; skipped=0
for f in $FILES; do
  case $f in x1|x2) continue;; esac       # riservati alle prove negative
  if out=$(/hyperfs-ctl /mnt pack /mnt/$f 2>&1); then n=$((n+1)); echo "  $f: $out"; else skipped=$((skipped+1)); echo "  $f: non archiviato ($out)"; fi
done
echo "archiviati $n, saltati $skipped"
[ "$n" -ge 8 ] || fail "troppo pochi file archiviati"
/hyperfs-ctl /mnt info | tail -1
for f in twin1 twin2 m1 rnd one4k big; do [ "$(leaf /mnt/$f)" = 2 ] || fail "$f non e' PACKED"; done
[ "$(leaf /mnt/tiny)" != 2 ] || fail "il file inline e' stato archiviato"

echo "== lettura da freddo"
drop
shasum_all > /tmp/now.sha; cmp /tmp/base.sha /tmp/now.sha || fail "contenuto cambiato dopo l'archiviazione"
echo "lettura a pezzi (offset non allineati)"
for f in m1 big twin1; do
  sz=$(stat -c %s /mnt/$f)
  dd if=/mnt/$f bs=1 skip=4093 count=9000 2>/dev/null | sha256sum > /tmp/a
  drop; dd if=/mnt/$f bs=4096 skip=1 2>/dev/null | head -c $((sz-4096)) | sha256sum > /tmp/b
  tail -c +4097 /mnt/$f | head -c $((sz-4096)) | sha256sum > /tmp/c
  cmp /tmp/b /tmp/c || fail "lettura a blocchi diversa da lettura a coda ($f)"
done

echo "== rimontaggio"
sync; umount /mnt || fail umount
mount -t hyperfs /dev/vda /mnt || fail remount
shasum_all > /tmp/now.sha; cmp /tmp/base.sha /tmp/now.sha || fail "contenuto cambiato dopo il rimontaggio"
/hyperfs-ctl /mnt info | tail -1
[ "$(leaf /mnt/m2)" = 2 ] || fail "m2 non e' piu' PACKED dopo il rimontaggio"

echo "== prove negative: il kernel non si fida del piano"
cp /mnt/x1 /tmp/x1.orig
/hyperfs-ctl /mnt pack-lie /mnt/x2 /mnt/x1 || fail "piano falso accettato o errore sbagliato (x2 con piano di x1)"
[ "$(leaf /mnt/x2)" != 2 ] || fail "x2 risulta PACKED dopo un piano falso"
cmp /tmp/x1.orig /mnt/x1 || fail "x1 cambiato"
# x1 e' gia' archiviato: ora il piano di x1 applicato a x2 colpisce chunk ESISTENTI (dedup da verificare)
/hyperfs-ctl /mnt pack /mnt/x1 >/dev/null 2>&1 || true
/hyperfs-ctl /mnt pack-lie /mnt/x2 /mnt/x1 || fail "dedup non verificata (x2 con chunk esistenti di x1)"
[ "$(leaf /mnt/x2)" != 2 ] || fail "x2 PACKED con chunk altrui"

echo "== scritture su file PACKED (ripristino implicito)"
for f in m1 m2 big; do cp /mnt/$f /tmp/ref_$f; done
# append
for f in m1 big; do echo "coda aggiunta" >> /mnt/$f; echo "coda aggiunta" >> /tmp/ref_$f; [ "$(leaf /mnt/$f)" = 0 ] || fail "$f non e' tornato PLAIN dopo l'append"; cmp /mnt/$f /tmp/ref_$f || fail "append su $f"; done
# sovrascrittura in mezzo + troncamento
dd if=/dev/urandom of=/tmp/patch bs=1000 count=3 2>/dev/null
dd if=/tmp/patch of=/mnt/m2 bs=1 seek=7777 conv=notrunc 2>/dev/null; dd if=/tmp/patch of=/tmp/ref_m2 bs=1 seek=7777 conv=notrunc 2>/dev/null
cmp /mnt/m2 /tmp/ref_m2 || fail "sovrascrittura su m2"
# truncate parziale di un file ancora PACKED
cp /mnt/m3 /tmp/ref_m3; sz=$(stat -c %s /mnt/m3); [ "$(leaf /mnt/m3)" = 2 ] || fail "m3 non PACKED"
dd if=/dev/null of=/mnt/m3 bs=1 seek=$((sz/2+13)) 2>/dev/null; dd if=/dev/null of=/tmp/ref_m3 bs=1 seek=$((sz/2+13)) 2>/dev/null
cmp /mnt/m3 /tmp/ref_m3 || fail "truncate parziale su m3"
# mmap scrivibile
cp /mnt/m4 /tmp/ref_m4; [ "$(leaf /mnt/m4)" = 2 ] || fail "m4 non PACKED"
/packtest mmapw /mnt/m4 || fail "mmap su m4"; /packtest mmapw /tmp/ref_m4
sync; drop; cmp /mnt/m4 /tmp/ref_m4 || fail "scrittura mmap su m4"
# ripristino esplicito
cp /mnt/m5 /tmp/ref_m5; [ "$(leaf /mnt/m5)" = 2 ] || fail "m5 non PACKED"
/hyperfs-ctl /mnt unpack /mnt/m5 || fail "unpack m5"
[ "$(leaf /mnt/m5)" = 0 ] || fail "m5 non PLAIN dopo unpack"
drop; cmp /mnt/m5 /tmp/ref_m5 || fail "contenuto di m5 dopo unpack"

echo "== cancellazioni: i chunk condivisi si liberano solo con l'ultimo riferimento"
/hyperfs-ctl /mnt info | tail -1
cp /mnt/twin2 /tmp/ref_twin2
rm /mnt/twin1; drop; cmp /mnt/twin2 /tmp/ref_twin2 || fail "twin2 danneggiato dalla cancellazione di twin1"
dd if=/dev/null of=/mnt/rnd bs=1 seek=0 2>/dev/null; [ "$(stat -c %s /mnt/rnd)" = 0 ] || fail "truncate a 0 di un file PACKED"
rm /mnt/rnd
/hyperfs-ctl /mnt info | tail -1

echo "== archivia di nuovo e lascia il volume con file PACKED per fsck"
for f in m1 m2 m3 m4 m5 big; do /hyperfs-ctl /mnt pack /mnt/$f >/dev/null || fail "ri-archiviazione di $f"; done
for f in m1 m2 m3 m4 m5 big twin2; do sha256sum < /mnt/$f > /tmp/h_$f; done
drop
for f in m1 m2 m3 m4 m5 big twin2; do [ "$(sha256sum < /mnt/$f)" = "$(cat /tmp/h_$f)" ] || fail "$f diverso dopo la ri-archiviazione"; done
/hyperfs-ctl /mnt info | tail -1
sync; umount /mnt || fail umount-finale
dmesg | grep -E -A25 'BUG:|WARNING:|KASAN|possible circular|possible recursive|inconsistent lock|Oops|ABORT|CHECKSUM' && fail "messaggi del kernel inattesi"
RES=PASS

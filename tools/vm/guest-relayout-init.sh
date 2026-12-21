#!/bin/busybox sh
# Riordino fisico per localita': archiviazione in ordine casuale, lettura a freddo per cassetta, riordino, nuova lettura.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
rio() { awk '{print $1}' /sys/block/vda/stat; }
rsec() { awk '{print $3}' /sys/block/vda/stat; }
now() { awk '{print int($1*100)}' /proc/uptime; }
insmod /hyperfs.ko ${MODARGS} && mount -t hyperfs /dev/vda /mnt || fail mount
cd /mnt
find . -type f | sort > /tmp/all.lst; N=$(wc -l < /tmp/all.lst); echo "INFO $N file"
find . -type f -exec sha256sum {} + | sort -k2 > /tmp/sha.before
echo "PASSO 1: archiviazione in ordine casuale (le cassette si mescolano sul disco)"
awk 'BEGIN{srand(7)}{print rand() "\t" $0}' /tmp/all.lst | sort -n | cut -f2- > /tmp/shuf.lst
while read f; do /hyperfs-ctl /mnt pack "$f" >/dev/null 2>&1 || echo "pack fallito: $f"; done < /tmp/shuf.lst
sync
/hyperfs-ctl /mnt info | grep -E "^PACKED" | sed 's/^/INFO /'

readbox() {   # legge a freddo tutti i file di una cassetta, in ordine di percorso; stampa richieste e settori
  umount /mnt 2>/dev/null; mount -t hyperfs /dev/vda /mnt; echo 3 > /proc/sys/vm/drop_caches; cd /mnt
  c0=$(/hyperfs-ctl /mnt info | sed -n 's/^letture di chunk: \([0-9]*\), salti \([0-9]*\), distanza totale \([0-9]*\).*/\1 \2 \3/p')
  r0=$(rio); t0=$(now)
  find "$1" -type f | sort | while read f; do cat "$f" > /dev/null; done
  r1=$(rio); t1=$(now)
  c1=$(/hyperfs-ctl /mnt info | sed -n 's/^letture di chunk: \([0-9]*\), salti \([0-9]*\), distanza totale \([0-9]*\).*/\1 \2 \3/p')
  set -- $c0 $c1
  echo "$((r1-r0)) letture=$(( $4-$1 )) salti=$(( $5-$2 )) distanza=$(( $6-$3 ))"
}
BOXES="u01 u02 u03 u04 u05 u06"
echo "PASSO 2: prima del riordino"
TOTB=0; SKB=0; DIB=0
for b in $BOXES; do
  L=$(/hyperfs-ctl /mnt layout $(find ./$b -type f | sort) | sed 's/^/INFO '$b' /'); echo "$L"
  R=$(readbox ./$b); echo "STAT prima $b richieste=$R"; TOTB=$((TOTB+${R%% *})); SKB=$((SKB+$(echo $R | sed 's/.*salti=\([0-9]*\).*/\1/'))); DIB=$((DIB+$(echo $R | sed 's/.*distanza=\([0-9]*\).*/\1/'))); cd /mnt
done
echo "STAT prima TOTALE richieste=$TOTB salti=$SKB distanza=$DIB"

echo "PASSO 3: riordino (una cassetta alla volta, file in ordine di percorso)"
ARGS=""; for b in $BOXES; do ARGS="$ARGS $(find ./$b -type f | sort | tr '\n' ' ') --"; done
/hyperfs-ctl /mnt relayout $ARGS | sed 's/^/INFO /'

sync
/hyperfs-ctl /mnt info | grep -E "^PACKED" | sed 's/^/INFO /'

echo "PASSO 4: dopo il riordino"
TOTA=0; SKA=0; DIA=0
for b in $BOXES; do
  L=$(/hyperfs-ctl /mnt layout $(find ./$b -type f | sort) | sed 's/^/INFO '$b' /'); echo "$L"
  R=$(readbox ./$b); echo "STAT dopo $b richieste=$R"; TOTA=$((TOTA+${R%% *})); SKA=$((SKA+$(echo $R | sed 's/.*salti=\([0-9]*\).*/\1/'))); DIA=$((DIA+$(echo $R | sed 's/.*distanza=\([0-9]*\).*/\1/'))); cd /mnt
done
echo "STAT dopo TOTALE richieste=$TOTA salti=$SKA distanza=$DIA"
[ "$SKA" -lt "$SKB" ] || fail "il riordino non ha ridotto i salti di lettura ($SKB -> $SKA)"
[ "$DIA" -lt "$DIB" ] || fail "il riordino non ha ridotto la distanza percorsa ($DIB -> $DIA)"

echo "PASSO 5: contenuto"
umount /mnt; mount -t hyperfs /dev/vda /mnt; echo 3 > /proc/sys/vm/drop_caches; cd /mnt
find . -type f -exec sha256sum {} + | sort -k2 > /tmp/sha.after
cmp /tmp/sha.before /tmp/sha.after || fail "contenuto diverso dopo il riordino"
echo "CONTENUTO_IDENTICO"
cd /; dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|Oops|ABORT|CHECKSUM' && fail "messaggi del kernel inattesi"
umount /mnt || fail umount
RES=PASS

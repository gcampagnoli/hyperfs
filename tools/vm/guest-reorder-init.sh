#!/bin/busybox sh
# Carico di scrittura su un volume HyperFS che passa da dm-log-writes (vda = volume, vdb = log).
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin:/usr/bin
mkdir -p /etc /mnt; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
trap 'echo "HYPERFS_GUEST_DONE"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
insmod /dm-log-writes.ko || fail "dm-log-writes"
insmod /hyperfs.ko ${MODARGS} || fail insmod
SECT=$(cat /sys/block/vda/size)
dmsetup create lw --noudevsync --table "0 $SECT log-writes /dev/vda /dev/vdb" || fail "dmsetup"
DEV=/dev/dm-0; [ -b $DEV ] || { mknod $DEV b $(cut -d: -f1 /sys/block/dm-0/dev) $(cut -d: -f2 /sys/block/dm-0/dev); }
mount -t hyperfs $DEV /mnt || fail mount
echo "MONTATO"
dmsetup message lw 0 mark inizio
mkdir -p /mnt/durable /mnt/churn
n=0
while [ $n -lt ${ITER:-120} ]; do
  n=$((n+1))
  dd if=/pat bs=4096 skip=$((n % 200)) count=$((1 + n % 9)) of=/mnt/durable/f_$n 2>/dev/null
  sync
  dmsetup message lw 0 mark f_$n
  echo "DURABLE f_$n $(sha256sum < /mnt/durable/f_$n | cut -d' ' -f1)"
  if [ -x /hyperfs-ctl ]; then   # scambio verificato del file durevole con una copia: dopo ogni crash il contenuto deve restare quello annunciato
    cp /mnt/durable/f_$n /mnt/churn/stg_$n && sync && /hyperfs-ctl /mnt swap /mnt/durable/f_$n /mnt/churn/stg_$n && echo "SWAPOK f_$n" || echo "FALLITO: swap f_$n"
    rm -f /mnt/churn/stg_$n
    # foglia PACKED: archivia il file durevole ogni 3 giri e ripristina quello del giro prima (le transizioni avvengono anche sotto crash)
    if [ $((n % 3)) = 0 ]; then /hyperfs-ctl /mnt pack /mnt/durable/f_$n >/dev/null 2>&1 && echo "PACKOK f_$n"; sync; fi
    if [ $((n % 3)) = 1 ] && [ $n -gt 3 ]; then /hyperfs-ctl /mnt unpack /mnt/durable/f_$((n-1)) >/dev/null 2>&1 && echo "UNPACKOK f_$((n-1))"; sync; fi
    # dizionari persistiti: creazione, ricompressione in blocchi, ritorno a zstd semplice ed eliminazione (anche queste sotto crash)
    if [ $n -ge 3 ] && [ $n -le 9 ] && [ $n != 6 ]; then dd if=/bin/busybox bs=4096 skip=$((n * 20)) count=40 of=/mnt/churn/b_$n 2>/dev/null; /hyperfs-ctl /mnt pack /mnt/churn/b_$n >/dev/null 2>&1 && echo "BPACKOK b_$n"; sync; fi
    if [ $n = 6 ]; then /hyperfs-ctl /mnt dict-train d1 /bin/busybox >/dev/null 2>&1 && echo "DICTOK"; sync; fi
    if [ $((n % 10)) = 0 ] && [ $n -lt 60 ]; then /hyperfs-ctl /mnt recompress --max 8 >/dev/null 2>&1 && echo "RECOMPOK"; sync; fi
    if [ $((n % 15)) = 0 ]; then rm -f /mnt/churn/b_3 /mnt/churn/b_4; /hyperfs-ctl /mnt compact --min-dead 5 >/dev/null 2>&1 && echo "COMPACTOK"; sync; fi
    # file grandi archiviati a campate (anche a meta' strada, sotto crash): completa, lascia uno stato intermedio, lo scarta con una scrittura
    if [ $((n % 20)) = 5 ]; then rm -f /mnt/churn/big; for k in 1 2 3 4; do cat /bin/busybox >> /mnt/churn/big; done; echo "riga $n" >> /mnt/churn/big; sync; HYPERFS_PACK_SPAN_KB=1024 /hyperfs-ctl /mnt pack /mnt/churn/big >/dev/null 2>&1 && echo "SPANPACKOK n$n"; sync; fi
    if [ $((n % 20)) = 12 ]; then rm -f /mnt/churn/big2; for k in 1 2 3 4; do cat /bin/busybox >> /mnt/churn/big2; done; sync; /hyperfs-ctl /mnt pack-stage /mnt/churn/big2 2 1024 >/dev/null 2>&1 && echo "STAGEOK n$n"; sync; fi
    if [ $((n % 20)) = 17 ]; then echo "x" >> /mnt/churn/big2; sync; echo "STAGEDISCARDED n$n"; fi
    # riordino fisico dei file durevoli gia' archiviati (spostamento di chunk sotto crash)
    if [ $((n % 15)) = 8 ]; then /hyperfs-ctl /mnt relayout --min-jump 0 $(ls /mnt/durable/* | head -40) >/dev/null 2>&1 && echo "RELAYOUTOK n$n"; sync; fi
    # dedup gerarchica sotto crash: sequenze create, annidate e riusate fra due file; poi una scrittura le rilascia
    if [ $((n % 25)) = 3 ]; then
      rm -f /mnt/churn/sqa /mnt/churn/sqb; cat /bin/busybox > /mnt/churn/sqa; cat /bin/busybox > /mnt/churn/sqb; sync
      /hyperfs-ctl /mnt pack /mnt/churn/sqa >/dev/null 2>&1; /hyperfs-ctl /mnt pack /mnt/churn/sqb >/dev/null 2>&1; sync
      S1=$(/hyperfs-ctl /mnt seq-factor /mnt/churn/sqa 0 60 2>/dev/null | sed 's/.*sequenza //')
      S2=$(/hyperfs-ctl /mnt seq-factor /mnt/churn/sqa 1 30 2>/dev/null | sed 's/.*sequenza //')
      T=$(/hyperfs-ctl /mnt seq-factor /mnt/churn/sqa 0 2 2>/dev/null | sed 's/.*sequenza //')
      [ -n "$T" ] && /hyperfs-ctl /mnt seq-factor /mnt/churn/sqb 0 60 $S1 >/dev/null 2>&1 && /hyperfs-ctl /mnt seq-factor /mnt/churn/sqb 1 30 $S2 >/dev/null 2>&1 && /hyperfs-ctl /mnt seq-factor /mnt/churn/sqb 0 2 $T >/dev/null 2>&1 && echo "SEQOK n$n"
      sync
    fi
    if [ $((n % 25)) = 14 ]; then echo "x" >> /mnt/churn/sqa; sync; rm -f /mnt/churn/sqb; sync; echo "SEQDROPPED n$n"; fi
    # snapshot sotto crash: creazione, modifiche e eliminazione (ogni punto di crash deve avere tabella e blocchi coerenti)
    if [ $n = 10 ]; then /hyperfs-ctl /mnt snap-create sA >/dev/null 2>&1 && echo "SNAPOK sA"; sync; fi
    if [ $n = 30 ]; then /hyperfs-ctl /mnt snap-create sB >/dev/null 2>&1 && echo "SNAPOK sB"; sync; fi
    if [ $n = 45 ] || [ $n = 85 ]; then /hyperfs-ctl /mnt tree-layout --apply --batch 40 >/dev/null 2>&1 && echo "TREELAYOUTOK n$n"; fi
    if [ $n = 7 ] || [ $n = 50 ]; then /hyperfs-ctl /mnt quota-set user 4242 0 $((n * 1000)) 0 0 >/dev/null 2>&1 && echo "QUOTAOK n$n"; fi
    if [ $n = 70 ]; then /hyperfs-ctl /mnt snap-delete sA >/dev/null 2>&1 && echo "SNAPDELOK sA"; sync; fi
    if [ $n = 100 ]; then /hyperfs-ctl /mnt snap-delete sB >/dev/null 2>&1 && echo "SNAPDELOK sB"; sync; fi
    if [ $n = 60 ]; then /hyperfs-ctl /mnt recompress --dict 0 --force >/dev/null 2>&1; sync; /hyperfs-ctl /mnt dict-del 1 >/dev/null 2>&1 && echo "DICTDELOK"; sync; fi
  fi
  d=/mnt/churn/d$((n % 7)); mkdir -p $d
  for k in 1 2 3 4 5 6; do
    f=$d/x$((RANDOM % 40))
    case $((RANDOM % 8)) in
      0) dd if=/pat bs=4096 skip=$((RANDOM % 200)) count=$((1 + RANDOM % 20)) of=$f 2>/dev/null ;;
      1) echo "riga $n $k" >> $f ;;
      2) mv -f $f $d/y$((RANDOM % 40)) 2>/dev/null ;;
      3) rm -f $f ;;
      4) truncate -s $((RANDOM % 50000)) $f 2>/dev/null ;;
      5) ln -f $f $d/h$((RANDOM % 10)) 2>/dev/null ;;
      6) [ $((RANDOM % 5)) = 0 ] && rm -rf $d ;;
      7) [ -x /hyperfs-ctl ] && /hyperfs-ctl /mnt pack $f >/dev/null 2>&1 ;;
    esac
  done
done
sync
dmsetup message lw 0 mark fine
# nessun umount: lo stato finale e' quello di un arresto brusco

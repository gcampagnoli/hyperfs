#!/bin/busybox sh
# Memoria del demone (R-F29): molti inode, contenuti che gonfiano l'archivio simulato, un file oltre il tetto del lotto.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
echo "PASSO 1: ${NFILES:=40000} file piccoli, 160 MiB di contenuti, un file che ripete 100 volte lo stesso blocco di 512 KiB"
mkdir -p /mnt/small /mnt/blob /mnt/big
d=0; while [ $d -lt 200 ]; do mkdir /mnt/small/$d; i=0; while [ $i -lt $((NFILES/200)) ]; do echo "file $d $i" > /mnt/small/$d/f$i; i=$((i+1)); done; d=$((d+1)); done
i=0; while [ $i -lt 40 ]; do head -c 3000000 /dev/urandom | base64 > /mnt/blob/b$i; i=$((i+1)); done
head -c 400000 /dev/urandom | base64 > /tmp/u; i=0; : > /mnt/big/grande; while [ $i -lt 100 ]; do cat /tmp/u >> /mnt/big/grande; i=$((i+1)); done
SUM=$(sha256sum < /mnt/big/grande)
sync; echo 3 > /proc/sys/vm/drop_caches
# esegue un demone e misura il picco di RSS dall'esterno (vale anche per il demone precedente)
run() { # $1 = nome, $2 = binario, il resto = opzioni
  n=$1; bin=$2; shift 2
  $bin run /mnt --period 2 --run-for 45 --idle-periods 2 --min-size 1 --window 4 --restore off --launch off --throttle off "$@" > /tmp/$n.log 2>&1 &
  p=$!; peak=0
  while [ -e /proc/$p/status ]; do v=$(sed -n 's/^VmHWM:[^0-9]*\([0-9]*\).*/\1/p' /proc/$p/status 2>/dev/null); [ -n "$v" ] && [ $v -gt $peak ] && peak=$v; sleep 0.2; done
  wait $p; rc=$?
  echo "MEM $n: picco RSS $((peak/1024)) MiB, uscita $rc, simulate $(grep -c 'SIMULA archivia' /tmp/$n.log), rinvii $(grep -c RINVIATO /tmp/$n.log)"
  grep -E 'RINVIATO|memoria|finestre|tetto|campione' /tmp/$n.log | cut -c1-200 | sed "s/^/D| $n: /" | head -8
  [ $rc = 0 ] || fail "$n uscito con $rc"
}
OFF="--groups off --compact off --dict-train off --dedup off --seqdedup off --treelayout off"
echo "PASSO 2: archivio simulato (predefinito) - demone precedente e nuovo con tetti diversi"
run prima-sim /hyperfsd.prima --archive sim $OFF
run nuovo-512 /hyperfsd --archive sim $OFF
run nuovo-128 /hyperfsd --archive sim --max-mem 128 $OFF
run nuovo-64 /hyperfsd --archive sim --max-mem 64 $OFF
echo "PASSO 3: file oltre il tetto del lotto: archiviazione e dedup gerarchica a finestre di 1000 riferimenti"
/hyperfs-ctl /mnt pack /mnt/big/grande || fail pack
run finestre /hyperfsd --archive apply --min-size 10000000 --groups off --compact off --dict-train off --dedup off --treelayout off --seqdedup apply --seq-batch-refs 1000
grep -q "oltre il tetto lavorati a finestre" /tmp/finestre.log || fail "nessun lavoro a finestre"
grep 'DEDUP GERARCHICA' /tmp/finestre.log | head -1 | cut -c1-300 | sed 's/^/D| /'
/hyperfs-ctl /mnt refs /mnt/big/grande | tail -1 | sed 's/^/INFO grande: /'
echo 3 > /proc/sys/vm/drop_caches
[ "$(sha256sum < /mnt/big/grande)" = "$SUM" ] || fail "contenuto del file grande cambiato"
echo "PASSO 4: risultato parziale per memoria, poi piu' memoria senza riavviare il demone"
for i in 1 2 3; do cat /tmp/u > /mnt/big/c$i; /hyperfs-ctl /mnt pack /mnt/big/c$i || fail "pack c$i"; done; sync
echo 1 > /tmp/tetto
/hyperfsd run /mnt --period 2 --run-for 40 --idle-periods 2 --min-size 10000000 --window 4 --restore off --launch off --throttle off --archive apply \
  --groups off --compact off --dict-train off --dedup off --treelayout off --seqdedup sim --seq-batch-refs 200 --max-mem-file /tmp/tetto > /tmp/r.log 2>&1 &
p=$!; sleep 14
grep -q "PARZIALE" /tmp/r.log || fail "con 1 MiB di tetto atteso un risultato parziale"
N1=$(grep -c "SIMULA dedup gerarchica" /tmp/r.log)
echo 512 > /tmp/tetto
wait $p || fail "demone uscito con errore"
grep -E 'tetto di memoria ora|SIMULA dedup|incompleta' /tmp/r.log | cut -c1-260 | sed 's/^/D| ripresa: /' | tail -6
N2=$(grep -c "SIMULA dedup gerarchica" /tmp/r.log)
echo "INFO simulazioni prima=$N1 dopo=$N2"
[ "$N1" -ge 1 ] && [ "$N1" -le 4 ] || fail "con memoria insufficiente i tentativi devono diradarsi ($N1 in 7 periodi)"
grep "SIMULA dedup gerarchica" /tmp/r.log | tail -1 | grep -q PARZIALE && fail "con 512 MiB la passata doveva completarsi"
[ "$N2" -eq $((N1 + 1)) ] || fail "dopo la passata completa e invariata non si ripete (prima $N1, dopo $N2)"
dmesg | grep -E 'BUG:|WARNING:|KASAN|Oops|ABORT|CHECKSUM' && fail "messaggi del kernel inattesi"
sync; umount /mnt || fail umount
RES=PASS

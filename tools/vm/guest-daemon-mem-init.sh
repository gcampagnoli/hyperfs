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
# aspetta che la condizione ($2...) sia vera, al massimo $1 secondi: su un kernel di debug i tempi si allungano di molto
attendi() { _n=$1; shift; while [ $_n -gt 0 ]; do eval "$*" && return 0; sleep 1; _n=$((_n-1)); done; return 1; }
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
  grep -E 'RINVIATO|memoria|finestre|tetto|campione|fette' /tmp/$n.log | cut -c1-200 | sed "s/^/D| $n: /" | head -8
  [ $rc = 0 ] || fail "$n uscito con $rc"
}
OFF="--groups off --compact off --dict-train off --dedup off --seqdedup off --treelayout off"
echo "PASSO 2: archivio simulato (predefinito) - demone precedente e nuovo con tetti diversi"
run prima-sim /hyperfsd.prima --archive sim $OFF
run nuovo-512 /hyperfsd --archive sim $OFF
run nuovo-128 /hyperfsd --archive sim --max-mem 128 $OFF
run nuovo-64 /hyperfsd --archive sim --max-mem 64 $OFF
run nuovo-24 /hyperfsd --archive sim --max-mem 24 $OFF
grep -q "fette su disco" /tmp/nuovo-24.log || fail "con 24 MiB lo stato doveva andare a fette"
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
/hyperfsd run /mnt --period 2 --run-for 600 --idle-periods 2 --min-size 10000000 --window 4 --restore off --launch off --throttle off --archive apply \
  --groups off --compact off --dict-train off --dedup off --treelayout off --seqdedup sim --seq-batch-refs 200 --max-mem-file /tmp/tetto > /tmp/r.log 2>&1 &
p=$!
attendi 120 'grep -q PARZIALE /tmp/r.log'
sleep 12   # sei periodi: i tentativi devono diradarsi
grep -q "PARZIALE" /tmp/r.log || { cut -c1-220 /tmp/r.log | grep -v SIMULA.archivia | head -30 | sed "s/^/D| r: /"; fail "con 1 MiB di tetto atteso un risultato parziale"; }
N1=$(grep -c "SIMULA dedup gerarchica" /tmp/r.log)
echo 512 > /tmp/tetto
attendi 180 'grep "SIMULA dedup gerarchica" /tmp/r.log | tail -1 | grep -vq PARZIALE'
sleep 20   # la passata completa non deve ripetersi
kill -TERM $p; wait $p || fail "demone uscito con errore"
grep -E 'tetto di memoria ora|SIMULA dedup|incompleta' /tmp/r.log | cut -c1-260 | sed 's/^/D| ripresa: /' | tail -6
N2=$(grep -c "SIMULA dedup gerarchica" /tmp/r.log)
echo "INFO simulazioni prima=$N1 dopo=$N2"
[ "$N1" -ge 1 ] && [ "$N1" -le 4 ] || fail "con memoria insufficiente i tentativi devono diradarsi ($N1 in 7 periodi)"
grep "SIMULA dedup gerarchica" /tmp/r.log | tail -1 | grep -q PARZIALE && fail "con 512 MiB la passata doveva completarsi"
# I tentativi parziali fra la lettura di N1 e l'aumento del tetto dipendono dal carico della macchina: si contano solo le passate complete.
INC=$(grep -c "dedup gerarchica incompleta" /tmp/r.log)
echo "INFO simulazioni complete=$((N2 - INC)) (totali $N2, incomplete $INC)"
[ $((N2 - INC)) -eq 1 ] || fail "la passata completa e invariata deve eseguirsi una volta sola (complete $((N2 - INC)), totali $N2, incomplete $INC)"
echo "PASSO 5: stato dei file a fette (16 MiB): archiviazione, ripristino, file nuovi e cancellati, --state"
rm -f /mnt/big/grande /mnt/big/c? /mnt/blob/b*
mkdir /mnt/arch; i=1; while [ $i -le 300 ]; do (echo "messaggio $i"; head -c 20000 /tmp/u) > /mnt/arch/f$i; i=$((i+1)); done; sync
(cd /mnt/arch && sha256sum f1 f2 f3 f299) > /tmp/sum
/hyperfsd run /mnt --period 4 --run-for 600 --idle-periods 2 --min-size 10000 --window 4 --restore-hits 2 --max-mem 16 --launch off --throttle off \
  --archive apply --restore apply $OFF --state /tmp/stato > /tmp/s.log 2>&1 &
p=$!
attendi 180 '[ $(grep -c "ARCHIVIATO /mnt/arch/f" /tmp/s.log) -ge 300 ]'
(echo nuovo; head -c 20000 /tmp/u) > /mnt/arch/nuovo; rm /mnt/arch/f300
# si rilegge f1 finche' il demone lo ripristina: sotto carico fanotify puo' perdere eventi
i=0; while [ $i -lt 60 ] && ! grep -q "RIPRISTINATO /mnt/arch/f1 " /tmp/s.log; do echo 3 > /proc/sys/vm/drop_caches; cat /mnt/arch/f1 > /dev/null; sleep 2; i=$((i+1)); done
attendi 120 'grep -q "ARCHIVIATO /mnt/arch/nuovo" /tmp/s.log'
kill -TERM $p; wait $p || fail "demone a fette uscito con errore"
grep -E 'memoria|fette|RINVIATO|RIPRISTINATO|arch/nuovo' /tmp/s.log | cut -c1-200 | sed 's/^/D| fette: /' | head -12
grep -q "fette su disco" /tmp/s.log || fail "lo stato doveva andare a fette"
A=$(grep -c "ARCHIVIATO /mnt/arch/f" /tmp/s.log); U=$(grep "ARCHIVIATO /mnt/arch/f" /tmp/s.log | awk '{print $3}' | sort -u | wc -l)
echo "INFO fette: archiviazioni $A, file distinti $U, stato $(wc -l < /tmp/stato) righe, file nel volume $(find /mnt -type f | wc -l)"
[ $U = 300 ] && [ $A -le 301 ] || fail "attesi 300 file archiviati una volta ($A, $U)"
grep -q "RIPRISTINATO /mnt/arch/f1 " /tmp/s.log || fail "il file riletto doveva essere ripristinato (eventi a fette)"
grep -q "ARCHIVIATO /mnt/arch/nuovo" /tmp/s.log || fail "il file creato a demone acceso doveva essere seguito"
[ $(wc -l < /tmp/stato) = $(find /mnt -type f | wc -l) ] || fail "lo stato salvato non corrisponde ai file presenti"
ls /tmp/hyperfsd-stato.* >/dev/null 2>&1 && fail "le fette dovevano essere rimosse all'uscita"
echo 3 > /proc/sys/vm/drop_caches
(cd /mnt/arch && sha256sum f1 f2 f3 f299) | cmp - /tmp/sum || fail "contenuti cambiati"
dmesg | grep -E 'BUG:|WARNING:|KASAN|Oops|ABORT|CHECKSUM' && fail "messaggi del kernel inattesi"
sync; umount /mnt || fail umount
RES=PASS

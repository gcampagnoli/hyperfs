#!/bin/busybox sh
# Dedup gerarchica con il demone: copie e file con una parte in comune diventano sequenze condivise annidate.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp/ref; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
leaf() { /hyperfs-ctl /mnt stats "$1" | sed -n 's/.*foglia \([0-9]*\).*/\1/p'; }
seqs() { /hyperfs-ctl /mnt info | sed -n 's/^sequenze condivise: \([0-9]*\).*/\1/p'; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
mkdir -p /mnt/d
awk 'BEGIN{srand(5); for(i=0;i<420000;i++) printf "w%d ", int(rand()*60000)}' > /tmp/base
awk 'BEGIN{srand(9); for(i=0;i<300000;i++) printf "q%d ", int(rand()*60000)}' > /tmp/other
cp /tmp/base /mnt/d/c1; cp /tmp/base /mnt/d/c2; cp /tmp/base /mnt/d/c3
( head -c 90000 /tmp/other; tail -c +700001 /tmp/base ) > /mnt/d/parziale
cp /tmp/other /mnt/d/diverso
for f in c1 c2 c3 parziale diverso; do cp /mnt/d/$f /tmp/ref/$f; done
sync
echo "PASSO 1: archiviazione e dedup gerarchica in simulazione (nessun nodo)"
/hyperfsd run /mnt --period 1 --run-for 12 --idle-periods 2 --min-size 100 --window 4 \
  --archive apply --restore off --groups off --launch off --compact off --dict-train off --dedup off --seqdedup sim > /tmp/s.log 2>&1
sed 's/^/D| /' /tmp/s.log | grep -E "dedup gerarchica|non riuscit" | cut -c1-250
for f in c1 c2 c3 parziale diverso; do [ "$(leaf /mnt/d/$f)" = 2 ] || fail "$f doveva essere archiviato"; done
grep -q "SIMULA dedup gerarchica" /tmp/s.log || fail "la simulazione non ha riportato il piano"
[ "$(seqs)" = 0 ] || fail "la simulazione non deve creare sequenze"
R0=$(/hyperfs-ctl /mnt refs /mnt/d/c1 | tail -1); echo "INFO c1 prima: $R0"
echo "PASSO 2: dedup gerarchica applicata"
/hyperfsd run /mnt --period 1 --run-for 12 --idle-periods 2 --min-size 100 --window 4 \
  --archive apply --restore off --groups off --launch off --compact off --dict-train off --dedup off --seqdedup apply > /tmp/d.log 2>&1
sed 's/^/D| /' /tmp/d.log | grep -E "DEDUP GERARCHICA|dedup gerarchica|non riuscit" | cut -c1-300
grep -q "non riuscit" /tmp/d.log && fail "operazione del demone non riuscita"
grep -q "DEDUP GERARCHICA" /tmp/d.log || fail "il demone non ha applicato la dedup gerarchica"
N=$(seqs); echo "INFO sequenze create: $N"
[ "$N" -ge 3 ] || fail "attese almeno 3 sequenze (ho $N)"
/hyperfs-ctl /mnt info | grep -E "^sequenze" | sed 's/^/INFO /'
R1=$(/hyperfs-ctl /mnt refs /mnt/d/c1 | tail -1); echo "INFO c1 dopo: $R1"
/hyperfs-ctl /mnt refs /mnt/d/c1 | grep -q "profondita'=[2-4]" || fail "c1 doveva puntare a un nodo annidato"
/hyperfs-ctl /mnt refs /mnt/d/c1 | grep "^SEQ" > /tmp/r1; /hyperfs-ctl /mnt refs /mnt/d/c2 | grep "^SEQ" > /tmp/r2
cmp /tmp/r1 /tmp/r2 || fail "c1 e c2 devono avere gli stessi riferimenti di primo livello"
echo 3 > /proc/sys/vm/drop_caches
for f in c1 c2 c3 parziale diverso; do cmp /mnt/d/$f /tmp/ref/$f || fail "$f diverso dopo la dedup gerarchica"; done
echo "CONTENUTO_IDENTICO dopo la dedup gerarchica"
echo "PASSO 3: una scrittura ripristina solo quel file; le sequenze restano per gli altri"
printf 'ZZ' | dd of=/mnt/d/c2 bs=1 seek=100000 conv=notrunc 2>/dev/null
[ "$(leaf /mnt/d/c2)" = 0 ] || fail "c2 doveva tornare PLAIN"
[ "$(seqs)" = "$N" ] || fail "le sequenze servono ancora a c1 e c3 ($N -> $(seqs))"
cmp /mnt/d/c1 /tmp/ref/c1 || fail "c1 cambiato"
echo "PASSO 4: rimontaggio e ripasso del demone: niente piu' da fare"
sync; umount /mnt && mount -t hyperfs /dev/vda /mnt || fail remount
[ "$(seqs)" = "$N" ] || fail "dopo il rimontaggio le sequenze sono $(seqs) invece di $N"
for f in c1 c3 parziale diverso; do cmp /mnt/d/$f /tmp/ref/$f || fail "$f diverso dopo il rimontaggio"; done
rm /mnt/d/c1 /mnt/d/c3 /mnt/d/parziale; sync
echo "INFO sequenze dopo la cancellazione: $(seqs)"
[ "$(seqs)" = 0 ] || fail "senza file che le usano le sequenze devono sparire"
dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|Oops|ABORT|CHECKSUM' && fail "messaggi del kernel inattesi"
sync; umount /mnt || fail umount
RES=PASS

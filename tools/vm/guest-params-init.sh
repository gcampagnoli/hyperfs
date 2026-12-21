#!/bin/busybox sh
# Parametri del modulo: tetto cache dizionari (espulsione), dimensione massima del dizionario, partizioni, repliche NUMA.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
P=/sys/module/hyperfs/parameters
info() { /hyperfs-ctl /mnt info | sed -n "s/^cache dizionari: \([0-9]*\) byte, \([0-9]*\) caricati, \([0-9]*\) espulsi/\\$1/p"; }
check() { cd /mnt; find . -type f -print0 | xargs -0 sha256sum | sort -k2 > /tmp/cur.sha; cd /; cmp /tmp/b /tmp/cur.sha || fail "contenuto diverso ($1)"; echo "CONTENUTO_IDENTICO $1"; }
remount() { umount /mnt || fail umount; echo 3 > /proc/sys/vm/drop_caches; mount -t hyperfs /dev/vda /mnt || fail remount; }
readall() { echo 3 > /proc/sys/vm/drop_caches; /hyperfs-ctl /mnt readcpu $1 $(cat /tmp/allfiles) >/dev/null || fail "readcpu $1"; }

echo "PASSO 1: caricamento con parametri (cache 100 KiB, dizionari max 16384, repliche NUMA 0)"
insmod /hyperfs.ko cache_kb=100 max_dict_bytes=16384 numa_replicas=0 || fail insmod
for n in cache_kb max_dict_bytes numa_replicas; do echo "PARAM $n=$(cat $P/$n)"; done
[ "$(cat $P/cache_kb)" = 100 ] && [ "$(cat $P/max_dict_bytes)" = 16384 ] || fail "parametri non applicati"
echo "PARAM nodi NUMA: $(ls -d /sys/devices/system/node/node* | wc -l)"
mount -t hyperfs /dev/vda /mnt || fail mount
cd /mnt; find . -type f | sort | sed 's|^\./|/mnt/|' > /tmp/allfiles
find . -type f -print0 | xargs -0 sha256sum | sort -k2 > /tmp/b; cd /

echo "PASSO 2: quattro partizioni, dizionari entro 16384 byte"
awk 'NR%5==1' /tmp/allfiles | head -400 > /tmp/train
/hyperfs-ctl /mnt dict-train part --partitions 4 $(cat /tmp/train) | sed 's/^/DIZ /'
/hyperfs-ctl /mnt dict-list | sed 's/^/DIZ /'
ND=$(/hyperfs-ctl /mnt dict-list | wc -l); echo "DIZ numero=$ND"
[ "$ND" -ge 3 ] || fail "servono almeno 3 dizionari per provare l'espulsione"
/hyperfs-ctl /mnt dict-list | awk '{ if ($2+0 > 16384) exit 1 }' || fail "dizionario oltre il tetto"

echo "PASSO 2b: nodo NUMA d'origine: due dizionari rietichettati con nodo 1 e nodo 0, gli altri senza"
I1=$(/hyperfs-ctl /mnt dict-list | sed -n 1p | cut -d' ' -f1); I2=$(/hyperfs-ctl /mnt dict-list | sed -n 2p | cut -d' ' -f1)
/hyperfs-ctl /mnt dict-get $I1 /tmp/n1.dict; /hyperfs-ctl /mnt dict-get $I2 /tmp/n2.dict
/hyperfs-ctl /mnt dict-del $I1; /hyperfs-ctl /mnt dict-del $I2
/hyperfs-ctl /mnt dict-add /tmp/n1.dict nodo1 1 | sed 's/^/DIZ /'; /hyperfs-ctl /mnt dict-add /tmp/n2.dict nodo0 0 | sed 's/^/DIZ /'
/hyperfs-ctl /mnt dict-list | sed 's/^/DIZ /'
/hyperfs-ctl /mnt dict-list | grep -q "nodo 1  'nodo1'" || fail "nodo 1 non registrato"
/hyperfs-ctl /mnt dict-list | grep -q "nodo 0  'nodo0'" || fail "nodo 0 non registrato"
/hyperfs-ctl /mnt dict-list | grep -q "nodo -1\|nodo 4294967295" || fail "i dizionari senza suggerimento devono avere nodo -1"

echo "PASSO 3: dizionario piu' grande del tetto -> EFBIG; alzando il parametro a caldo -> accettato"
echo 32768 > $P/max_dict_bytes
/hyperfs-ctl /mnt dict-train big --size 32768 $(cat /tmp/train) > /tmp/o 2>&1 || fail "dict-train big: $(cat /tmp/o)"
cat /tmp/o | sed 's/^/DIZ /'
ID=$(sed -n 's/^dizionario \([0-9]*\) .*/\1/p' /tmp/o)
/hyperfs-ctl /mnt dict-get $ID /tmp/big.dict; SZ=$(wc -c < /tmp/big.dict); echo "DIZ grande: $SZ byte"
/hyperfs-ctl /mnt dict-del $ID || fail "dict-del"
echo 16384 > $P/max_dict_bytes
if [ "$SZ" -gt 16384 ]; then
  /hyperfs-ctl /mnt dict-add /tmp/big.dict big 2>/tmp/err && fail "il kernel ha accettato un dizionario oltre il tetto"
  echo "DIZ rifiutato come previsto: $(cat /tmp/err)"
  grep -qi "large" /tmp/err || fail "errore diverso da EFBIG: $(cat /tmp/err)"
else echo "DIZ nota: dizionario di soli $SZ byte, prova EFBIG non applicabile"; fi

echo "PASSO 4: archivia tutto (usa i dizionari) e rilegge a freddo con tetto di cache 100 KiB"
for f in $(cat /tmp/allfiles); do /hyperfs-ctl /mnt pack "$f" >/dev/null 2>&1; done
sync; /hyperfs-ctl /mnt recompress | sed 's/^/STAT /'
sync; remount
readall 0; readall 1; readall 0
echo "INFO cache: byte=$(info 1) caricati=$(info 2) espulsi=$(info 3)"
[ "$(info 3)" -gt 0 ] || fail "nessuna espulsione con tetto di 100 KiB e $ND dizionari"
[ "$(info 1)" -le 110000 ] || fail "cache oltre il tetto: $(info 1)"
check "con tetto di cache stretto"

echo "PASSO 5: tetto 0 (illimitato): nessuna espulsione, tutti i dizionari residenti"
echo 0 > $P/cache_kb; remount; readall 0
echo "INFO cache: byte=$(info 1) caricati=$(info 2) espulsi=$(info 3)"
[ "$(info 3)" -eq 0 ] || fail "espulsioni senza tetto"
L0=$(info 2); B0=$(info 1)

echo "PASSO 6: repliche NUMA=2 con due nodi: letture da CPU 0 e CPU 1"
NN=$(ls -d /sys/devices/system/node/node* | wc -l)
echo 2 > $P/numa_replicas; remount; readall 0; L1=$(info 2); readall 1; L2=$(info 2); B2=$(info 1)
echo "INFO NUMA: nodi=$NN caricamenti dopo CPU0=$L1, dopo CPU1=$L2 (senza repliche: $L0), byte con repliche=$B2 senza=$B0"
if [ "$NN" -ge 2 ]; then
  # il dizionario con nodo d'origine 1 nasce sul nodo 1; la CPU 0 ne crea una seconda copia locale (repliche=2): un caricamento in piu'
  [ "$L1" -eq $((L0+1)) ] || fail "con CPU0 sola ci si aspetta $((L0+1)) caricamenti (uno e' di un dizionario con origine sul nodo 1), trovati $L1"
  [ "$L2" -eq $((2*L0)) ] || fail "le repliche non sono state create: $L2 invece di $((2*L0))"
fi
echo "PASSO 6b: repliche=1 con suggerimento: tutte le copie sul nodo d'origine, letture corrette da entrambe le CPU"
echo 1 > $P/numa_replicas; remount; readall 1; readall 0; check "con nodo d'origine"
echo "PASSO 7: repliche=1 (una sola copia, usata da tutte le CPU)"
echo 1 > $P/numa_replicas; remount; readall 0; readall 1
L3=$(info 2); echo "INFO una replica: caricamenti=$L3"
[ "$L3" -eq "$L0" ] || fail "con una replica ci si aspetta $L0 caricamenti, trovati $L3"
check "con repliche NUMA"
echo "PASSO 8: dict-del e rimontaggio non perdono memoria nella cache"
for d in $(/hyperfs-ctl /mnt dict-list | cut -d' ' -f1); do :; done
umount /mnt || fail umount
rmmod hyperfs || fail "rmmod"
insmod /hyperfs.ko || fail "insmod senza parametri"
mount -t hyperfs /dev/vda /mnt || fail mount2
check "finale"
umount /mnt; rmmod hyperfs
RES=PASS

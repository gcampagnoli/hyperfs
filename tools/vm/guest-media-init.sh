#!/bin/busybox sh
# Ottimizzazioni per supporto: fusione delle richieste di lettura/scrittura, finestra HDD, discard su SSD, FITRIM.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
rio() { awk '{print $1}' /sys/block/vda/stat; }      # richieste di lettura completate
wio() { awk '{print $5}' /sys/block/vda/stat; }      # richieste di scrittura completate
dio() { awk '{print $12}' /sys/block/vda/stat; }     # richieste di discard completate (se il kernel le espone)
echo "INFO rotational=$(cat /sys/block/vda/queue/rotational) discard_max=$(cat /sys/block/vda/queue/discard_max_bytes) nr_requests=$(cat /sys/block/vda/queue/nr_requests)"
insmod /hyperfs.ko discard=1 ${MODARGS} && mount -t hyperfs /dev/vda /mnt || fail mount
/hyperfs-ctl /mnt info | grep -E "^media" | sed 's/^/INFO /'
SZ=$(stat -c %s /mnt/big.bin)
sha256sum /mnt/big.bin | cut -d' ' -f1 > /tmp/sha.big
umount /mnt; mount -t hyperfs /dev/vda /mnt; echo 3 > /proc/sys/vm/drop_caches

echo "PASSO 1: lettura sequenziale di un file PLAIN di $SZ byte"
r0=$(rio); t0=$(awk '{print int($1*100)}' /proc/uptime)
dd if=/mnt/big.bin of=/dev/null bs=1M 2>/dev/null
t1=$(awk '{print int($1*100)}' /proc/uptime); r1=$(rio)
echo "STAT lettura_PLAIN richieste=$((r1-r0)) tempo=$(( (t1-t0)*10 ))ms"

echo "PASSO 2: lettura sequenziale dello stesso file dopo l'archiviazione PACKED"
/hyperfs-ctl /mnt pack /mnt/big.bin | sed 's/^/INFO /'
umount /mnt; mount -t hyperfs /dev/vda /mnt; echo 3 > /proc/sys/vm/drop_caches
r0=$(rio); t0=$(awk '{print int($1*100)}' /proc/uptime)
dd if=/mnt/big.bin of=/dev/null bs=1M 2>/dev/null
t1=$(awk '{print int($1*100)}' /proc/uptime); r1=$(rio)
echo "STAT lettura_PACKED richieste=$((r1-r0)) tempo=$(( (t1-t0)*10 ))ms"
[ "$(sha256sum /mnt/big.bin | cut -d' ' -f1)" = "$(cat /tmp/sha.big)" ] || fail "contenuto diverso (PACKED)"
echo "CONTENUTO_IDENTICO passo2"

echo "PASSO 3: scrittura sequenziale di 48 MB"
w0=$(wio); t0=$(awk '{print int($1*100)}' /proc/uptime)
dd if=/dev/urandom of=/mnt/nuovo.bin bs=1M count=48 2>/dev/null; sync
t1=$(awk '{print int($1*100)}' /proc/uptime); w1=$(wio)
echo "STAT scrittura richieste=$((w1-w0)) tempo=$(( (t1-t0)*10 ))ms"
sha256sum /mnt/nuovo.bin | cut -d' ' -f1 > /tmp/sha.nuovo

echo "PASSO 4: cancellazione e discard"
/hyperfs-ctl /mnt info | grep -E "^media" | sed 's/^/INFO prima: /'
rm -f /mnt/nuovo.bin; sync; sync
/hyperfs-ctl /mnt info | grep -E "^media" | sed 's/^/INFO dopo: /'
DR=$(/hyperfs-ctl /mnt info | sed -n 's/^media:.*attivo: \([0-9]*\) run.*/\1/p')
echo "STAT discard_run=$DR"

echo "PASSO 5: fstrim"
dd if=/dev/urandom of=/mnt/tmp2.bin bs=1M count=32 2>/dev/null; sync; rm -f /mnt/tmp2.bin; sync
/hyperfs-ctl /mnt trim 2>&1 | sed 's/^/INFO /'
/hyperfs-ctl /mnt info | grep -E "^media" | sed 's/^/INFO trim: /'
[ "$(sha256sum /mnt/big.bin | cut -d' ' -f1)" = "$(cat /tmp/sha.big)" ] || fail "contenuto diverso dopo trim"
dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|Oops|ABORT|CHECKSUM' && fail "messaggi del kernel inattesi"
sync; umount /mnt || fail umount
RES=PASS

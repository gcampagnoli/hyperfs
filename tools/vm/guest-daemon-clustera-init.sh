#!/bin/busybox sh
# hyperfsd crea i dizionari dal raggruppamento (apply) e archivia usandoli.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
stored() { /hyperfs-ctl /mnt info | sed -n 's/^PACKED:.* \([0-9]*\) memorizzati/\1/p'; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
cd /mnt; find . -type f -print0 | xargs -0 sha256sum | sort -k2 > /tmp/b; cd /
[ "$(/hyperfs-ctl /mnt dict-list | wc -l)" -eq 0 ] || fail "il volume doveva partire senza dizionari"
echo "PASSO 1: il demone con --dict-train apply --dict-cluster apply (nessun dizionario nel volume)"
/hyperfsd run /mnt --period 1 --run-for ${RUNFOR:-90} --idle-periods 2 --min-size 1024 --window 4 \
  --archive apply --restore off --groups off --launch off --compact off \
  --dict-train apply --dict-cluster apply --dict-partitions 4 --dict-min-kb 256 > /tmp/d.log 2>&1
echo "demone uscito con $?"
sed 's/^/D| /' /tmp/d.log | grep -E "raggruppamento|ADDESTRAT|SIMULA|dizionari|parametri|non riuscit" | cut -c1-400
echo "STAT dizionari_nel_volume=$(/hyperfs-ctl /mnt dict-list | wc -l)"
grep -q "ADDESTRATI .* dizionari da raggruppamento" /tmp/d.log || fail "il demone non ha creato i dizionari del raggruppamento"
[ "$(/hyperfs-ctl /mnt dict-list | wc -l)" -ge 8 ] || fail "troppo pochi dizionari nel volume"
/hyperfs-ctl /mnt dict-list | sed 's/^/DIZ /'
/hyperfs-ctl /mnt info | sed 's/^/INFO /'
echo "STAT archiviati=$(grep -c 'ARCHIVIATO' /tmp/d.log)"
/hyperfs-dictstat /mnt | sed 's/^/STAT /'
echo 3 > /proc/sys/vm/drop_caches
cd /mnt; find . -type f -print0 | xargs -0 sha256sum | sort -k2 > /tmp/cur.sha; cd /
cmp /tmp/b /tmp/cur.sha || fail "contenuto diverso"; echo "CONTENUTO_IDENTICO"
umount /mnt || fail umount
RES=PASS

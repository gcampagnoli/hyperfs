#!/bin/busybox sh
# Cancellazioni a volume pieno con uno snapshot: file PACKED (molti chunk e riferimenti), nessun ABORT ammesso.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
mkdir /mnt/p /mnt/q
# testo compressibile e diverso da file a file, scritto a pezzi cosi' ogni file ha molti chunk
i=0; while [ $i -lt ${NFILES:-150} ]; do
  seq $((i*997)) $((i*997+${LINES:-3000})) | sed "s/\$/ riga di prova numero $i/" > /mnt/p/f$i || fail scrittura
  i=$((i+1)); done
sync
/hyperfs-ctl /mnt pack /mnt/p >/dev/null 2>&1 || for f in /mnt/p/*; do /hyperfs-ctl /mnt pack $f >/dev/null || fail pack; done
sync
echo "INFO impacchettati: $(df -k /mnt | awk 'NR==2{print $3}') KiB usati"
/hyperfs-ctl /mnt snap-create s1 >/dev/null || fail snapshot
# riempi con dati incomprimibili e poi con file che si cancellano
i=0; while dd if=/dev/urandom of=/mnt/q/r$i bs=64k count=4 2>/dev/null; do i=$((i+1)); done
sync
echo "INFO pieno: $(df -k /mnt | awk 'NR==2{print $4}') KiB liberi"
n=0; fin=
for f in /mnt/p/*; do
  rm $f 2>/dev/null; n=$((n+1))
  [ $((n%10)) = 0 ] && sync
  dmesg | grep -q 'hyperfs: ABORT' && { fin=1; break; }
done; sync
dmesg | grep 'hyperfs: ABORT' | sed 's/^/INFO /'
echo "INFO cancellati $n file, liberi $(df -k /mnt | awk 'NR==2{print $4}') KiB"
[ -z "$fin" ] || fail "ABORT dopo $n cancellazioni"
rm -rf /mnt/q; sync
umount /mnt || fail umount
mount -t hyperfs /dev/vda /mnt || fail rimontaggio
umount /mnt || fail umount2
RES=PASS

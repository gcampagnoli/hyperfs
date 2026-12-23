#!/bin/busybox sh
# Archiviazione con base64 decodificato: contenuto identico in lettura intera e parziale, ripristino, modifiche, snapshot.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'dmesg | grep -E "BUG|WARNING|KASAN|circular|ABORT|Oops|CHECKSUM" | head; echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
remount() { umount /mnt || fail umount; echo 3 > /proc/sys/vm/drop_caches; mount -t hyperfs /dev/vda /mnt || fail rimontaggio; }
check() { (cd /mnt/mail && sha256sum -c /tmp/sums 2>/dev/null | grep -v ': OK$') > /tmp/bad; [ -s /tmp/bad ] && { head -5 /tmp/bad; fail "contenuto diverso: $1"; }; echo "IDENTICO $1"; }
pieces() {	# letture parziali a posizioni sparse
	for f in /mnt/mail/m06-1 /mnt/mail/grande /mnt/mail/due /mnt/mail/larga /mnt/mail/m00-0; do
		for s in 0 1 7 20 29 31 60 100 700; do echo "$s $(dd if=$f bs=4096 skip=$s count=1 2>/dev/null | sha256sum)"; done
		for o in 1 999 120830 123456 200001; do echo "$o $(dd if=$f bs=1 skip=$o count=37 2>/dev/null | sha256sum)"; done
	done
}
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
(cd /mnt/mail && sha256sum * > /tmp/sums); pieces > /tmp/pieces
echo "STAT plain_KiB=$(df -k /mnt | awk 'END{print $3}')"
/hyperfs-b64reject /mnt /mnt/negativo || fail "richieste malformate"
for f in /mnt/mail/*; do
	/hyperfs-ctl /mnt pack --no-dict --base64 $f > /tmp/o 2>&1 || { cat /tmp/o; fail "pack $f"; }
done
grep -q "campate" /tmp/o
sync; /hyperfs-ctl /mnt info | grep -E "^PACKED|sequenze" | sed 's/^/INFO /'
echo "STAT packed_KiB=$(df -k /mnt | awk 'END{print $3}')"
check "dopo archiviazione"; remount; check "dopo rimontaggio"
remount; pieces > /tmp/pieces2; cmp /tmp/pieces /tmp/pieces2 || fail "letture parziali"; echo IDENTICO letture parziali
remount; for i in 1 2 3 4; do check "concorrente $i" & done; wait
/hyperfs-ctl /mnt snap-create prima >/dev/null || fail snapshot
for f in m06-0 m07-1 due larga; do /hyperfs-ctl /mnt unpack /mnt/mail/$f || fail "unpack $f"; done
remount; check "dopo ripristino"
echo coda >> /mnt/mail/m06-2 || fail append; printf X | dd of=/mnt/mail/grande bs=1 seek=500000 conv=notrunc 2>/dev/null || fail scrittura
truncate -s 1234 /mnt/mail/m08-0 || fail truncate
(cd /mnt/mail && sha256sum * > /tmp/sums); remount; check "dopo modifiche"
rm /mnt/mail/m06-* /mnt/mail/m07-* /mnt/mail/senza-testo || fail rm
(cd /mnt/mail && sha256sum * > /tmp/sums)
# riarchiviazione a campate piccole (1 MiB) del file grande
HYPERFS_PACK_SPAN_KB=1024 /hyperfs-ctl /mnt pack --no-dict --base64 /mnt/mail/grande | sed 's/^/CAMPATE /' || fail campate
/hyperfs-ctl /mnt snap-delete prima >/dev/null || fail "elimina snapshot"
remount; check "dopo cancellazioni e campate"
/hyperfs-ctl /mnt info | grep -E "^PACKED|sequenze" | sed 's/^/INFO /'
# il demone: ripristina tutto a mano, poi archivia lui con --base64 on e la deduplicazione gerarchica
for f in /mnt/mail/*; do /hyperfs-ctl /mnt unpack $f >/dev/null 2>&1; done
for i in 1 2 3; do cp /mnt/mail/m05-0 /mnt/mail/copia$i || fail copia; done; sync
(cd /mnt/mail && sha256sum * > /tmp/sums)
/hyperfsd run /mnt --period 1 --run-for 60 --idle-periods 2 --min-size 1024 --window 4 --archive apply --restore off \
  --groups off --launch off --compact off --dict-train off --base64 on ${SEQ} > /tmp/d.log 2>&1
echo "STAT demone=$? archiviati=$(grep -c ARCHIVIATO /tmp/d.log) non_riusciti=$(grep -c 'non riuscit' /tmp/d.log)"
grep -iE "gerarchic|sequenz|non riuscit" /tmp/d.log | tail -4 | cut -c1-300 | sed 's/^/STAT /'
/hyperfs-ctl /mnt info | grep -E "^PACKED|sequenze" | sed 's/^/INFO /'
remount; check "dopo il demone"
umount /mnt || fail umount
RES=PASS

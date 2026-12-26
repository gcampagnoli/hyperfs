#!/bin/busybox sh
# Codec caricati come moduli: il codec esadecimale si carica da solo alla prima archiviazione e al montaggio; senza il
# modulo il volume che lo usa non si monta; in uso non si scarica.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp /sbin; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
drop() { sync; echo 3 > /proc/sys/vm/drop_caches; }
ctl() { /hyperfs-ctl /mnt "$@"; }
mnt() { mount -t hyperfs /dev/vda /mnt; }
M=/lib/modules/$(uname -r)
loaded() { grep -q '^hyperfs_codec_hex ' /proc/modules; }
check() { drop; for f in /mnt/c/*; do cmp $f /files/${f##*/} || fail "$1: ${f##*/} diverso"; done; echo "IDENTICI $1"; }

insmod /hyperfs.ko || fail insmod
mnt || fail mount
mkdir /mnt/c; cp /files/* /mnt/c/; sync
loaded && fail "codec gia' caricato"
echo "== senza modulo non si archivia"
mv $M/hyperfs_codec_hex.ko /tmp/hex.ko
ctl pack --hex /mnt/c/lf.hex > /tmp/o 2>&1 && fail "archiviazione riuscita senza il codec"; cat /tmp/o
check "dopo il rifiuto"
mv /tmp/hex.ko $M/hyperfs_codec_hex.ko

echo "== caricamento automatico alla prima archiviazione"
ctl pack --hex /mnt/c/originale.bin >/dev/null || fail "pack originale"
sync; U0=$(df -k /mnt | tail -1 | awk '{print $3}')
ctl pack --hex /mnt/c/lf.hex >/dev/null || fail "pack lf"
loaded || fail "il codec non si e' caricato"
ctl pack --hex --base64 /mnt/c/crlf.hex >/dev/null || fail "pack crlf"
ctl pack --hex --base64 /mnt/c/misto.txt >/dev/null || fail "pack misto"
sync; echo "INFO blocchi in KiB: prima $U0, dopo $(df -k /mnt | tail -1 | awk '{print $3}')"
check "archiviati"
rmmod hyperfs_codec_hex 2>/dev/null && fail "scaricato un codec in uso"

echo "== rimontaggio: il montaggio richiede il codec"
umount /mnt || fail umount
rmmod hyperfs_codec_hex || fail "rmmod dopo lo smontaggio"
mv $M/hyperfs_codec_hex.ko /tmp/hex.ko
mnt 2>/dev/null && fail "montato senza il codec"
dmesg | grep -q 'il volume usa il codec 2' || fail "manca il messaggio sul codec"
mv /tmp/hex.ko $M/hyperfs_codec_hex.ko
mnt || fail "montaggio con caricamento automatico"
loaded || fail "codec non caricato al montaggio"
check "dopo il rimontaggio"
echo "== scrittura parziale e ripristino"
for f in lf.hex crlf.hex; do echo X | dd of=/mnt/c/$f bs=1 seek=5000 conv=notrunc 2>/dev/null; echo X | dd of=/files/$f bs=1 seek=5000 conv=notrunc 2>/dev/null; done
check "scritture sopra la base"
ctl unpack /mnt/c/lf.hex >/dev/null || fail unpack
check "ripristinato"
mkdir /mnt/ref; cp /files/* /mnt/ref/; sync
dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|possible recursive|inconsistent lock|Oops|hung task|CHECKSUM' && fail "messaggi del kernel inattesi"
umount /mnt
RES=PASS

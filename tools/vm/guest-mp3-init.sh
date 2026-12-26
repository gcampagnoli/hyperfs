#!/bin/busybox sh
# Foglia PACKED con codec MP3: archiviazione per gruppi di somiglianza, divisione di un gruppo, letture a caso,
# rimontaggio, scrittura parziale, ripristino, cancellazione (riferimenti ai modelli) e demone.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp /sbin; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
drop() { sync; echo 3 > /proc/sys/vm/drop_caches; }
mnt() { mount -t hyperfs /dev/vda /mnt; }
M=/lib/modules/$(uname -r)
check() { drop; for f in /mnt/c/*.mp3; do cmp $f /mnt/ref/${f##*/} || fail "$1: ${f##*/} diverso"; done; echo "IDENTICI $1"; }
used() { sync; df -k /mnt | tail -1 | awk '{print $3}'; }

insmod /hyperfs.ko || fail insmod
mnt || fail mount
mkdir /mnt/c /mnt/ref /mnt/d; cp /files/*.mp3 /mnt/c/; cp /files/*.mp3 /mnt/ref/; sync
U0=$(used)
echo "== scelta automatica: pochi brani non ripagano un modello"
mkdir /mnt/a; cp /files/b01.mp3 /files/b02.mp3 /mnt/a/; sync
/hyperfs-mp3 /mnt /mnt/a > /tmp/auto || fail "hyperfs-mp3 auto"; cat /tmp/auto
grep -q 'niente modello' /tmp/auto || fail "manca la rinuncia al modello"
[ -z "$(/hyperfs-ctl /mnt dict-list)" ] || fail "modello creato lo stesso"
drop; cmp /mnt/a/b01.mp3 /files/b01.mp3 || fail "senza modello: diverso"
rm -r /mnt/a; sync
echo "== primo giro: meta' dei brani, un gruppo solo"
n=0; FIRST=""; for f in /mnt/c/*.mp3; do n=$((n+1)); [ $n -le 5 ] && FIRST="$FIRST $f"; done
/hyperfs-mp3 /mnt --model on --group-mb 1000 --state /tmp/mp3.tsv $FIRST || fail "hyperfs-mp3 (1)"
grep -q '^hyperfs_codec_mp3 ' /proc/modules || fail "il codec non si e' caricato"
check "primo giro"
/hyperfs-ctl /mnt dict-list
echo "== secondo giro: tutti, il gruppo supera il limite e si divide"
/hyperfs-mp3 /mnt --model on --group-mb ${GROUP_MB:-12} --state /tmp/mp3.tsv /mnt/c || fail "hyperfs-mp3 (2)"
check "secondo giro"
/hyperfs-ctl /mnt dict-list
U1=$(used); echo "INFO occupazione in KiB: prima $U0, dopo $U1 (le copie di controllo sono comprese)"
echo "== letture a caso di 4 KiB, a freddo"
drop; F=$(ls /mnt/c/*.mp3 | head -1)
S=$(date +%s%N 2>/dev/null)
for o in 700 3 1500 40 991 2 1203 88 450 21; do
	drop
	A=$(dd if=$F bs=4096 skip=$o count=1 2>/dev/null | md5sum); B=$(dd if=/mnt/ref/${F##*/} bs=4096 skip=$o count=1 2>/dev/null | md5sum)
	[ "$A" = "$B" ] || fail "lettura al blocco $o diversa"
done
echo "INFO 10 letture a freddo fatte"
drop; T0=$(cut -d' ' -f1 /proc/uptime); cat $F >/dev/null; T1=$(cut -d' ' -f1 /proc/uptime)
echo "INFO lettura intera di $(stat -c %s $F) byte: da $T0 a $T1 s"
echo "== modello in uso non cancellabile; rimontaggio"
ID=$(/hyperfs-ctl /mnt dict-list | head -1 | cut -d' ' -f1)
/hyperfs-ctl /mnt dict-del $ID 2>/dev/null && fail "cancellato un modello in uso"
umount /mnt || fail umount
rmmod hyperfs_codec_mp3 || fail "rmmod dopo lo smontaggio"
mnt || fail "montaggio con caricamento automatico"
check "dopo il rimontaggio"
echo "== scrittura parziale, ripristino, cancellazione"
set -- /mnt/c/*.mp3
for f in $1 $2; do echo XYZ | dd of=$f bs=1 seek=300000 conv=notrunc 2>/dev/null; echo XYZ | dd of=/mnt/ref/${f##*/} bs=1 seek=300000 conv=notrunc 2>/dev/null; done
check "scritture sopra la base"
/hyperfs-ctl /mnt unpack $2 >/dev/null || fail unpack
/hyperfs-ctl /mnt unpack $3 >/dev/null || fail "unpack 3"
check "ripristinati"
rm $4 /mnt/ref/${4##*/} || fail rm
check "dopo una cancellazione"
echo "== demone"
cp /files/demone.bin /mnt/d/nuovo.mp3; cp /files/demone.bin /tmp/demone.ref; sync
/hyperfsd run /mnt/d --period 1 --run-for 14 --idle-hours 0.00083 --min-size 100 --mp3 apply --archive apply --restore off --state-dir /tmp 2>&1 | grep -E 'mp3|ARCHIVIATO' | head -5
/hyperfs-ctl /mnt stats /mnt/d/nuovo.mp3 | head -3
drop; cmp /mnt/d/nuovo.mp3 /tmp/demone.ref || fail "file del demone diverso"
mv /mnt/d/nuovo.mp3 /mnt/c/zz-demone.mp3; cp /tmp/demone.ref /mnt/ref/zz-demone.mp3; check "finale"
dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|possible recursive|inconsistent lock|Oops|hung task|CHECKSUM' && fail "messaggi del kernel inattesi"
umount /mnt || fail "umount finale"
RES=PASS

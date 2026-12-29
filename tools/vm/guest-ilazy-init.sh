#!/bin/busybox sh
# Inode differiti: cio' che il commit non ha ancora scritto deve essere gia' visibile (anche dopo aver scartato gli inode
# dalla memoria), sopravvivere allo smontaggio e, dopo fsync, a uno spegnimento senza sync. Fase 1 e 2: due avvii.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
fine() { dmesg | grep -E 'BUG|WARNING:|KASAN|circular locking|recursive locking|inconsistent lock|Oops|ABORT|blocked for more' && exit 1; RES=PASS; }
insmod /hyperfs.ko lazy_inode=1 && mount -t hyperfs /dev/vda /mnt || fail mount
[ "$(cat /sys/module/hyperfs/parameters/lazy_inode)" = Y ] || fail "lazy_inode spento"
FMT='%n %f %h %s %u %g %Y'
quadro() { ( cd /mnt && find . | sort | xargs stat -c "$FMT" ); }
if tr ' ' '\n' < /proc/cmdline | grep -qx fase=2; then
	[ "$(stat -c "$FMT" /mnt/durevole /mnt/dd)" = "$(cat /mnt/atteso)" ] || { stat -c "$FMT" /mnt/durevole /mnt/dd; cat /mnt/atteso; fail "fsync non durevole"; }
	echo "== dopo lo spegnimento: stato dell'fsync presente"
	umount /mnt || fail umount
	fine; exit 0
fi
# 1. cartelle modificate, lette di nuovo prima del commit (entro 5 s)
for d in $(seq 1 40); do mkdir /mnt/d$d; done
sync
for d in $(seq 1 40); do for f in $(seq 1 20); do echo "$d $f" > /mnt/d$d/f$f; done; mkdir /mnt/d$d/s; rm /mnt/d$d/f1; mv /mnt/d$d/f2 /mnt/d$(( d % 40 + 1 ))/m$d; ln /mnt/d$d/f3 /mnt/d$d/l; chmod 700 /mnt/d$d/s; done
quadro > /tmp/a
echo 2 > /proc/sys/vm/drop_caches
quadro > /tmp/b
diff /tmp/a /tmp/b || fail "dopo drop_caches"
echo "== inode riletti prima del commit: uguali ($(wc -l < /tmp/a))"
# 2. commit, poi rimontaggio
sync; echo 2 > /proc/sys/vm/drop_caches; quadro > /tmp/b; diff /tmp/a /tmp/b || fail "dopo il commit"
for d in $(seq 1 40); do rm /mnt/d$d/f4; chmod 750 /mnt/d$d; done
quadro > /tmp/a
umount /mnt || fail umount
mount -t hyperfs /dev/vda /mnt || fail rimontaggio
quadro > /tmp/b; diff /tmp/a /tmp/b || fail "dopo il rimontaggio"
echo "== dopo il rimontaggio: uguali"
# 3. volume quasi pieno: si scrive subito, nessun errore del file system
i=0; while dd if=/dev/zero bs=64k count=16 of=/mnt/grande$i 2>/dev/null; do i=$((i+1)); [ $i -gt 500 ] && fail "mai ENOSPC"; done
for d in $(seq 1 40); do rm /mnt/d$d/f5 || fail "rm a volume pieno"; chmod 755 /mnt/d$d || fail "chmod a volume pieno"; done
sync; rm -f /mnt/grande*
echo "== volume pieno superato ($i file)"
# 4. fsync e spegnimento senza sync
mkdir /mnt/dd; echo uno > /mnt/durevole; sync
echo due >> /mnt/durevole; chmod 600 /mnt/durevole; touch /mnt/dd/x; rm /mnt/dd/x
stat -c "$FMT" /mnt/durevole /mnt/dd > /mnt/atteso
# un file cancellato ma ancora aperto allo spegnimento: al montaggio dopo e' un orfano da liberare (lo controlla fsck)
dd if=/dev/zero of=/mnt/orfano bs=64k count=4 2>/dev/null; sync; exec 7</mnt/orfano; rm /mnt/orfano
fsync /mnt/atteso /mnt/durevole /mnt/dd || fail fsync
fine
echo "HYPERFS_TEST_RESULT=$RES"; reboot -nf	# -n: senza sync

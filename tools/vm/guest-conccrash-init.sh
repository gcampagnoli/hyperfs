#!/bin/busybox sh
# Carico CONCORRENTE su dm-log-writes: scrittori che fanno fsync (e marcano il log quando ritorna) mentre altri processi
# creano, cancellano, rinominano, archiviano e fanno snapshot. Esercita il commit che scrive mentre si modifica.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin:/usr/bin
mkdir -p /etc /mnt; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
trap 'echo "HYPERFS_GUEST_DONE"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
insmod /dm-log-writes.ko || fail "dm-log-writes"
insmod /hyperfs.ko ${MODARGS} || fail insmod
SECT=$(cat /sys/block/vda/size)
dmsetup create lw --noudevsync --table "0 $SECT log-writes /dev/vda /dev/vdb" || fail "dmsetup"
DEV=/dev/dm-0; [ -b $DEV ] || { mknod $DEV b $(cut -d: -f1 /sys/block/dm-0/dev) $(cut -d: -f2 /sys/block/dm-0/dev); }
mount -t hyperfs $DEV /mnt || fail mount
dmsetup message lw 0 mark inizio
echo; echo "MONTATO"
mkdir -p /mnt/durable /mnt/churn
writer() {	# $1 = numero: ogni file, una volta confermato da fsync, non si tocca piu'
	n=0
	while [ $n -lt ${ITER:-60} ]; do
		n=$((n + 1)); f=f_$1_$n
		dd if=/pat bs=4096 skip=$(((n * 7 + $1 * 13) % 200)) count=$((1 + (n + $1) % 9)) of=/mnt/durable/$f conv=fsync 2>/dev/null || { echo "FALLITO: fsync $f"; return; }
		dmsetup message lw 0 mark $f
		echo "DURABLE $f $(sha256sum < /mnt/durable/$f | cut -d' ' -f1)"
	done
}
churn() {	# $1 = numero: rumore che non deve corrompere niente
	d=/mnt/churn/w$1; mkdir -p $d
	while [ ! -e /tmp/stop ]; do
		f=$d/x$((RANDOM % 30))
		case $((RANDOM % 9)) in
		0) dd if=/pat bs=4096 skip=$((RANDOM % 200)) count=$((1 + RANDOM % 30)) of=$f 2>/dev/null ;;
		1) echo "riga" >> $f ;;
		2) mv -f $f $d/y$((RANDOM % 30)) 2>/dev/null ;;
		3) rm -f $f $d/y$((RANDOM % 30)) ;;
		4) truncate -s $((RANDOM % 60000)) $f 2>/dev/null ;;
		5) ln -f $f $d/h$((RANDOM % 8)) 2>/dev/null ;;
		6) mkdir -p $d/s$((RANDOM % 5)); [ $((RANDOM % 4)) = 0 ] && rm -rf $d/s* ;;
		7) /hyperfs-ctl /mnt pack $f >/dev/null 2>&1 ;;
		8) echo y | dd of=$f bs=1 seek=$((RANDOM % 4000)) conv=notrunc 2>/dev/null ;;
		esac
	done
}
snaps() {
	i=0
	while [ ! -e /tmp/stop ]; do
		i=$((i + 1))
		/hyperfs-ctl /mnt snap-create s$i >/dev/null 2>&1
		sleep 1
		[ $i -gt 2 ] && /hyperfs-ctl /mnt snap-delete s$((i - 2)) >/dev/null 2>&1
	done
}
for w in 1 2 3 4 5 6; do churn $w & done
[ "${SNAPS:-1}" = 1 ] && snaps &
for w in 1 2 3 4 5 6 7 8; do writer $w & eval P$w=$!; done
wait $P1 $P2 $P3 $P4 $P5 $P6 $P7 $P8
touch /tmp/stop; wait
dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|possible recursive|inconsistent lock|Oops|ABORT|CHECKSUM|blocked for more' && fail "messaggi del kernel"
sync
dmsetup message lw 0 mark fine

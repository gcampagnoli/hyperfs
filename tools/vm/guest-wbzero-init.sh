#!/bin/busybox sh
# Azzeramento della coda (truncate) mentre la scrittura della stessa pagina e' in volo. L'host rallenta il disco con un
# limite di banda condiviso con un secondo disco (vdb): riempito quello, le scritture su vda restano ferme qualche secondo.
# La VM si spegne senza sync (poweroff -n): su disco resta lo stato del commit di fsync, che l'host controlla.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
fail() { echo "FALLITO: $*"; poweroff -n -f; }
# il flusher non deve riscrivere f prima del commit di g (con 0 si sveglia subito, non mai)
echo 360000 > /proc/sys/vm/dirty_writeback_centisecs
echo 360000 > /proc/sys/vm/dirty_expire_centisecs
insmod /hyperfs.ko || fail insmod
mount -t hyperfs /dev/vda /mnt || fail mount
# Tutto, da dd di f al commit di g, deve stare nei 5 s del commit periodico di HyperFS (HFS_COMMIT_DELAY), che scrive
# anche i dati e riscriverebbe la pagina: prima si lascia scadere quello eventualmente gia' in programma, poi si riempie
# il secchio (una sola richiesta diretta su vdb, che passa subito e tiene ferme le successive per 3 s) e solo dopo si sporca f.
sync; sleep 6; sync
dd if=/dev/zero of=/dev/vdb bs=768k count=1 oflag=direct 2>/dev/null || fail vdb
dd if=/pat of=/mnt/f bs=4096 count=19 2>/dev/null || fail scrittura
/wbzero /mnt/f /mnt/g 10722 || fail wbzero
[ "$(stat -c %s /mnt/f)" = 10722 ] || fail dimensione
dmesg | grep -E 'BUG:|WARNING:|KASAN|possible |Oops|ABORT|CHECKSUM' && fail "messaggi del kernel"
echo HYPERFS_GUEST_DONE
poweroff -n -f

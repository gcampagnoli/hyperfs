#!/bin/busybox sh
# Troncamento interrotto a meta': si sincronizza mentre il truncate e' fra la nuova dimensione e la liberazione dei
# blocchi (la variante di prova del modulo vi aspetta), poi l'host uccide la VM e controlla il disco.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
insmod /hyperfs.ko || { echo "FALLITO insmod"; poweroff -f; }
mount -t hyperfs /dev/vda /mnt || { echo "FALLITO mount"; poweroff -f; }
dd if=/dev/urandom of=/mnt/f bs=4096 count=8 2>/dev/null; sync
dd if=/dev/urandom of=/mnt/f bs=4096 count=1 conv=notrunc 2>/dev/null	# pagina 0 sporca: il sync riscrivera' l'inode
truncate -s 4096 /mnt/f &
sleep 1
sync
echo ORA
sleep 1000

#!/bin/busybox sh
# Molti scrittori con fsync concorrenti; la VM viene uccisa dall'host. Un file si annuncia solo dopo che il suo fsync e' tornato.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
B=$(tr ' ' '\n' < /proc/cmdline | sed -n 's/^boot=//p')
insmod /hyperfs.ko || { echo "FALLITO insmod"; poweroff -f; }
mount -t hyperfs /dev/vda /mnt || { echo "FALLITO mount"; poweroff -f; }
echo "MONTATO"
mkdir -p /mnt/durable /mnt/churn
writer() {
  n=0
  while [ $n -lt 1500 ]; do
    n=$((n+1)); f=f_${B}_$1_$n
    dd if=/pat bs=4096 skip=$(((n + $1 * 13) % 200)) count=$((1 + n % 7)) of=/mnt/durable/$f conv=fsync 2>/dev/null || { echo "FALLITO scrittura $f"; return; }
    echo "DURABLE $f $(sha256sum < /mnt/durable/$f | cut -d' ' -f1)"
    dd if=/pat bs=4096 count=$((n % 5)) of=/mnt/churn/c$1_$((n % 9)) 2>/dev/null
    [ $((n % 4)) = 0 ] && rm -f /mnt/churn/c$1_$((n % 7))
  done
}
for t in $(seq 1 16); do writer $t & done
wait
echo FINITO
sleep 1000

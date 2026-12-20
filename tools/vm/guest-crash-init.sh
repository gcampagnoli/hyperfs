#!/bin/busybox sh
# Carico infinito di scrittura: la VM viene uccisa dall'host in un punto casuale.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
insmod /hyperfs.ko || { echo "FALLITO insmod"; poweroff -f; }
mount -t hyperfs /dev/vda /mnt || { echo "FALLITO mount"; poweroff -f; }
echo "MONTATO"
mkdir -p /mnt/durable /mnt/churn
n=$(ls /mnt/durable | wc -l)
while :; do
  n=$((n+1))
  # file che deve sopravvivere: dati, sync, e solo dopo si annuncia
  dd if=/pat bs=4096 skip=$((n % 200)) count=$((1 + n % 9)) of=/mnt/durable/f_$n 2>/dev/null
  sync
  echo "DURABLE f_$n $(sha256sum < /mnt/durable/f_$n | cut -d' ' -f1)"
  # rumore: creazione, riscrittura, rinomina, cancellazione, directory, truncate
  d=/mnt/churn/d$((n % 7)); mkdir -p $d
  for k in 1 2 3 4 5 6; do
    f=$d/x$((RANDOM % 40))
    case $((RANDOM % 6)) in
      0) dd if=/pat bs=4096 skip=$((RANDOM % 200)) count=$((1 + RANDOM % 20)) of=$f 2>/dev/null ;;
      1) echo "riga $n $k" >> $f ;;
      2) mv -f $f $d/y$((RANDOM % 40)) 2>/dev/null ;;
      3) rm -f $f ;;
      4) truncate -s $((RANDOM % 50000)) $f 2>/dev/null ;;
      5) ln -f $f $d/h$((RANDOM % 10)) 2>/dev/null ;;
    esac
  done
done

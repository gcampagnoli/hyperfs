#!/bin/busybox sh
# Esportazione NFS: server e client nella stessa VM. Il client lavora su HyperFS esportato; poi il server smonta e
# rimonta il volume mentre il client tiene i suoi handle.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /nfs /tmp /var/lib/nfs/v4recovery /run; ln -sf /proc/mounts /etc/mtab
echo 'root:x:0:0::/:/bin/sh' > /etc/passwd; echo 'root:x:0:' > /etc/group
printf 'passwd: files\ngroup: files\nhosts: files\n' > /etc/nsswitch.conf
echo '127.0.0.1 localhost' > /etc/hosts
printf 'udp tpi_clts v inet udp - -\ntcp tpi_cots_ord v inet tcp - -\n' > /etc/netconfig
printf 'tcp 6 TCP\nudp 17 UDP\n' > /etc/protocols; printf 'nfs 2049/tcp\n' > /etc/services
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; dmesg | tail -20; exit 1; }
drop() { sync; echo 3 > /proc/sys/vm/drop_caches; }

insmod /hyperfs.ko || fail insmod
mount -t hyperfs /dev/vda /mnt || fail mount
ifconfig lo 127.0.0.1 up || fail lo
mount -t nfsd nfsd /proc/fs/nfsd || fail nfsd
: > /var/lib/nfs/etab; : > /var/lib/nfs/rmtab
echo '/mnt 127.0.0.1(rw,fsid=0,no_root_squash,sync,no_subtree_check)' > /etc/exports
/sbin/rpc.mountd -N 2 -N 3 || fail mountd
/sbin/exportfs -ra || fail exportfs
/sbin/rpc.nfsd -N 3 -G 10 -L 10 8 || fail rpc.nfsd
/fsops mount nfs4 127.0.0.1:/ /nfs vers=4.2,addr=127.0.0.1,clientaddr=127.0.0.1 || fail "mount nfs"

echo "== carico via NFS"
mkdir /nfs/r1 /nfs/r2
/fsops run /nfs/r1 1 $OPS || fail "carico 1"
/fsops run /nfs/r2 2 $OPS || fail "carico 2"
mkdir -p /nfs/a/b/c/d && echo profondo > /nfs/a/b/c/d/file
( cd /nfs/a/b/c/d && ( sleep 6; cat file > /tmp/late; ls > /tmp/ls.late ) ) &
HOLD=$!

echo "== il server rimonta il volume"
sleep 1
/sbin/rpc.nfsd 0 || fail "fermare nfsd"
/sbin/exportfs -ua; /sbin/exportfs -f 2>/dev/null
# niente sync ne' drop_caches: toccherebbero anche il montaggio NFS del client, con il server fermo (umount scarta comunque la cache del server)
for i in 1 2 3 4 5; do umount /mnt && break; sleep 1; done
grep -q ' /mnt ' /proc/mounts && fail "umount del server"
mount -t hyperfs /dev/vda /mnt || fail rimontaggio
/sbin/exportfs -ra || fail exportfs
/sbin/rpc.nfsd -N 3 -G 10 -L 10 8 || fail "riavvio nfsd"
wait $HOLD
[ "$(cat /tmp/late 2>/dev/null)" = profondo ] || fail "handle del client dopo il rimontaggio: $(cat /tmp/late /tmp/ls.late 2>&1)"
grep -qx file /tmp/ls.late || fail "elenco della cartella dopo il rimontaggio"
[ "$(cat /nfs/a/b/c/d/file)" = profondo ] || fail "rilettura"

umount /nfs || fail "umount nfs"
/sbin/rpc.nfsd 0; /sbin/exportfs -ua; killall rpc.mountd
sync
dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|possible recursive|inconsistent lock|Oops|CHECKSUM' && fail "messaggi del kernel inattesi"
for i in 1 2 3 4 5; do umount /mnt && break; sleep 1; done
grep -q ' /mnt ' /proc/mounts && fail "umount finale"
RES=PASS

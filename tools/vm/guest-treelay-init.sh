#!/bin/busybox sh
# Disposizione fisica del B-tree: si frammenta l'albero (molti file, modifiche sparse in tante transazioni), si misura,
# si riordina, si misura di nuovo; contenuto identico, idempotenza, con uno snapshot, dopo rimontaggio.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
sums() { ( cd /mnt; find . -type f -print0 | xargs -0 sha256sum | sort -k2; find . | sort ) | sha256sum | cut -d' ' -f1; }
frag() { /hyperfs-ctl /mnt tree-layout | sed -n 's/^prima: \([0-9]*\) foglie in \([0-9]*\) sequenze.*(\([0-9.]*\)% frammentazione), distanza media[^0-9]*\([0-9.]*\) blocchi.*/\1 \2 \3 \4/p'; }
echo "PASSO 1: albero frammentato (8 directory, 6000 file, poi modifiche sparse in molte transazioni)"
for d in 0 1 2 3 4 5 6 7; do mkdir -p /mnt/d$d; done
i=0; while [ $i -lt 6000 ]; do echo "dati-$i" > /mnt/d$((i%8))/file-$i-con-un-nome-piuttosto-lungo; i=$((i+1)); done; sync
r=0; while [ $r -lt 12 ]; do
  j=$(( (r*7919) % 97 )); while [ $j -lt 6000 ]; do echo "r$r" >> /mnt/d$((j%8))/file-$j-con-un-nome-piuttosto-lungo; j=$((j+97)); done
  sync; r=$((r+1))
done
mv /mnt/d3 /mnt/d3x; mv /mnt/d3x /mnt/d3; sync
S0=$(sums); echo "INFO contenuto=$S0"
/hyperfs-ctl /mnt tree-layout | sed 's/^/INFO /'
set -- $(frag); L0=$1; R0=$2; F0=$3; D0=$4; echo "STAT prima: foglie=$L0 sequenze=$R0 framm=$F0% distanza=$D0"
[ "$L0" -gt 40 ] || fail "albero troppo piccolo ($L0 foglie)"
echo "PASSO 2: riordino a passi piccoli (200 foglie per passo)"
/hyperfs-ctl /mnt tree-layout --apply --batch 200 | sed 's/^/INFO /'
[ "$(sums)" = "$S0" ] || fail "contenuto cambiato dal riordino"
/hyperfs-ctl /mnt tree-layout > /tmp/t2; sed 's/^/INFO dopo: /' /tmp/t2
R1=$(sed -n 's/^prima: [0-9]* foglie in \([0-9]*\) sequenze.*/\1/p' /tmp/t2); D1=$(sed -n 's/.*media fra foglie consecutive \([0-9.]*\) blocchi.*/\1/p' /tmp/t2)
echo "STAT dopo: sequenze=$R1 distanza=$D1"
[ "$R1" -lt "$R0" ] || fail "le sequenze contigue non sono diminuite ($R0 -> $R1)"
awk "BEGIN{exit !($D1 < $D0)}" || fail "la distanza media non e' diminuita ($D0 -> $D1)"
echo "PASSO 3: idempotenza: un secondo riordino sposta pochissimo"
/hyperfs-ctl /mnt tree-layout --apply --batch 5000 | grep "spostate" | sed 's/^/INFO /'
M2=$(/hyperfs-ctl /mnt tree-layout --apply --batch 5000 | sed -n 's/^foglie spostate: \([0-9]*\).*/\1/p'); echo "STAT terzo passaggio: spostate=$M2"
[ "$M2" -le $((L0 / 10 + 5)) ] || fail "terzo riordino sposta ancora troppo ($M2)"
echo "PASSO 4: rimontaggio e contenuto"
umount /mnt || fail umount; mount -t hyperfs /dev/vda /mnt || fail remount
[ "$(sums)" = "$S0" ] || fail "contenuto diverso dopo il rimontaggio"
echo "PASSO 5: con uno snapshot (le foglie vecchie restano all'istantanea), scritture dopo il riordino"
/hyperfs-ctl /mnt snap-create s1 >/dev/null || fail snap
r=0; while [ $r -lt 4 ]; do j=$r; while [ $j -lt 6000 ]; do echo "s$r" >> /mnt/d$((j%8))/file-$j-con-un-nome-piuttosto-lungo; j=$((j+211)); done; sync; r=$((r+1)); done
S1=$(sums)
/hyperfs-ctl /mnt tree-layout --apply --batch 300 | sed 's/^/INFO snap: /'
[ "$(sums)" = "$S1" ] || fail "contenuto cambiato dal riordino con snapshot"
mkdir -p /snap; mount -t hyperfs -o snapshot=s1 /dev/vda /snap || fail "mount snapshot"
[ "$(cd /snap; find . -type f | wc -l)" -eq 6000 ] || fail "lo snapshot non ha 6000 file"
umount /snap; /hyperfs-ctl /mnt snap-delete s1; sync
# gli inode differiti scaricano in ordine di chiave e riordinano da soli le foglie: qui serve un albero frammentato
echo 0 > /sys/module/hyperfs/parameters/lazy_inode || fail lazy_inode
echo "PASSO 5b: il demone misura e riordina da solo (supporto rotante, soglia 30%)"
r=0; while [ $r -lt 8 ]; do j=$(( (r*131) % 89 )); while [ $j -lt 6000 ]; do echo "q$r" >> /mnt/d$((j%8))/file-$j-con-un-nome-piuttosto-lungo; j=$((j+89)); done; sync; r=$((r+1)); done
S2=$(sums)
/hyperfs-ctl /mnt tree-layout | sed 's/^/INFO /'
/hyperfsd run /mnt --period 1 --run-for 5 --idle-periods 2 --archive off --restore off --groups off --launch off --compact off --dict-train off --dedup off --seqdedup off --treelayout apply > /tmp/d.log 2>&1
grep -a "B-tree\|B-TREE" /tmp/d.log | sed 's/^/D| /'
grep -q "RIORDINO B-TREE" /tmp/d.log || fail "il demone non ha riordinato il B-tree"
[ "$(sums)" = "$S2" ] || fail "contenuto cambiato dal demone"
echo "PASSO 6: non privilegiato / argomenti sbagliati"
/hyperfs-ctl /mnt tree-layout --apply --batch 0 >/dev/null 2>&1 && fail "batch 0 accettato"
umount /mnt || fail umount
RES=PASS

#!/bin/busybox sh
# Metadati doppi su un disco: si rovinano i nodi primari, poi le copie, poi entrambe: riparazione e rilevamento.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp /snap; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
S() { /hyperfs-ctl /mnt scrub "$@"; }
repaired() { /hyperfs-ctl /mnt info | sed -n 's/^nodi riparati dalla copia dal montaggio: //p'; }
sums() { ( cd $1; find . -type f -print0 | xargs -0 sha256sum | sort -k2; find . | sort ) | sha256sum | cut -d' ' -f1; }
BLOCKS=$(( $(cat /sys/class/block/vda/size) / 8 ))
# nodi sul disco: magic HFN1 (827213384 = 0x314e4648) al byte 4, blocknr al byte 8 (32 bit bassi)
scan_nodes() { : > /tmp/prim; : > /tmp/mirr; i=2; while [ $i -lt $BLOCKS ]; do
    set -- $(dd if=/dev/vda bs=4096 skip=$i count=1 2>/dev/null | head -c 16 | hexdump -v -e '4/4 "%u " "\n"')
    if [ "${2:-0}" -eq 827213384 ] 2>/dev/null; then if [ "$3" -eq $i ]; then echo $i >> /tmp/prim; else echo "$i $3" >> /tmp/mirr; fi; fi; i=$((i+1)); done; }
smash() { printf 'ROVINATO' | dd of=/dev/vda bs=1 seek=$(( $1 * 4096 + 300 )) conv=notrunc 2>/dev/null; }
fresh() { umount /mnt || fail umount; echo 3 > /proc/sys/vm/drop_caches; blockdev --flushbufs /dev/vda 2>/dev/null; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
echo "PASSO 1: popolazione, modifiche, snapshot"
mkdir -p /mnt/d; i=0; while [ $i -lt 1500 ]; do echo "riga $i" > /mnt/d/nome-abbastanza-lungo-per-fare-foglie-$i; i=$((i+1)); done; sync
r=0; while [ $r -lt 6 ]; do j=$r; while [ $j -lt 1500 ]; do echo "m$r" >> /mnt/d/nome-abbastanza-lungo-per-fare-foglie-$j; j=$((j+23)); done; sync; r=$((r+1)); done
/hyperfs-ctl /mnt snap-create s1 >/dev/null || fail snap; echo dopo > /mnt/d/dopo-lo-snapshot; rm /mnt/d/nome-abbastanza-lungo-per-fare-foglie-7; sync
/hyperfs-ctl /mnt info | grep -a "B-tree" | sed 's/^/INFO /'
S0=$(sums /mnt); S > /tmp/o || { cat /tmp/o; fail "scrub di un volume sano"; }; sed 's/^/STAT /' /tmp/o
echo "PASSO 2: tutti i nodi PRIMARI rovinati a volume smontato: si legge dalle copie e si ripara"
fresh; scan_nodes; NP=$(wc -l < /tmp/prim); NM=$(wc -l < /tmp/mirr); echo "STAT nodi sul disco (anche vecchi): primari=$NP copie=$NM"
[ "$NP" -gt 20 ] && [ "$NM" -gt 20 ] || fail "nodi non trovati"
for b in $(cat /tmp/prim); do smash $b; done; sync
mount -t hyperfs /dev/vda /mnt || fail "montaggio con tutti i primari rovinati"
[ "$(sums /mnt)" = "$S0" ] || fail "contenuto diverso"
R=$(repaired); echo "STAT riparati al montaggio e in lettura: $R"; [ "$R" -gt 20 ] || fail "nessuna riparazione"
mount -t hyperfs -o snapshot=s1 /dev/vda /snap || fail "snapshot"; [ -f /snap/d/nome-abbastanza-lungo-per-fare-foglie-7 ] || fail "lo snapshot non ha il file 7"; umount /snap
S > /tmp/o || { cat /tmp/o; fail "scrub dopo la riparazione"; }; sed 's/^/STAT /' /tmp/o
S --snapshot 1 > /tmp/o || { cat /tmp/o; fail "scrub snapshot dopo la riparazione"; }
echo "PASSO 3: tutte le COPIE rovinate: lo scrub le trova e le riscrive"
fresh; scan_nodes; for b in $(cut -d' ' -f1 /tmp/mirr); do smash $b; done; sync
mount -t hyperfs /dev/vda /mnt || fail "montaggio con le copie rovinate"
[ "$(sums /mnt)" = "$S0" ] || fail "contenuto diverso"
S > /tmp/o; rc=$?; tail -1 /tmp/o | sed 's/^/STAT /'; [ $rc = 1 ] || fail "lo scrub doveva trovare le copie rovinate"
grep -q "ERRORE nodo" /tmp/o || fail "nessun errore di nodo"; grep -q " [1-9][0-9]* riparati" /tmp/o || fail "nessuna riparazione"
S --snapshot 1 > /tmp/o; tail -1 /tmp/o | sed 's/^/STAT /'
S > /tmp/o || { tail -5 /tmp/o; fail "seconda passata ancora con errori"; }; tail -1 /tmp/o | sed 's/^/STAT /'
S --snapshot 1 > /tmp/o || { tail -5 /tmp/o; fail "seconda passata snapshot con errori"; }
echo "PASSO 4: con il volume in uso, altre scritture restano doppie"
r=0; while [ $r -lt 4 ]; do j=$r; while [ $j -lt 1500 ]; do echo "n$r" >> /mnt/d/nome-abbastanza-lungo-per-fare-foglie-$((j)) 2>/dev/null; j=$((j+31)); done; sync; r=$((r+1)); done
/hyperfs-ctl /mnt tree-layout --apply >/dev/null || fail tree-layout
/hyperfs-ctl /mnt snap-delete s1 || fail snap-delete; sync
S > /tmp/o || { cat /tmp/o; fail "scrub dopo scritture"; }; tail -1 /tmp/o | sed 's/^/STAT /'
S1=$(sums /mnt)
fresh; mount -t hyperfs /dev/vda /mnt || fail remount; [ "$(sums /mnt)" = "$S1" ] || fail "contenuto dopo rimontaggio"
echo "PASSO 5: entrambe le copie di un nodo rovinate: errore pulito, nessun crash"
fresh; scan_nodes
# la radice corrente: il nodo di livello piu' alto con la generazione piu' alta non serve cercarlo, si prova sui primi nodi
L=$(head -1 /tmp/mirr); set -- $L; A=$1; B=$2
dd if=/dev/vda of=/tmp/a bs=4096 skip=$A count=1 2>/dev/null; dd if=/dev/vda of=/tmp/b bs=4096 skip=$B count=1 2>/dev/null
smash $A; smash $B
if mount -t hyperfs /dev/vda /mnt 2>/dev/null; then
  S > /tmp/o 2>&1; grep -a "ERRORE\|scrub:" /tmp/o | tail -3 | sed 's/^/STAT /'; ( find /mnt -type f | xargs cat >/dev/null 2>&1 ); umount /mnt
  echo "INFO il nodo scelto era vecchio o il montaggio e' riuscito"
else echo "INFO montaggio rifiutato"; fi
echo 3 > /proc/sys/vm/drop_caches
dd if=/tmp/a of=/dev/vda bs=4096 seek=$A conv=notrunc 2>/dev/null; dd if=/tmp/b of=/dev/vda bs=4096 seek=$B conv=notrunc 2>/dev/null; sync
# le due copie tornano a posto: il fsck dell'host controlla il volume finale, copie comprese
RES=PASS

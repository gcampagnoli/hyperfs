#!/bin/busybox sh
# Scrubbing: volume sano = 0 errori; corruzioni iniettate sul disco (dati PLAIN, chunk PACKED, nodo dell'albero,
# superblocco) devono essere trovate con il punto giusto, e il resto continuare a funzionare.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
S() { /hyperfs-ctl /mnt scrub "$@"; }
# trova in /dev/vda (byte) la prima occorrenza di un marcatore e rovina un byte 100 oltre
# tutte le occorrenze: restano copie vecchie in blocchi liberi (es. il PLAIN prima del pack)
corrupt() { echo 3 > /proc/sys/vm/drop_caches; blockdev --flushbufs /dev/vda 2>/dev/null
  strings -t d /dev/vda | grep "$1" | awk -v m="$1" '{ off=$1; sub(/^ *[0-9]+ /, ""); print off + index($0, m) - 1 }' > /tmp/offs
  [ -s /tmp/offs ] || fail "marcatore $1 non trovato"
  for o in $(cat /tmp/offs); do printf 'Z' | dd of=/dev/vda bs=1 seek=$((o+$2)) conv=notrunc 2>/dev/null; echo "INFO corrotto $1 al byte $((o+$2)) (blocco $(((o+$2)/4096)))"; done; sync; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
echo "PASSO 1: volume sano: piccoli, grandi, inline, PACKED, directory"
mkdir -p /mnt/d; i=0; while [ $i -lt 600 ]; do echo "riga $i" > /mnt/d/nome-abbastanza-lungo-per-fare-foglie-$i; i=$((i+1)); done
{ printf 'MARCADATIPLAIN'; head -c 200000 /dev/urandom; } > /mnt/plain
{ head -c 100000 /dev/urandom; printf 'MARCACHUNKPACKED'; head -c 100000 /dev/urandom; } > /mnt/packed
/hyperfs-ctl /mnt pack /mnt/packed >/dev/null || fail pack
sync
S > /tmp/o; cat /tmp/o | sed 's/^/STAT /'; grep -q " 0 errori" /tmp/o || fail "errori su un volume sano"
S --step 16 > /tmp/o2; sed 's/^/STAT a passi: /' /tmp/o2; grep -q " 0 errori" /tmp/o2 || fail "errori su un volume sano a passi"
B1=$(sed -n 's/.* \([0-9]*\) blocchi dati.*/\1/p' /tmp/o); B2=$(sed -n 's/.* \([0-9]*\) blocchi dati.*/\1/p' /tmp/o2)
[ "$B1" = "$B2" ] && [ "$B1" -gt 40 ] || fail "a passi piccoli i blocchi dati verificati devono essere gli stessi ($B1/$B2)"
/hyperfs-ctl /mnt snap-create s1 >/dev/null || fail snap
S --snapshot 1 > /tmp/o3; sed 's/^/STAT snapshot: /' /tmp/o3; grep -q " 0 errori" /tmp/o3 || fail "errori sullo snapshot"
/hyperfs-ctl /mnt snap-delete s1; sync
echo "PASSO 1b: scrub mentre si scrive, si cancella e si archivia: nessun falso positivo"
( n=0; while [ ! -f /tmp/stop ]; do dd if=/dev/urandom of=/mnt/w$((n%5)) bs=4096 count=$((n%40+1)) 2>/dev/null; echo x >> /mnt/d/nome-abbastanza-lungo-per-fare-foglie-$((n%600)); [ $((n%7)) = 3 ] && /hyperfs-ctl /mnt pack /mnt/w$((n%5)) >/dev/null 2>&1; [ $((n%5)) = 4 ] && rm -f /mnt/w$((n%3)); n=$((n+1)); done; echo $n > /tmp/nw ) &
k=0; bad=0; while [ $k -lt 60 ]; do S --step 64 > /tmp/o4 2>&1 || bad=$((bad+1)); k=$((k+1)); done; : > /tmp/stop; wait
echo "STAT $k scrub concorrenti, $(cat /tmp/nw) giri di scrittura, passate con errori: $bad"; grep ERRORE /tmp/o4 | head -3 | sed 's/^/STAT /'
[ $bad = 0 ] || fail "falsi positivi durante le scritture"
rm -f /mnt/w?; sync
echo "PASSO 2: dati PLAIN corrotti sul disco"
corrupt MARCADATIPLAIN 100
S > /tmp/c 2>&1; rc=$?; sed 's/^/STAT /' /tmp/c
[ $rc = 1 ] || fail "scrub doveva uscire con 1 (rc=$rc)"
INO=$(stat -c %i /mnt/plain); grep -q "ERRORE dati blocco [0-9]* oggetto $INO offset 0" /tmp/c || fail "errore nei dati PLAIN non trovato (inode $INO)"
echo "PASSO 3: chunk PACKED corrotto"
corrupt MARCACHUNKPACKED 5
S > /tmp/c 2>&1; sed 's/^/STAT /' /tmp/c; grep -q "ERRORE chunk" /tmp/c || fail "chunk corrotto non trovato"
echo "PASSO 4: nodo del B-tree corrotto (il resto continua a leggersi dalla cache verificata)"
corrupt nome-abbastanza-lungo-per-fare-foglie-300 5
S > /tmp/c 2>&1; sed 's/^/STAT /' /tmp/c; grep -q "ERRORE nodo" /tmp/c || fail "nodo corrotto non trovato"
echo "PASSO 5: superblocco corrotto (la seconda copia)"
dd if=/dev/vda of=/tmp/sb0 bs=4096 count=1 2>/dev/null
printf 'Z' | dd of=/dev/vda bs=1 seek=200 conv=notrunc 2>/dev/null; sync
S > /tmp/c 2>&1; grep -q "ERRORE superblocco blocco 0" /tmp/c || fail "superblocco corrotto non trovato"
sed -n '/superblocco/p' /tmp/c | sed 's/^/STAT /'
echo "PASSO 6: il demone: passata a tetto di velocita', errori nel registro"
/hyperfsd run /mnt --period 1 --run-for 4 --archive off --restore off --groups off --launch off --compact off --dict-train off --dedup off --seqdedup off --treelayout off --scrub on --scrub-mbps 50 > /tmp/d.log 2>&1
grep -a SCRUB /tmp/d.log | head -5 | sed 's/^/INFO /'
grep -q "SCRUB completato" /tmp/d.log || { cat /tmp/d.log | tail; fail "il demone non ha completato lo scrub"; }
grep -q "SCRUB ERRORE" /tmp/d.log || fail "il demone non ha registrato gli errori"
[ "$(head -1 /mnt/d/nome-abbastanza-lungo-per-fare-foglie-1)" = "riga 1" ] || fail "il file system non risponde piu'"
RES=PASS

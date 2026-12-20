#!/bin/busybox sh
# F8: ciclo di vita dei dizionari persistiti su un corpus reale (sintetico).
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
used() { /hyperfs-ctl /mnt info | sed -n 's/.*usati \([0-9]*\)).*/\1/p'; }
stored() { /hyperfs-ctl /mnt info | sed -n 's/^PACKED:.* \([0-9]*\) memorizzati/\1/p'; }
check() { cd /mnt; find . -type f -print0 | xargs -0 sha256sum | sort -k2 > /tmp/cur.sha; cd /; cmp /tmp/b /tmp/cur.sha || fail "contenuto diverso ($1)"; echo "CONTENUTO_IDENTICO $1"; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
cd /mnt
find . -type f | sort > /tmp/files
n=$(wc -l < /tmp/files); half=$((n/2))
find . -type f -print0 | xargs -0 sha256sum | sort -k2 > /tmp/b
cd /
head -n $half /tmp/files > /tmp/A; tail -n +$((half+1)) /tmp/files > /tmp/B
echo "PASSO 1: prima meta' (A) senza dizionari"
while read -r f; do /hyperfs-ctl /mnt pack --no-dict "/mnt/$f" >/dev/null 2>&1; done < /tmp/A
sync; S1=$(stored); echo "STAT A_senza_dizionario memorizzati=$S1"
echo "PASSO 2: addestra un dizionario sui file A (campioni a misura di chunk)"
awk 'NR%7==1' /tmp/A | head -300 | sed 's|^\./|/mnt/|' > /tmp/train
[ -s /tmp/train ] || fail "nessun file di addestramento"
/hyperfs-ctl /mnt dict-train corpus-A $(cat /tmp/train) > /tmp/o 2>&1 || fail "dict-train: $(cat /tmp/o)"; sed 's/^/DIZ /' /tmp/o
/hyperfs-ctl /mnt dict-list | sed 's/^/DIZ /'
/hyperfs-ctl /mnt dict-train corpus-A $(cat /tmp/train) | grep -q "gia' presente" || echo "DIZ nota: secondo addestramento identico non riconosciuto (crea un altro dizionario)"
[ "$(/hyperfs-ctl /mnt dict-list | wc -l)" -ge 1 ] || fail "nessun dizionario persistito"
echo "PASSO 3: seconda meta' (B) con il dizionario"
S2a=$(stored)
while read -r f; do /hyperfs-ctl /mnt pack "/mnt/$f" >/dev/null 2>&1; done < /tmp/B
sync; S2=$(stored); echo "STAT B_con_dizionario memorizzati_aggiunti=$((S2-S2a))"
/hyperfs-ctl /mnt info | sed 's/^/INFO /'
check "dopo archiviazione con dizionario"
echo "PASSO 4: eliminare un dizionario in uso deve essere rifiutato"
/hyperfs-ctl /mnt dict-del 1 2>/tmp/err && fail "eliminato un dizionario in uso"; echo "DIZ rifiutato come previsto: $(cat /tmp/err)"
echo "PASSO 4b: ricompressione con contenuto falso rifiutata (EILSEQ)"
/hyperfs-ctl /mnt recomp-lie || fail "recomp-lie"
echo "PASSO 5: ricompressione dei chunk di A con il dizionario"
S3a=$(stored)
/hyperfs-ctl /mnt recompress | sed 's/^/STAT /'
sync; S3=$(stored); echo "STAT dopo_recompress memorizzati=$S3 (prima $S3a)"
check "dopo recompress"
echo "PASSO 6: dictstat sul volume montato"
/hyperfs-dictstat /mnt --suggest | sed 's/^/STAT /'
umount /mnt || fail umount
mount -t hyperfs /dev/vda /mnt || fail remount
check "dopo rimontaggio"
echo "PASSO 7: ritorno a zstd semplice di tutti i chunk, poi eliminazione del dizionario"
/hyperfs-ctl /mnt recompress --dict 0 --force | sed 's/^/STAT /'
check "dopo ritorno a senza dizionario"
for d in $(/hyperfs-ctl /mnt dict-list | cut -d' ' -f1); do /hyperfs-ctl /mnt dict-del $d || fail "dict-del $d"; done
[ "$(/hyperfs-ctl /mnt dict-list | wc -l)" -eq 0 ] || fail "dizionari rimasti"
echo "PASSO 8: nuovo dizionario, ricompressione, volume lasciato con dizionario per fsck"
/hyperfs-ctl /mnt dict-train corpus-A2 $(cat /tmp/train) || fail "dict-train 2"
/hyperfs-ctl /mnt recompress | sed 's/^/STAT /'
[ "$(/hyperfs-ctl /mnt dict-list | wc -l)" -ge 1 ] || fail "nessun dizionario nel volume finale"
check "finale"
sync; umount /mnt || fail umount
dmesg | grep -E -A25 'BUG:|WARNING:|KASAN|possible circular|possible recursive|inconsistent lock|Oops|ABORT|CHECKSUM' && fail "messaggi del kernel inattesi"
RES=PASS

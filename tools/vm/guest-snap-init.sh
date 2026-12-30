#!/bin/busybox sh
# Snapshot: creazione, lettura concorrente in un secondo montaggio in sola lettura, blocchi trattenuti, eliminazione.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /snap /snap2 /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
used() { /hyperfs-ctl /mnt info | sed -n 's/.*usati \([0-9]*\)).*/\1/p'; }
shaof() { ( cd "$1" && find . -type f | sort | xargs sha256sum ) | sha256sum | cut -d' ' -f1; }
insmod /hyperfs.ko discard=1 ${MODARGS} && mount -t hyperfs /dev/vda /mnt || fail mount
N=$(find /mnt -type f | wc -l); echo "INFO $N file"
# stato A: parte dei file archiviata (chunk, segmenti), il resto PLAIN
find /mnt/u01 -type f | sort | head -150 | while read f; do /hyperfs-ctl /mnt pack "$f" >/dev/null 2>&1; done; sync
SA=$(shaof /mnt); echo "STAT sha A $SA"
U0=$(used)
echo "PASSO 1: snapshot s1 dello stato A"
/hyperfs-ctl /mnt snap-create s1 | sed 's/^/INFO /'
[ "$(/hyperfs-ctl /mnt snap-list | tail -1)" = "1 snapshot" ] || fail "elenco"
echo "PASSO 2: modifiche sul volume vivo (sovrascritture, cancellazioni, archiviazione, compattazione)"
rm -rf /mnt/u02                                                    # ~8 MB di file cancellati
find /mnt/u03 -type f | sort | head -100 | while read f; do echo "modifica" >> "$f"; done
find /mnt/u01 -type f | sort | head -50 | while read f; do /hyperfs-ctl /mnt unpack "$f" >/dev/null 2>&1; done
find /mnt/u04 -type f | sort | head -300 | while read f; do /hyperfs-ctl /mnt pack "$f" >/dev/null 2>&1; done
find /mnt/u01 -type f | sort | sed -n '51,100p' | xargs rm -f
/hyperfs-ctl /mnt compact --min-dead 1 >/dev/null 2>&1
mkdir -p /mnt/nuovo; dd if=/dev/urandom of=/mnt/nuovo/f bs=1M count=3 2>/dev/null
sync; sync
SB=$(shaof /mnt); echo "STAT sha B $SB"
[ "$SA" != "$SB" ] || fail "il volume vivo doveva essere cambiato"
U1=$(used); echo "STAT blocchi usati: prima dello snapshot=$U0 dopo le modifiche=$U1"
echo "PASSO 3: montaggio dello snapshot in sola lettura, mentre il volume vivo resta montato"
mount -t hyperfs -o snapshot=s1 /dev/vda /snap || fail "mount snapshot"
echo 3 > /proc/sys/vm/drop_caches
[ "$(shaof /snap)" = "$SA" ] || fail "lo snapshot non ha il contenuto dello stato A"
echo "CONTENUTO_IDENTICO snapshot s1 == stato A"
[ "$(shaof /mnt)" = "$SB" ] || fail "il volume vivo e' cambiato leggendo lo snapshot"
touch /snap/x 2>/dev/null && fail "lo snapshot doveva essere in sola lettura"
echo "snapshot in sola lettura: ok"
[ -d /snap/u02 ] && [ ! -d /mnt/u02 ] || fail "u02 doveva esserci solo nello snapshot"
echo "PASSO 4: l'eliminazione e' rifiutata finche' lo snapshot e' montato"
/hyperfs-ctl /mnt snap-delete s1 2>&1 | grep -qi "busy\|occupato" || fail "snap-delete doveva fallire con EBUSY"
echo "PASSO 5: secondo snapshot s2 dello stato B, poi altre modifiche"
/hyperfs-ctl /mnt snap-create s2 | sed 's/^/INFO /'
rm -rf /mnt/u05 /mnt/nuovo; sync; sync
SC=$(shaof /mnt); echo "STAT sha C $SC"
U2=$(used); echo "STAT blocchi usati con 2 snapshot=$U2"
[ "$U2" -ge "$U1" ] || fail "cancellare con snapshot non doveva liberare blocchi ($U1 -> $U2)"
mount -t hyperfs -o snapshot=2 /dev/vda /snap2 || fail "mount s2"
[ "$(shaof /snap2)" = "$SB" ] || fail "s2 non ha il contenuto dello stato B"
echo "CONTENUTO_IDENTICO snapshot s2 == stato B"
[ "$(shaof /snap)" = "$SA" ] || fail "s1 cambiato dopo le modifiche"
umount /snap2; umount /snap
echo "PASSO 6: eliminazione di s1: tornano liberi i blocchi che solo lui raggiungeva"
/hyperfs-ctl /mnt snap-delete s1 || fail "snap-delete s1"
sync; sync
U3=$(used); echo "STAT blocchi usati dopo l'eliminazione di s1=$U3"
[ "$U3" -lt "$U2" ] || fail "l'eliminazione non ha liberato blocchi ($U2 -> $U3)"
/hyperfs-ctl /mnt snap-list | sed 's/^/INFO /'
echo "PASSO 7: rimontaggio; la tabella e le mappe si ricostruiscono"
umount /mnt && mount -t hyperfs /dev/vda /mnt || fail remount
[ "$(shaof /mnt)" = "$SC" ] || fail "il volume vivo e' cambiato dopo il rimontaggio"
[ "$(/hyperfs-ctl /mnt snap-list | tail -1)" = "1 snapshot" ] || fail "dopo il rimontaggio doveva restare s2"
mount -t hyperfs -o snapshot=s2 /dev/vda /snap || fail "mount s2 dopo rimontaggio"
[ "$(shaof /snap)" = "$SB" ] || fail "s2 diverso dopo il rimontaggio"
echo "CONTENUTO_IDENTICO s2 dopo il rimontaggio"
umount /snap
echo "PASSO 8: scrittura e cancellazione sul volume vivo dopo il rimontaggio (blocchi di s2 intatti)"
rm -rf /mnt/u06 /mnt/u07; dd if=/dev/urandom of=/mnt/dopo bs=1M count=4 2>/dev/null; sync; sync
mount -t hyperfs -o snapshot=s2 /dev/vda /snap || fail "mount s2 (2)"
[ "$(shaof /snap)" = "$SB" ] || fail "s2 diverso dopo altre modifiche"
umount /snap
echo "PASSO 9: snapshot montato PRIMA del volume vivo, poi il volume vivo mentre lo snapshot resta montato"
umount /mnt || fail umount-live
mount -t hyperfs -o snapshot=s2 /dev/vda /snap || fail "mount s2 senza volume vivo"
[ "$(shaof /snap)" = "$SB" ] || fail "s2 diverso (senza volume vivo)"
mount -t hyperfs /dev/vda /mnt || fail "mount vivo con lo snapshot montato"
[ "$(shaof /snap)" = "$SB" ] || fail "s2 diverso dopo il montaggio del vivo"
echo x > /mnt/z; sync
[ "$(shaof /snap)" = "$SB" ] || fail "s2 diverso dopo una scrittura sul vivo"
echo "CONTENUTO_IDENTICO passo9"
umount /mnt; umount /snap
mount -t hyperfs /dev/vda /mnt || fail remount-finale
dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|Oops|ABORT|CHECKSUM' && fail "messaggi del kernel inattesi"
/hyperfs-ctl /mnt info | grep -E "^media" | sed 's/^/INFO /'
sync; umount /mnt || fail umount
RES=PASS

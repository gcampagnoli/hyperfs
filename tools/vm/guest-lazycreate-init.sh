#!/bin/busybox sh
# Creazione rinviata (lazy_create): un file appena creato deve vedersi da ricerca ed elenco anche senza le voci in cache,
# rinominarsi, cancellarsi, impedire rmdir, e restare dopo fsync e spegnimento. Fase 1 e 2: due avvii.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
fine() { dmesg | grep -E 'BUG|WARNING:|KASAN|circular locking|recursive locking|inconsistent lock|Oops|ABORT|blocked for more|ha perso un nome' && exit 1; RES=PASS; }
insmod /hyperfs.ko lazy_create=1 dirindex_check=1 && mount -t hyperfs /dev/vda /mnt || fail mount
P=/sys/module/hyperfs/parameters
elenco() { ( cd /mnt && find . | sort ); }
quanti() { ls $1 | wc -l; }
senza_cache() { echo 2 > /proc/sys/vm/drop_caches; }
if tr ' ' '\n' < /proc/cmdline | grep -qx fase=2; then
	elenco > /tmp/ora; diff /mnt/atteso /tmp/ora || fail "dopo lo spegnimento"
	for i in $(seq 1 100); do [ "$(cat /mnt/e/f$i)" = $i ] || fail "contenuto di e/f$i"; done
	echo "== dopo lo spegnimento: i file creati ci sono"
	umount /mnt || fail umount
	fine; exit 0
fi
N=400
crea() {	# cartella
	mkdir /mnt/$1 || fail "mkdir $1"
	for i in $(seq 1 $N); do echo $i > /mnt/$1/f$i || fail "crea $1/f$i"; done
}
# 1. appena creati: ricerca e contenuto senza cache, poi elenco
crea a
senza_cache
for i in $(seq 1 7 $N); do [ "$(cat /mnt/a/f$i)" = $i ] || fail "contenuto a/f$i"; done
[ ! -e /mnt/a/mai ] || fail "presente un nome mai creato"
(set -C; echo x > /mnt/a/f3) 2>/dev/null && fail "creazione esclusiva su un file in attesa"
[ $(quanti /mnt/a) = $N ] || fail "elenco: $(quanti /mnt/a)"
[ $(cat $P/lazy_created) -ge $N ] || fail "la via rinviata non e' stata usata: $(cat $P/lazy_created)"
echo "== appena creati: visibili ($(cat $P/lazy_created) rinviati)"
# 2. rinomina, sostituzione, collegamento di file in attesa
crea b
senza_cache
mv /mnt/b/f1 /mnt/b/g1 && mv /mnt/b/f2 /mnt/b/f3 && ln /mnt/b/f4 /mnt/b/l4 && mv /mnt/b/f5 /mnt/a/da_b || fail "rinomina"
[ "$(cat /mnt/b/g1)" = 1 ] && [ "$(cat /mnt/b/f3)" = 2 ] && [ "$(cat /mnt/b/l4)" = 4 ] && [ "$(cat /mnt/a/da_b)" = 5 ] || fail "contenuto dopo rinomina"
[ $(quanti /mnt/b) = $((N-1)) ] || fail "elenco b: $(quanti /mnt/b)"
crea bb; mv /mnt/bb /mnt/bb2 && [ $(quanti /mnt/bb2) = $N ] || fail "rinomina di cartella con file in attesa"
echo "== rinomina e collegamento"
# 3. rmdir: non vuota solo per file in attesa; vuota dopo averli tolti
crea c
rmdir /mnt/c 2>/dev/null && fail "rmdir di cartella con file in attesa"
senza_cache
for i in $(seq 1 $N); do rm /mnt/c/f$i || fail "rm c/f$i"; done
rmdir /mnt/c || fail "rmdir dopo rm"
mkdir /mnt/c2; echo z > /mnt/c2/z; rmdir /mnt/c2 2>/dev/null && fail "rmdir con un file in attesa"
rm /mnt/c2/z && rmdir /mnt/c2 || fail "rmdir c2"
echo "== rmdir"
# 4. cancellazione subito, ricreazione dello stesso nome, file aperto
mkdir /mnt/d
for i in $(seq 1 200); do echo $i > /mnt/d/x && [ "$(cat /mnt/d/x)" = $i ] && rm /mnt/d/x && [ ! -e /mnt/d/x ] || fail "giro $i"; done
echo aperto > /mnt/d/ap; exec 7</mnt/d/ap; rm /mnt/d/ap; [ ! -e /mnt/d/ap ] || fail aperto
sync; [ "$(cat <&7)" = aperto ] || fail "lettura del file cancellato"; exec 7<&-
[ $(quanti /mnt/d) = 0 ] || fail "residui in d"
echo "== cancellazione e ricreazione"
# 4b. cancellazione rinviata (voce vecchia ancora nell'albero) e stesso nome ricreato, poi elenco e rmdir
echo 2 > $P/lazy_unlink
mkdir /mnt/r /mnt/tieni
for i in $(seq 1 100); do echo $i > /mnt/r/f$i && ln /mnt/r/f$i /mnt/tieni/$i || fail "prepara r"; done; sync
for i in $(seq 1 100); do rm /mnt/r/f$i && echo n$i > /mnt/r/f$i || fail "ricrea r/f$i"; done
[ $(quanti /mnt/r) = 100 ] || fail "elenco r: $(quanti /mnt/r)"
senza_cache
[ "$(cat /mnt/r/f7)" = n7 ] && [ "$(cat /mnt/tieni/7)" = 7 ] || fail "contenuto dopo ricreazione"
for i in $(seq 1 100); do rm /mnt/r/f$i && echo m$i > /mnt/r/f$i && rm /mnt/r/f$i || fail "giro r/f$i"; done
rm -r /mnt/r /mnt/tieni || fail "rm r"
echo 1 > $P/lazy_unlink
echo "== cancellazione rinviata e ricreazione"
# 4c. inode nuovo scritto per la via diretta (non si puo' differire) prima dello scarico: non deve perdersi
mkdir /mnt/w
for i in $(seq 1 100); do : > /mnt/w/f$i && cat /mnt/w/f$i || fail "crea w/f$i"; done
echo 0 > $P/lazy_inode; sync; echo 1 > $P/lazy_inode
senza_cache
for i in $(seq 1 100); do stat /mnt/w/f$i >/dev/null || fail "inode perso: w/f$i"; done
echo "== scrittura diretta dell'inode nuovo"
# 4d. molti file con dati ancora in attesa: la scrittura delle pagine scarica prima voci e inode, mentre si continua a creare
mkdir /mnt/s
( for i in $(seq 1 3000); do echo $i > /mnt/s/a$i || exit 1; done ) &
for i in $(seq 1 3000); do echo $i > /mnt/s/b$i || fail "crea s/b$i"; [ $((i % 500)) = 0 ] && sync; done
wait; sync; senza_cache
[ $(quanti /mnt/s) = 6000 ] || fail "elenco s: $(quanti /mnt/s)"
for i in $(seq 1 17 3000); do [ "$(cat /mnt/s/a$i)" = $i ] && [ "$(cat /mnt/s/b$i)" = $i ] || fail "contenuto s/$i"; done
rm -r /mnt/s || fail "rm s"
echo "== scrittura delle pagine con file in attesa"
# 5. oltre il limite della coda (16384)
mkdir /mnt/g
for i in $(seq 1 20000); do : > /mnt/g/$i || fail "crea g/$i"; done
senza_cache
[ -e /mnt/g/1 ] && [ -e /mnt/g/20000 ] || fail "presenti in g"
[ $(quanti /mnt/g) = 20000 ] || fail "elenco g: $(quanti /mnt/g)"
rm /mnt/g/* && rmdir /mnt/g || fail "rm g"
echo "== oltre il limite"
# 6. concorrenza
mkdir /mnt/com
for p in 1 2 3 4 5 6 7 8; do ( mkdir /mnt/p$p
	for r in 1 2 3 4; do for i in $(seq 1 150); do
		echo $i > /mnt/com/$p-$i && echo $i > /mnt/p$p/$i || exit 1
	done
	for i in $(seq 1 150); do [ -e /mnt/com/$p-$i ] && rm /mnt/com/$p-$i /mnt/p$p/$i || exit 1; [ ! -e /mnt/com/$p-$i ] || exit 1; done
	[ $(ls /mnt/p$p | wc -l) = 0 ] || exit 1; done
	rmdir /mnt/p$p && echo ok > /tmp/p$p ) & done
( while [ $(ls /tmp/p[1-8] 2>/dev/null | wc -l) -lt 8 ]; do senza_cache; ls /mnt/com > /dev/null; sync; usleep 100000; done ) &
wait
[ $(ls /tmp/p[1-8] 2>/dev/null | wc -l) = 8 ] || fail "concorrenza"
[ $(ls /mnt/com | wc -l) = 0 ] || fail "residui"
echo "== concorrenza"
# 7. rimontaggio, poi volume pieno: la creazione deve dare errore, non perdere nulla
umount /mnt && mount -t hyperfs /dev/vda /mnt || fail rimontaggio
[ $(quanti /mnt/a) = $((N+1)) ] || fail "a dopo il rimontaggio: $(quanti /mnt/a)"
mkdir /mnt/h; dd if=/dev/zero of=/mnt/pieno bs=1M 2>/dev/null
s=$(stat -c %s /mnt/pieno); truncate -s $((s - 8388608)) /mnt/pieno && sync || fail "spazio per qualche file (pieno: $s)"
n=0; while [ $n -lt 30000 ] && echo y > /mnt/h/$n 2>/dev/null; do n=$((n+1)); done
[ $n -gt 0 ] && [ $n -lt 30000 ] || fail "il volume pieno non e' stato raggiunto: $n"
rm /mnt/pieno || fail "rm pieno"; sync
umount /mnt && mount -t hyperfs /dev/vda /mnt || fail "rimontaggio dopo volume pieno"
[ $(quanti /mnt/h) -ge $n ] || fail "volume pieno: create $n, presenti $(quanti /mnt/h)"
echo "== volume pieno ($n file)"
rm -r /mnt/h /mnt/b /mnt/bb2
# 8. rese durevoli con fsync, poi spegnimento senza sync
mkdir /mnt/e; for i in $(seq 1 100); do echo $i > /mnt/e/f$i; done
: > /mnt/atteso; elenco > /tmp/atteso; cp /tmp/atteso /mnt/atteso
for i in $(seq 1 100); do fsync /mnt/e/f$i || fail "fsync f$i"; done
fsync /mnt/atteso /mnt/e /mnt || fail fsync
fine
echo "HYPERFS_TEST_RESULT=$RES"; reboot -nf	# -n: senza sync

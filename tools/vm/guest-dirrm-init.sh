#!/bin/busybox sh
# unlink rinviato: un nome cancellato deve sparire subito da ricerca ed elenco, potersi ricreare, non impedire rmdir, e
# restare cancellato dopo fsync e spegnimento. Fase 1 e 2: due avvii.
# Un collegamento in "tieni" lascia vivo l'inode: l'eliminazione pigra non parte e la voce resta in sospeso fino al commit.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
fine() { dmesg | grep -E 'BUG|WARNING:|KASAN|circular locking|recursive locking|inconsistent lock|Oops|ABORT|blocked for more|ha perso un nome' && exit 1; RES=PASS; }
insmod /hyperfs.ko lazy_unlink=2 dirindex_check=1 && mount -t hyperfs /dev/vda /mnt || fail mount
[ "$(cat /sys/module/hyperfs/parameters/lazy_unlink)" = 2 ] || fail "lazy_unlink non forzato"
elenco() { ( cd /mnt && find . | sort ); }
nuovo_o_fallisce() { (set -C; echo x > "$1") 2>/dev/null; }
if tr ' ' '\n' < /proc/cmdline | grep -qx fase=2; then
	elenco > /tmp/ora; diff /mnt/atteso /tmp/ora || fail "dopo lo spegnimento"
	echo "== dopo lo spegnimento: le cancellazioni ci sono"
	umount /mnt || fail umount
	fine; exit 0
fi
N=400
mkdir /mnt/tieni
prepara() {	# cartella
	mkdir /mnt/$1 /mnt/tieni/$1
	for i in $(seq 1 $N); do echo $i > /mnt/$1/f$i && ln /mnt/$1/f$i /mnt/tieni/$1/f$i || fail "prepara $1"; done
	sync
}
assente() { [ ! -e "/mnt/$1" ] || fail "ancora presente: $1 ($2)"; }
# 1. appena cancellati: assenti per ricerca ed elenco, anche senza le voci in cache
prepara a
for i in $(seq 1 2 $N); do rm /mnt/a/f$i || fail rm; done
[ $(ls /mnt/a | wc -l) = $((N/2)) ] || fail "elenco: $(ls /mnt/a | wc -l)"
assente a/f1 cache
echo 2 > /proc/sys/vm/drop_caches
assente a/f3 "senza cache"; [ -e /mnt/a/f4 ] || fail "presente sparito"
[ $(ls /mnt/a | wc -l) = $((N/2)) ] || fail "elenco senza cache: $(ls /mnt/a | wc -l)"
[ "$(cat /mnt/tieni/a/f1)" = 1 ] || fail "contenuto del collegamento"
[ $(stat -c %h /mnt/tieni/a/f1) = 1 ] || fail "nlink"
echo "== appena cancellati: assenti"
# 2. ricreare e rinominare sui nomi cancellati
prepara b
for i in $(seq 1 $N); do rm /mnt/b/f$i || fail rm; done
echo 2 > /proc/sys/vm/drop_caches
nuovo_o_fallisce /mnt/b/f1 || fail "ricreazione"
for i in $(seq 1 50); do rm /mnt/b/f1 && nuovo_o_fallisce /mnt/b/f1 || fail "giro $i"; done
echo y > /mnt/b/g && mv /mnt/b/g /mnt/b/f2 && ln /mnt/b/f2 /mnt/b/f3 && mkdir /mnt/b/f4 || fail "rinomina sui nomi tolti"
[ "$(ls /mnt/b | sort | tr '\n' ' ')" = "f1 f2 f3 f4 " ] || fail "contenuto b: $(ls /mnt/b)"
echo "== nomi ricreati"
# 3. rmdir di una cartella svuotata da poco, e rm -r
prepara c
for i in $(seq 1 $N); do rm /mnt/c/f$i; done
rmdir /mnt/c || fail "rmdir dopo rm"
assente c rmdir
prepara d; mkdir /mnt/d/s; echo z > /mnt/d/s/z; rm -r /mnt/d || fail "rm -r"
assente d "rm -r"
echo "== cartelle rimosse"
# 4. file aperto e cancellato; spento e riacceso
echo aperto > /mnt/a/ap; exec 7</mnt/a/ap; rm /mnt/a/ap; assente a/ap aperto
[ "$(cat <&7)" = aperto ] || fail "lettura del file cancellato"; exec 7<&-
echo 0 > /sys/module/hyperfs/parameters/lazy_unlink
rm /mnt/a/f2 && assente a/f2 "via diretta" || fail "via diretta"
echo 2 > /sys/module/hyperfs/parameters/lazy_unlink
echo "== file aperto e via diretta"
# 5. oltre il limite delle voci in sospeso (16384)
mkdir /mnt/g /mnt/tieni/g
for i in $(seq 1 20000); do : > /mnt/g/$i; done; ( cd /mnt/g && ls | while read f; do ln $f ../tieni/g/$f; done ); sync
rm /mnt/g/* || fail "rm in massa"
[ $(ls /mnt/g | wc -l) = 0 ] || fail "restano $(ls /mnt/g | wc -l)"
rmdir /mnt/g || fail "rmdir g"
echo "== oltre il limite"
# 6. concorrenza
mkdir /mnt/com
for p in 1 2 3 4 5 6 7 8; do ( mkdir /mnt/p$p
	for r in 1 2 3 4; do for i in $(seq 1 150); do
		echo $i > /mnt/com/$p-$i && echo $i > /mnt/p$p/$i && ln /mnt/p$p/$i /mnt/p$p/l$i || exit 1
	done
	for i in $(seq 1 150); do rm /mnt/com/$p-$i /mnt/p$p/$i /mnt/p$p/l$i || exit 1; [ ! -e /mnt/com/$p-$i ] || exit 1; done
	[ $(ls /mnt/p$p | wc -l) = 0 ] || exit 1; done
	rmdir /mnt/p$p && echo ok > /tmp/p$p ) & done
( while [ $(ls /tmp/p[1-8] 2>/dev/null | wc -l) -lt 8 ]; do echo 2 > /proc/sys/vm/drop_caches; ls /mnt/com > /dev/null; usleep 100000; done ) &
wait
[ $(ls /tmp/p[1-8] 2>/dev/null | wc -l) = 8 ] || fail "concorrenza"
[ $(ls /mnt/com | wc -l) = 0 ] || fail "residui"
echo "== concorrenza"
# 6b. lo stesso con la scelta predefinita (rinvio solo se il lock e' occupato): le due vie mescolate
echo 1 > /sys/module/hyperfs/parameters/lazy_unlink
for p in 1 2 3 4 5 6 7 8; do ( mkdir /mnt/q$p
	for r in 1 2 3 4; do for i in $(seq 1 150); do echo $i > /mnt/q$p/$i && ln /mnt/q$p/$i /mnt/q$p/l$i || exit 1; done
	for i in $(seq 1 150); do rm /mnt/q$p/$i /mnt/q$p/l$i && [ ! -e /mnt/q$p/$i ] || exit 1; done
	[ $(ls /mnt/q$p | wc -l) = 0 ] || exit 1; done
	rmdir /mnt/q$p && echo ok > /tmp/q$p ) & done
wait
[ $(ls /tmp/q[1-8] 2>/dev/null | wc -l) = 8 ] || fail "concorrenza, scelta predefinita"
echo 2 > /sys/module/hyperfs/parameters/lazy_unlink
echo "== scelta predefinita"
# 7. cancellazioni rese durevoli con fsync, poi spegnimento senza sync
rm -r /mnt/b /mnt/com /mnt/tieni/g
prepara e
for i in $(seq 1 3 $N); do rm /mnt/e/f$i; done
elenco > /tmp/atteso; echo ./atteso >> /tmp/atteso; sort /tmp/atteso -o /tmp/atteso; cp /tmp/atteso /mnt/atteso
rm /mnt/e/f2; sed -i '\#^./e/f2$#d' /tmp/atteso; cp /tmp/atteso /mnt/atteso
fsync /mnt/atteso /mnt/e /mnt || fail fsync
fine
echo "HYPERFS_TEST_RESULT=$RES"; reboot -nf	# -n: senza sync

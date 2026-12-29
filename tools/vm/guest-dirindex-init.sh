#!/bin/busybox sh
# Indice dei nomi in memoria: ogni nome presente deve restare trovabile e ogni nome assente creabile, mentre le cartelle
# cambiano, dopo aver scartato gli inode (ricaricamento) e dopo il rimontaggio. dirindex_check=1 verifica sull'albero.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
insmod /hyperfs.ko dirindex_check=1 && mount -t hyperfs /dev/vda /mnt || fail mount
P=/sys/module/hyperfs/parameters
[ "$(cat $P/dirindex)" = Y ] && [ "$(cat $P/dirindex_check)" = Y ] || fail "parametri"
nuovo_o_fallisce() { (set -C; echo x > "$1") 2>/dev/null; }	# O_EXCL (noclobber)
N=3000
mkdir /mnt/a /mnt/b
# con le cartelle aperte drop_caches scarta le voci ma non l'inode: l'indice resta quello mantenuto dalle modifiche.
# Chiuse, se ne va anche l'indice e si ricarica dall'albero.
tieni() { exec 3</mnt/a 4</mnt/b; }
lascia() { exec 3<&- 4<&-; }
# presenti = file che devono esserci; assenti = nomi tolti
verifica() {
	drop=$1
	[ $drop = 0 ] || echo 2 > /proc/sys/vm/drop_caches
	( cd /mnt && find a b | sort ) > /tmp/visti
	diff /tmp/attesi /tmp/visti > /tmp/diff || { head /tmp/diff; fail "elenco ($2)"; }
	[ $drop = 0 ] || echo 2 > /proc/sys/vm/drop_caches
	while read -r f; do [ -e "/mnt/$f" ] || fail "nome presente non trovato: $f ($2)"; done < /tmp/attesi
	[ $drop = 0 ] || echo 2 > /proc/sys/vm/drop_caches
	k=0; while read -r f; do
		[ -d "/mnt/$f" ] && continue
		nuovo_o_fallisce "/mnt/$f" && fail "creato sopra un nome presente: $f ($2)"
		k=$((k+1)); [ $k -ge 300 ] && break
	done < /tmp/attesi
}
attesi() { { echo a; echo b; for i in $(seq 1 $N); do
	case $((i % 6)) in
	0) echo a/f$i ;;				# mai toccato
	1) ;;						# cancellato
	2) echo b/r$i ;;				# spostato in b
	3) echo a/f$i; echo a/l$i ;;			# collegamento
	4) echo a/d$i; echo a/d$i/x ;;			# file -> cartella
	5) echo a/n$i ;;				# rinominato
	esac; done; } | sort > /tmp/attesi; }
giro() {
	for i in $(seq 1 $N); do echo $i > /mnt/a/f$i; done
	for i in $(seq 1 $N); do
		case $((i % 6)) in
		1) rm /mnt/a/f$i ;;
		2) echo y > /mnt/b/r$i; mv -f /mnt/a/f$i /mnt/b/r$i ;;	# sopra un file esistente
		3) ln /mnt/a/f$i /mnt/a/l$i ;;
		4) rm /mnt/a/f$i; mkdir /mnt/a/d$i; echo z > /mnt/a/d$i/x ;;
		5) mv /mnt/a/f$i /mnt/a/n$i ;;
		esac || fail "giro $i"
	done
}
pulisci() { rm -rf /mnt/a/* /mnt/b/*; printf 'a\nb\n' > /tmp/attesi; verifica $1 "dopo la pulizia"; }
# 1. cartelle nuove: indice completo dalla nascita, cresce e si svuota
tieni; attesi; giro; verifica 0 "cartella nuova"
verifica 1 "indice mantenuto"
lascia; verifica 1 "indice ricaricato"
echo "== cartelle nuove e ricaricate: uguali ($(wc -l < /tmp/attesi) nomi)"
pulisci 0
giro_nomi=$(seq 1 $N); for i in $giro_nomi; do echo $i > /mnt/a/f$i || fail "ricreazione f$i"; done
rm -rf /mnt/a/*
# 2. rimontaggio: indici da caricare dall'albero, poi modificati
attesi; giro
sync; umount /mnt || fail umount
mount -t hyperfs /dev/vda /mnt || fail rimontaggio
nuovo_o_fallisce /mnt/a/f6 && fail "O_EXCL dopo il rimontaggio"
echo nuovo > /mnt/a/nuovo && rm /mnt/a/nuovo || fail "nuovo dopo il rimontaggio"
verifica 0 "rimontato"
tieni; rm -rf /mnt/a/* /mnt/b/*
echo p > /mnt/a/p && rm /mnt/a/p && echo p > /mnt/b/p && rm /mnt/b/p || fail "caricamento"	# carica i due indici
giro; verifica 1 "caricato e poi modificato"
pulisci 1; lascia
echo "== dopo il rimontaggio: uguali"
# 3. rmdir e rinomina di cartelle
for i in $(seq 1 200); do mkdir /mnt/a/c$i && echo $i > /mnt/a/c$i/f && mv /mnt/a/c$i /mnt/b/c$i && nuovo_o_fallisce /mnt/b/c$i/g || fail "cartella $i"; done
for i in $(seq 1 200); do rm /mnt/b/c$i/f /mnt/b/c$i/g && rmdir /mnt/b/c$i && mkdir /mnt/b/c$i && rmdir /mnt/b/c$i || fail "rmdir $i"; done
pulisci 1
echo "== cartelle spostate e rimosse"
# 4. indice oltre il limite (rinuncia) e spento/riacceso
echo 100 > $P/dirindex_max
mkdir /mnt/a/grande; for i in $(seq 1 400); do echo $i > /mnt/a/grande/f$i; done
for i in $(seq 1 400); do [ -e /mnt/a/grande/f$i ] || fail "oltre il limite: f$i"; done
echo 1048576 > $P/dirindex_max
mkdir /mnt/a/acceso; echo 1 > /mnt/a/acceso/uno
exec 5</mnt/a/acceso
echo 0 > $P/dirindex; echo 2 > /mnt/a/acceso/due; rm /mnt/a/acceso/uno
echo 1 > $P/dirindex; echo 2 > /proc/sys/vm/drop_caches
[ -e /mnt/a/acceso/due ] || fail "riacceso: due"; nuovo_o_fallisce /mnt/a/acceso/uno || fail "riacceso: uno"
nuovo_o_fallisce /mnt/a/acceso/due && fail "riacceso: O_EXCL"
exec 5<&-
rm -rf /mnt/a/grande /mnt/a/acceso
echo "== limite e spegnimento"
# 5. concorrenza: piu' processi nella stessa cartella e in cartelle diverse, con gli inode scartati intanto
mkdir /mnt/a/com
for p in 1 2 3 4 5 6 7 8; do ( mkdir /mnt/b/p$p
	for r in 1 2 3; do for i in $(seq 1 200); do
		echo $i > /mnt/a/com/$p-$i && echo $i > /mnt/b/p$p/$i || exit 1
		[ -e /mnt/a/com/$p-$i ] || exit 1
		mv /mnt/b/p$p/$i /mnt/b/p$p/m$i && rm /mnt/a/com/$p-$i /mnt/b/p$p/m$i || exit 1
	done; done; echo ok > /tmp/p$p ) & done
( while [ $(ls /tmp/p[1-8] 2>/dev/null | wc -l) -lt 8 ]; do echo 2 > /proc/sys/vm/drop_caches; usleep 200000; done ) &
wait
[ $(ls /tmp/p[1-8] 2>/dev/null | wc -l) = 8 ] || fail "concorrenza"
[ $(find /mnt/a/com /mnt/b -type f | wc -l) = 0 ] || fail "residui"
echo "== concorrenza"
rm -rf /mnt/a/* /mnt/b/*
umount /mnt || fail umount
dmesg | grep -E 'BUG|WARNING:|KASAN|circular locking|recursive locking|inconsistent lock|Oops|ABORT|blocked for more|indice della cartella' && exit 1
RES=PASS

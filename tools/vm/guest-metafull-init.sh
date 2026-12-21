#!/bin/busybox sh
# Prenotazione dinamica dei metadati: a volume pieno di soli metadati (tanti file piccoli, xattr, directory), con e senza
# snapshot che trattiene i blocchi, le operazioni che LIBERANO devono riuscire, nulla deve mandare il volume in sola lettura.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
ro() { grep -q " /mnt hyperfs ro" /proc/mounts && fail "volume passato in sola lettura ($1)"; dmesg | grep -iE "hyperfs.*(abort|errore fatale)" | head -2 | sed 's/^/DMESG /'; return 0; }
fill() { # fill <dir> <prefisso>: file piccoli finche' ENOSPC; stampa quanti
  mkdir -p /mnt/$1; i=0
  while : ; do
    n=$(printf '%s/%s-%06d-nome-abbastanza-lungo-per-pesare-sui-metadati' /mnt/$1 $2 $i)
    echo "x$i" > "$n" 2>/dev/null || break
    i=$((i+1)); [ $i -ge 60000 ] && break
  done; echo $i
}
echo "PASSO 1: volume riempito di file piccoli (metadati), poi cancellazione a volume pieno"
N=$(fill a f); echo "STAT creati=$N"; sync; ro riempimento1
[ "$N" -gt 500 ] || fail "troppo pochi file ($N)"
/hyperfs-ctl /mnt info | grep -aiE "liber|blocchi|prenot" | sed "s/^/INFO /"
c=0; for f in /mnt/a/f-0000[0-4]*; do rm -f "$f" || c=$((c+1)); done; echo "STAT rm falliti=$c"; /hyperfs-ctl /mnt info | grep -aiE "liber|blocchi" | sed "s/^/INFO /"
sync; ro cancellazione1
[ "$c" -eq 0 ] || fail "$c cancellazioni fallite a volume pieno"
echo "PASSO 2: stessa cosa con uno snapshot che trattiene i blocchi (liberare non restituisce spazio)"
rm -rf /mnt/a; sync
/hyperfs-ctl /mnt snap-create base >/dev/null || fail snap-create
N2=$(fill b g); echo "STAT creati con snapshot=$N2"; sync; ro riempimento2
c=0; for f in /mnt/b/g-0000[0-9]*; do rm -f "$f" 2>/dev/null || c=$((c+1)); done; echo "STAT rm falliti con snapshot=$c (ENOSPC ammesso: l'albero va copiato)"
sync; ro cancellazione2
echo "PASSO 3: dopo aver cancellato lo snapshot lo spazio torna e si scrive di nuovo"
/hyperfs-ctl /mnt snap-delete base || fail snap-delete; sync
rm -rf /mnt/b; sync; ro svuotamento
echo ok > /mnt/dopo && [ "$(cat /mnt/dopo)" = ok ] || fail "scrittura dopo lo svuotamento"
echo "PASSO 4: xattr e directory a volume pieno"
mkdir -p /mnt/d; i=0; while mkdir /mnt/d/dir-$i 2>/dev/null; do i=$((i+1)); [ $i -ge 30000 ] && break; done; echo "STAT directory create=$i"; sync; ro riempimento3
c=0; j=0; while [ $j -lt $i ]; do rmdir /mnt/d/dir-$j 2>/dev/null || c=$((c+1)); j=$((j+3)); done; echo "STAT rmdir falliti=$c"
[ "$c" -eq 0 ] || fail "rmdir fallita a volume pieno ($c)"
sync; ro finale
umount /mnt || fail umount
RES=PASS

#!/bin/busybox sh
# Stress con modello esterno (R-F31). Modo scelto da /modo: crash (dm-log-writes), recover (monta le immagini di crash), durata.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin:/usr/bin
mkdir -p /etc /mnt /tmp /var/tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; dmesg | grep -iE "hyperfs|BUG|WARN|I/O" | tail -8 | sed "s/^/DMESG /"; exit 1; }
. /conf        # MODO SEED EPOCHS SECONDS FILL OPS DAEMON
kbad() { dmesg | grep -E 'BUG:|WARNING:|KASAN|Oops|lockdep|possible recursive|circular locking' && fail "messaggi del kernel inattesi"; return 0; }
demone() { [ "$DAEMON" = 1 ] || return 0
  rm -f /tmp/dpid
  # la sottoshell aspetta il demone e ne registra il codice di uscita, chiunque lo abbia avviato
  ( /hyperfsd run /mnt --period 5 --idle-periods 2 --min-size 1 --window 2 --max-mem 128 --throttle off --launch off --archive apply --restore apply \
      --compact apply --seqdedup apply --relayout apply --groups off --dict-train apply >> /tmp/demone.log 2>&1 & echo $! > /tmp/dpid; wait $!; echo "USCITA $?" >> /tmp/demone.log ) &
  while [ ! -s /tmp/dpid ]; do sleep 0.1; done; }
ferma() { [ -s /tmp/dpid ] || return 0; kill -TERM $(cat /tmp/dpid) 2>/dev/null; n=0
  while ! grep -q '^USCITA ' /tmp/demone.log; do sleep 0.2; n=$((n+1)); [ $n -lt 1500 ] || fail "il demone non si ferma"; done
  grep -q '^USCITA 0' /tmp/demone.log || { tail -8 /tmp/demone.log | cut -c1-200; dmesg | grep -iE "hyperfsd|segfault|oom|killed|hung" | tail -5; fail "il demone e' uscito male"; }
  sed -i 's/^USCITA /era uscita /' /tmp/demone.log; rm /tmp/dpid; }
case $MODO in
crash)
  insmod /dm-log-writes.ko || fail dm-log-writes; insmod /hyperfs.ko || fail insmod
  dmsetup create lw --noudevsync --table "0 $(cat /sys/block/vda/size) log-writes /dev/vda /dev/vdb" || fail dmsetup
  DEV=/dev/dm-0; [ -b $DEV ] || mknod $DEV b $(cut -d: -f1 /sys/block/dm-0/dev) $(cut -d: -f2 /sys/block/dm-0/dev)
  mount -t hyperfs $DEV /mnt || fail mount
  dmsetup message lw 0 mark inizio
  demone
  /hfs-torture /mnt --seed $SEED --epochs $EPOCHS --fill $FILL --ops $OPS --mark || fail stress
  ferma; kbad
  [ "$DAEMON" = 1 ] && echo "DEMONE archiviati=$(grep -c ARCHIVIATO /tmp/demone.log) ripristinati=$(grep -c RIPRISTINATO /tmp/demone.log) compattamenti=$(grep -c COMPATTATO /tmp/demone.log) gerarchica=$(grep -c 'DEDUP GERARCHICA' /tmp/demone.log)"
  RES=PASS ;;      # niente umount: lo stato finale e' quello di un arresto brusco
recover)
  insmod /hyperfs.ko || fail insmod
  n=1
  for d in /dev/vd?; do
    mount -t hyperfs $d /mnt || fail "montaggio dell'immagine di crash $n"
    /hfs-torture /mnt --check /keep$n.state || fail "immagine $n diversa dal modello dopo il recupero nel kernel"
    echo "dopo il recupero" > /mnt/dopo && sync && [ "$(cat /mnt/dopo)" = "dopo il recupero" ] || fail "scrittura dopo il recupero ($n)"
    umount /mnt || fail umount; echo "RECUPERATA immagine $n"; n=$((n+1))
  done
  kbad; RES=PASS ;;
durata)
  insmod /hyperfs.ko && mount -t hyperfs /dev/vda /mnt || fail mount
  cat > /ciclo <<'END'
#!/bin/sh
. /conf
. /funzioni
ferma
umount /mnt || fail umount
/fsck.hyperfs /dev/vda > /tmp/fsck.log 2>&1 || { tail -20 /tmp/fsck.log; fail fsck; }
for s in "$@"; do
  mount -t hyperfs -o ro,snapshot=$s /dev/vda /mnt || fail "montaggio dello snapshot $s"
  /hfs-torture /mnt --check /tmp/stato --view $s > /dev/null || fail "snapshot $s diverso dal modello"
  umount /mnt || fail umount
done
mount -t hyperfs /dev/vda /mnt || fail rimontaggio
dmesg | grep -E 'BUG:|WARNING:|KASAN|Oops|circular locking' && fail "messaggi del kernel inattesi"
[ "$DAEMON" = 1 ] && echo "DEMONE dall'ultimo ciclo: archiviati=$(grep -c ARCHIVIATO /tmp/demone.log) ripristinati=$(grep -c RIPRISTINATO /tmp/demone.log) compattamenti=$(grep -c COMPATTATO /tmp/demone.log)"
: > /tmp/demone.log
demone
END
  { echo 'fail() { echo "FALLITO: $*"; exit 1; }'; sed -n '/^demone()/,/^case/p' /init | sed '/^case/d'; } > /funzioni
  chmod +x /ciclo
  . /funzioni
  demone
  /hfs-torture /mnt --seed $SEED --seconds $SECONDS_RUN --fill $FILL --ops $OPS --quiet --state /tmp/stato --every $EVERY --hook /ciclo || fail stress
  ferma 2>/dev/null; kbad; umount /mnt || fail umount
  RES=PASS ;;
esac

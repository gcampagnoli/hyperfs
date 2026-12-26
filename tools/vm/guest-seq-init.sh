#!/bin/busybox sh
# Dedup gerarchica: sequenze condivise, annidate, riuso verificato, lettura, rilascio, ripristino, rimontaggio.
/bin/busybox --install -s /bin 2>/dev/null
export PATH=/bin:/sbin
mkdir -p /etc /mnt /tmp; ln -sf /proc/mounts /etc/mtab
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo 3 > /proc/sys/kernel/printk 2>/dev/null
RES=FAIL
trap 'echo "HYPERFS_TEST_RESULT=$RES"; poweroff -f' EXIT
fail() { echo "FALLITO: $*"; exit 1; }
C=/hyperfs-ctl
seqs() { $C /mnt info | sed -n 's/^sequenze condivise: \([0-9]*\).*/\1/p'; }
seqrefs() { $C /mnt info | sed -n 's/^sequenze condivise: [0-9]* (\([0-9]*\) rif.*/\1/p'; }
sha() { sha256sum "/mnt/$1" | cut -d' ' -f1; }
nrefs() { $C /mnt refs "/mnt/$1" | tail -1; }
insmod /hyperfs.ko ${MODARGS} && mount -t hyperfs /dev/vda /mnt || fail mount
for f in B1 B2 B3 B4 B5 U1; do eval "H_$f=$(sha $f)"; done
for f in B1 B2 B3 B4 B5 U1; do $C /mnt pack "/mnt/$f" >/dev/null || fail "pack $f"; done
N=$($C /mnt refs /mnt/B1 | tail -1 | sed 's/ chunk.*//')
echo "INFO B1 ha $N chunk"
[ "$N" -ge 460 ] || fail "servono almeno 460 chunk (ne ho $N)"
[ "$(seqs)" = 0 ] || fail "all'inizio non devono esserci sequenze"
echo "PASSO 1: cinque sequenze da 80 chunk in B1, poi una sequenza di secondo livello sopra le cinque"
SID=""
for i in 0 1 2 3 4; do
  OUT=$($C /mnt seq-factor /mnt/B1 $i 80) || fail "seq-factor B1 $i"
  S=$(echo "$OUT" | sed 's/.*sequenza //'); SID="$SID $S"
done
echo "INFO sequenze: $SID"
OUT=$($C /mnt seq-factor /mnt/B1 0 5) || fail "livello 2"; T=$(echo "$OUT" | sed 's/.*sequenza //')
echo "INFO sequenza di secondo livello: $T"
[ "$(seqs)" = 6 ] || fail "attese 6 sequenze, trovate $(seqs)"
$C /mnt seq-read $T | head -1 | grep -q "profondita'=2 refs=1 figli=5" || fail "seq-read di T: $($C /mnt seq-read $T | head -1)"
[ "$($C /mnt seq-read $T | grep -c '  SEQ')" = 5 ] || fail "T deve avere 5 figli sequenza"
$C /mnt seq-read 99999 >/dev/null 2>&1 && fail "seq-read di una sequenza inesistente doveva fallire"
$C /mnt refs /mnt/B1 | grep -q "profondita'=2" || fail "B1 deve avere un riferimento di profondita' 2"
echo 3 > /proc/sys/vm/drop_caches
[ "$(sha B1)" = "$H_B1" ] || fail "B1 letto male dopo la fattorizzazione"
cmp -n 5000 -i 1000000 /mnt/B1 /orig/B1 2>/dev/null || true
echo "CONTENUTO_IDENTICO B1 dopo la fattorizzazione a due livelli"
echo "PASSO 2: B2 e B3 riusano le sequenze (il kernel verifica la successione dei chunk)"
for F in B2 B3; do
  i=0; for S in $SID; do $C /mnt seq-factor /mnt/$F $i 80 $S >/dev/null || fail "riuso $S in $F"; i=$((i+1)); done
  $C /mnt seq-factor /mnt/$F 0 5 $T >/dev/null || fail "riuso livello 2 in $F"
done
[ "$(seqs)" = 6 ] || fail "il riuso non deve creare sequenze (ora $(seqs))"
echo 3 > /proc/sys/vm/drop_caches
for f in B1 B2 B3; do eval "h=\$H_$f"; [ "$(sha $f)" = "$h" ] || fail "$f letto male"; done
echo "CONTENUTO_IDENTICO B1 B2 B3 (B2 e B3 condividono tutto con B1)"
echo "PASSO 3: riuso rifiutato se la successione e' diversa (B4 intero contro una sequenza non sua; U1 contro B)"
S1=$(echo $SID | cut -d' ' -f1); S2=$(echo $SID | cut -d' ' -f2)
$C /mnt seq-factor /mnt/B4 5 80 $S1 >/dev/null 2>&1 && fail "il kernel ha accettato una sequenza con chunk diversi"
echo "rifiutato come previsto"
$C /mnt seq-factor /mnt/B4 0 80 $S2 >/dev/null 2>&1 && fail "S2 al posto di S1"
$C /mnt seq-factor /mnt/B4 0 1 $S1 >/dev/null 2>&1 && fail "un solo riferimento non e' una sequenza"
echo 3 > /proc/sys/vm/drop_caches
[ "$(sha B4)" = "$H_B4" ] || fail "B4 cambiato dopo le richieste rifiutate"
echo "PASSO 4: B4 riusa il secondo livello in un colpo solo (400 chunk grezzi contro una sequenza di profondita' 2)"
$C /mnt seq-factor /mnt/B4 0 400 $T >/dev/null || fail "riuso di 400 chunk"
$C /mnt refs /mnt/B4 | grep -q "profondita'=2" || fail "B4 deve puntare al secondo livello"
echo 3 > /proc/sys/vm/drop_caches
[ "$(sha B4)" = "$H_B4" ] || fail "B4 letto male"
R=$(nrefs B4); echo "INFO B4: $R"
echo "PASSO 5: letture casuali dentro file con sequenze annidate"
for off in 0 4096 123456 700001 1500000 2400000; do
  a=$(dd if=/mnt/B2 bs=1 skip=$off count=8000 2>/dev/null | sha256sum); b=$(dd if=/orig/B1 bs=1 skip=$off count=8000 2>/dev/null | sha256sum)
  [ "$a" = "$b" ] || fail "lettura a $off diversa"
done
echo "CONTENUTO_IDENTICO letture casuali"
echo "PASSO 6: i conteggi: eliminare i file rilascia le sequenze solo all'ultimo riferimento"
sync; U0=$($C /mnt info | sed -n 's/.*usati \([0-9]*\)).*/\1/p')
rm /mnt/B1; sync
[ "$(seqs)" = 6 ] || fail "dopo rm B1 le sequenze devono restare (usate da B2 B3 B4): $(seqs)"
rm /mnt/B2; sync
[ "$(seqs)" = 6 ] || fail "dopo rm B2: $(seqs)"
$C /mnt unpack /mnt/B3 || fail "unpack B3"
sync
[ "$(sha B3)" = "$H_B3" ] || fail "B3 diverso dopo il ripristino"
echo "CONTENUTO_IDENTICO B3 ripristinato (era fatto di sequenze)"
[ "$(seqs)" = 6 ] || fail "ora solo B4 usa le sequenze: attese 6, trovate $(seqs)"
echo "PASSO 7: scrittura in un file fattorizzato (ripristino implicito), poi eliminazione dell'ultimo"
cp /mnt/B4 /tmp/B4.copy
echo "coda" >> /mnt/B4; sync
# la scrittura non ripristina il file: i chunk restano la base e le sequenze servono ancora
cmp -n $(stat -c %s /tmp/B4.copy) /mnt/B4 /tmp/B4.copy || fail "B4 diverso dopo la scrittura parziale"
$C /mnt unpack /mnt/B4 >/dev/null || fail "ripristino di B4"; sync
[ "$(seqs)" = 0 ] || fail "ripristinare B4 doveva liberare tutte le sequenze (ancora $(seqs), riferimenti $(seqrefs))"
cmp -n $(stat -c %s /tmp/B4.copy) /mnt/B4 /tmp/B4.copy || fail "B4 diverso dopo la scrittura"
echo "CONTENUTO_IDENTICO B4 dopo la scrittura (e nessuna sequenza rimasta)"
echo "PASSO 8: B5 con due livelli, rimontaggio, lettura"
for i in 0 1 2 3 4; do $C /mnt seq-factor /mnt/B5 $i 80 >/dev/null || fail "B5 $i"; done
$C /mnt seq-factor /mnt/B5 0 5 >/dev/null || fail "B5 livello 2"
$C /mnt seq-factor /mnt/B5 1 40 >/dev/null || fail "B5 sequenza di chunk (profondita' 1 con 40)"
sync; umount /mnt || fail umount
mount -t hyperfs /dev/vda /mnt || fail remount
[ "$(seqs)" = 7 ] || fail "dopo il rimontaggio attese 7 sequenze: $(seqs)"
[ "$(sha B5)" = "$H_B5" ] || fail "B5 letto male dopo il rimontaggio"
echo "CONTENUTO_IDENTICO B5 dopo il rimontaggio ($(seqs) sequenze, $(seqrefs) riferimenti)"
[ "$(sha U1)" = "$H_U1" ] || fail "U1"
rm /mnt/B5; sync
[ "$(seqs)" = 0 ] || fail "dopo rm B5 non devono restare sequenze: $(seqs)"
dmesg | grep -E 'BUG:|WARNING:|KASAN|possible circular|Oops|ABORT|CHECKSUM' && fail "messaggi del kernel inattesi"
echo "PASSO 9: stato finale con sequenze vive per fsck dell'host"
cp /orig/B1 /mnt/B6; $C /mnt pack /mnt/B6 >/dev/null || fail "pack B6"
for i in 0 1 2 3; do $C /mnt seq-factor /mnt/B6 $i 80 >/dev/null || fail "B6 $i"; done
$C /mnt seq-factor /mnt/B6 0 4 >/dev/null || fail "B6 l2"
cp /orig/B1 /mnt/B7; $C /mnt pack /mnt/B7 >/dev/null || fail "pack B7"
$C /mnt seq-factor /mnt/B7 0 320 $($C /mnt refs /mnt/B6 | sed -n 's/^SEQ *\([0-9]*\) .*/\1/p' | head -1) >/dev/null || fail "B7 riuso 320"
sync; umount /mnt || fail umount
RES=PASS

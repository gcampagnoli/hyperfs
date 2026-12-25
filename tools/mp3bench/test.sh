#!/bin/bash
# uso: ./test.sh <cartella-di-lavoro> <un-file.mp3>
# Crea varianti del brano (ffmpeg con libmp3lame), controlla andata e ritorno su ciascuna,
# poi che archivi guasti o troncati diano un errore e non un file sbagliato.
set -eu
here=$(cd "$(dirname "$0")" && pwd); w=$1; src=$2; bin=${MP3BENCH:-$here/mp3bench}
mkdir -p "$w/casi"
enc() { local n=$1; shift; ffmpeg -nostdin -v error -y -i "$src" -t 30 "$@" "$w/casi/$n.mp3"; }
enc cbr128 -c:a libmp3lame -b:a 128k
enc vbr -c:a libmp3lame -q:a 4
enc mono -c:a libmp3lame -b:a 96k -ac 1
enc k48 -c:a libmp3lame -b:a 192k -ar 48000
enc k32 -c:a libmp3lame -b:a 64k -ar 32000
enc mpeg2 -c:a libmp3lame -b:a 64k -ar 22050
enc senza_serbatoio -c:a libmp3lame -b:a 128k -reservoir 0
enc lr -c:a libmp3lame -b:a 160k -joint_stereo 0
# troncato all'inizio e alla fine, byte estranei in mezzo, un byte cambiato
tail -c +5000 "$w/casi/cbr128.mp3" | head -c 200000 > "$w/casi/troncato.mp3"
{ head -c 100000 "$w/casi/cbr128.mp3"; head -c 3000 /dev/urandom; tail -c +100001 "$w/casi/cbr128.mp3"; } > "$w/casi/sporco.mp3"
cp "$w/casi/vbr.mp3" "$w/casi/guasto.mp3"; printf '\xff' | dd of="$w/casi/guasto.mp3" bs=1 seek=50000 conv=notrunc status=none
head -c 50000 /dev/urandom > "$w/casi/caso.mp3"
: > "$w/casi/vuoto.mp3"
"$bin" test "$w/casi" --threads 8
mkdir -p "$w/addestra"; cp "$w/casi/cbr128.mp3" "$w/casi/vbr.mp3" "$w/addestra/"
"$bin" train "$w/addestra" "$w/m.bin"
"$bin" test "$w/casi" --threads 8 --block 64
"$bin" test "$w/casi" --threads 8 --block 64 --model "$w/m.bin"
"$bin" test "$w/casi" --threads 8 --block 1 --model "$w/m.bin" | grep -q ' falliti=0'
# lettura parziale da riga di comando, e rifiuto senza il modello giusto
"$bin" c "$w/casi/vbr.mp3" "$w/p.hm3" --block 16 --model "$w/m.bin" >/dev/null
"$bin" r "$w/p.hm3" 40000 30000 "$w/p.part" --model "$w/m.bin"
cmp "$w/p.part" <(tail -c +40001 "$w/casi/vbr.mp3" | head -c 30000)
rm -f "$w/x"; ! "$bin" d "$w/p.hm3" "$w/x" 2>/dev/null; [ ! -e "$w/x" ]
"$bin" train "$w/casi" "$w/altro.bin" >/dev/null
! "$bin" d "$w/p.hm3" "$w/x" --model "$w/altro.bin" 2>/dev/null; [ ! -e "$w/x" ]
! "$bin" r "$w/p.hm3" 500000 100000 "$w/x" --model "$w/m.bin" 2>/dev/null; [ ! -e "$w/x" ]
"$bin" c "$w/casi/cbr128.mp3" "$w/a.hm3" --block 64 >/dev/null
"$bin" d "$w/a.hm3" "$w/a.mp3"; cmp "$w/a.mp3" "$w/casi/cbr128.mp3"
n=$(stat -c%s "$w/a.hm3")
for pos in 0 5 20 45 48 50 53 55 60 500 $((n / 2)) $((n - 10)) troncato; do
    cp "$w/a.hm3" "$w/b.hm3"
    if [ "$pos" = troncato ]; then truncate -s $((n / 2)) "$w/b.hm3"
    else b=$(od -An -tu1 -j "$pos" -N1 "$w/b.hm3"); printf "\\$(printf %03o $((b ^ 85)))" | dd of="$w/b.hm3" bs=1 seek="$pos" conv=notrunc status=none; fi
    rm -f "$w/b.mp3"; rc=0; timeout 60 "$bin" d "$w/b.hm3" "$w/b.mp3" 2>"$w/err" || rc=$?
    [ "$rc" = 1 ] && [ ! -e "$w/b.mp3" ] || { echo "guasto in $pos: uscita $rc"; exit 1; }
done
echo "tutte le prove superate"

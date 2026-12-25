#!/bin/sh
# Test automatici: fixture, confronto con libjpeg, poi ogni variante -> archivio, estrazione in un processo nuovo, verifica.
# Uso: test.sh <cartella-di-lavoro vuota o da creare>
set -eu
here=$(cd "$(dirname "$0")" && pwd); w=${1:?cartella di lavoro}; mkdir -p "$w"
make -s -C "$here"; J=$here/jpegbench
python3 "$here/fixtures.py" "$w/fix"
$J inventory --input "$w/fix" --out "$w/fix.jsonl"
$J selftest --manifest "$w/fix.jsonl"
for v in B1 B2 B3-4k B3-64k D0 D1 D2 D3 D3-file D3-dir D3-1M D3-dqt D6 D6-file D7 H HS R R8; do
    $J pack --manifest "$w/fix.jsonl" --variant $v --out "$w/$v.arc" > "$w/$v.pack.json"
    $J unpack --archive "$w/$v.arc" --out "$w/r-$v" > "$w/$v.unpack.json"
    $J verify --manifest "$w/fix.jsonl" --restored "$w/r-$v" > /dev/null
    echo "$v ok $(stat -c %s "$w/$v.arc")"
done
$J inventory --input "$w/fix-pdf" --out "$w/pdf.jsonl"
for v in B1 P PR PR8; do
    $J pack --manifest "$w/pdf.jsonl" --variant $v --out "$w/pdf-$v.arc" > "$w/pdf-$v.pack.json"
    $J unpack --archive "$w/pdf-$v.arc" --out "$w/rp-$v" > "$w/pdf-$v.unpack.json"
    $J verify --manifest "$w/pdf.jsonl" --restored "$w/rp-$v" | grep -q '"different_or_missing":0,' || { echo "PDF $v diverso"; exit 1; }
    echo "PDF $v ok $(stat -c %s "$w/pdf-$v.arc")"
done
$J analyze --manifest "$w/fix.jsonl" --out "$w/stats"
$J latency --archive "$w/D3.arc" --n 100 > /dev/null
# una voce condivisa danneggiata deve essere segnalata
python3 - "$w/D2.arc" "$w/rotto.arc" <<'P'
import sys
d = bytearray(open(sys.argv[1], 'rb').read()); d[40] ^= 1; open(sys.argv[2], 'wb').write(d)
P
if $J unpack --archive "$w/rotto.arc" --no-write >/dev/null 2>&1; then echo "corruzione NON rilevata"; exit 1; fi
echo "corruzione rilevata; TEST OK"

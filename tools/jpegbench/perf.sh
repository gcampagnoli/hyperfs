#!/bin/sh
# Prestazioni e prove operative sugli archivi gia' creati da run.sh. Uso: perf.sh <manifesto> <risultati-run> <uscita>
# Non svuota le cache di sistema: "a freddo" scarta solo le pagine dell'archivio letto.
set -eu
here=$(cd "$(dirname "$0")" && pwd); J=$here/jpegbench; m=$1; r=$2; o=$3; mkdir -p "$o"
tag() { sed "s/^{/{$1,/"; }
for v in B1 D3 D6; do
    for t in 1 2 4 8 16 32 64 100; do
        $J unpack --archive "$r/$v.arc" --no-write --threads $t > /dev/null          # riscaldamento
        for i in 1 2 3 4 5; do $J unpack --archive "$r/$v.arc" --no-write --threads $t | tag "\"variant\":\"$v\",\"rep\":$i" >> "$o/unpack.jsonl"; done
    done
    for t in ${PACK_THREADS:-1 2 4 8 16 32 64 100}; do
        $J pack --manifest "$m" --variant $v --out "$o/tmp.arc" --threads $t >> "$o/pack.jsonl"
    done
done
for t in 16 64; do for i in 1 2 3 4 5; do
    numactl --cpunodebind=0 --membind=0 $J unpack --archive "$r/D6.arc" --no-write --threads $t | tag "\"numa\":\"un nodo\",\"rep\":$i" >> "$o/numa.jsonl"
    numactl --interleave=all $J unpack --archive "$r/D6.arc" --no-write --threads $t | tag "\"numa\":\"due nodi, interleave\",\"rep\":$i" >> "$o/numa.jsonl"
done; done
sync
for v in B1 D3 D6; do
    $J latency --archive "$r/$v.arc" --n 1000 > /dev/null
    for i in 1 2 3 4 5; do $J latency --archive "$r/$v.arc" --n 1000 | tag "\"variant\":\"$v\",\"rep\":$i" >> "$o/latency.jsonl"; done
    $J latency --archive "$r/$v.arc" --n 1000 --cold | tag "\"variant\":\"$v\"" >> "$o/latency.jsonl"
    $J latency --archive "$r/$v.arc" --n 100 --reopen | tag "\"variant\":\"$v\"" >> "$o/latency.jsonl"
done
# corruzione: un bit invertito a meta' del primo dizionario, poi quanti file non tornano
for v in D3 D6 D3-8M D3-file; do
    python3 - "$r/$v.arc" "$o/rotto.arc" <<'P'
import sys
d = bytearray(open(sys.argv[1], 'rb').read())
def varint(i):
    v = s = 0
    while True:
        b = d[i]; i += 1; v |= (b & 127) << s; s += 7
        if b < 128: return v, i
nd, i = varint(4); i += 2; _, i = varint(i); size, i = varint(i)
d[i + size // 2] ^= 1
open(sys.argv[2], 'wb').write(d)
P
    $J unpack --archive "$o/rotto.arc" --no-write > /dev/null 2>&1 && echo "NON rilevata: $v"
    $J unpack --archive "$o/rotto.arc" --no-write --ignore-dict-sha | tag "\"variant\":\"$v\"" >> "$o/corrupt.jsonl"
done
# aggiornamenti: 10% di file nuovi con dizionario congelato, poi 10% rimossi e riscrittura
python3 - "$m" "$o" <<'P'
import sys, random, json
rows = open(sys.argv[1]).read().splitlines(True)
sha = sorted({json.loads(l)["sha256"] for l in rows}); random.Random(42).shuffle(sha)
new = set(sha[:len(sha) // 10]); gone = set(sha[-(len(sha) // 10):])
open(sys.argv[2] + "/old.jsonl", "w").writelines(l for l in rows if json.loads(l)["sha256"] not in new)
open(sys.argv[2] + "/kept.jsonl", "w").writelines(l for l in rows if json.loads(l)["sha256"] not in gone)
P
for v in B1 D3 D6; do
    $J pack --manifest "$o/old.jsonl" --variant $v --out "$o/tmp.arc" | tag "\"step\":\"prima (90%)\"" >> "$o/update.jsonl"
    $J pack --manifest "$m" --dict-from "$o/old.jsonl" --variant $v --out "$o/tmp.arc" | tag "\"step\":\"aggiunti, dizionario congelato\"" >> "$o/update.jsonl"
    $J pack --manifest "$m" --variant $v --out "$o/tmp.arc" | tag "\"step\":\"aggiunti, dizionario rifatto\"" >> "$o/update.jsonl"
    $J pack --manifest "$o/kept.jsonl" --variant $v --out "$o/tmp.arc" | tag "\"step\":\"rimossi e compattato\"" >> "$o/update.jsonl"
    $J unpack --archive "$o/tmp.arc" --no-write | tag "\"variant\":\"$v\",\"step\":\"verifica superstiti\"" >> "$o/update.jsonl"
done
rm -f "$o/tmp.arc" "$o/rotto.arc"

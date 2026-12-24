#!/bin/sh
# Raccolte crescenti, ordini diversi e dizionario congelato. Uso: scale.sh <manifesto> <risultati> <limiti...>
set -eu
here=$(cd "$(dirname "$0")" && pwd); J=$here/jpegbench; m=$1; r=$2; shift 2; mkdir -p "$r"
for n in "$@"; do for o in folder time random; do for v in B1 B2 B3-4k D2 D3 D3-8M D6; do
    $J pack --manifest "$m" --limit "$n" --order "$o" --variant "$v" --out "$r/tmp.arc" ${JB_ARGS:-} | sed "s/^{/{\"limit\":$n,\"order\":\"$o\",/" >> "$r/scale.jsonl"
done; done; done
python3 "$here/split.py" "$m" "$r/dev.jsonl" "$r/test.jsonl"
for v in B1 B2 B3-4k B3-64k D0 D2 D3 D3-file D6; do
    $J pack --manifest "$r/test.jsonl" --variant "$v" --out "$r/tmp.arc" ${JB_ARGS:-} | sed 's/^{/{"set":"test",/' >> "$r/split.jsonl"
done
for v in D2 D3 D6; do
    $J pack --manifest "$r/test.jsonl" --dict-from "$r/dev.jsonl" --variant "$v" --out "$r/tmp.arc" ${JB_ARGS:-} | sed 's/^{/{"set":"test, dizionario da sviluppo",/' >> "$r/split.jsonl"
    $J unpack --archive "$r/tmp.arc" --no-write ${JB_ARGS:-} >> "$r/split-unpack.jsonl"
done
rm -f "$r/tmp.arc"

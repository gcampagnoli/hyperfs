#!/bin/sh
# Matrice su una raccolta. Uso: run.sh <manifesto> <cartella-risultati> <varianti...>
# Ogni archivio viene estratto da un processo nuovo e confrontato con gli originali; poi l'estratto si cancella.
set -eu
J=$(cd "$(dirname "$0")" && pwd)/jpegbench; m=$1; r=$2; shift 2; mkdir -p "$r"
for v in "$@"; do
    $J pack --manifest "$m" --variant "$v" --out "$r/$v.arc" ${JB_ARGS:-} > "$r/$v.pack.json"
    rm -rf "${r:?}/restored-$v"
    $J unpack --archive "$r/$v.arc" --out "$r/restored-$v" ${JB_ARGS:-} > "$r/$v.unpack.json"
    $J verify --manifest "$m" --restored "$r/restored-$v" > "$r/$v.verify.json"
    rm -rf "${r:?}/restored-$v"
    printf '%s ' "$v"; cat "$r/$v.verify.json"
    python3 -c 'import json,sys; p=json.load(open(sys.argv[1])); print("   A=%d S=%d risparmio %.3f%% (%.1f s, %d MiB)"%(p["A"],p["S"],100*(p["S"]-p["A"])/p["S"],p["seconds"],p["peak_rss_mib"]))' "$r/$v.pack.json"
done

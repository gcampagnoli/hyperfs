#!/bin/bash
# F6: esegue le prove A-F e raccoglie i risultati in <cartella>/risultati. Uso: run-f6.sh <cartella-di-lavoro> [ripetizioni-F]
# Nessun dato reale: il corpus e' sintetico (gen_corpus.py). Tutto si svolge in file immagine e in VM.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$HERE/../..
W=${1:?uso: run-f6.sh <cartella-di-lavoro> [ripetizioni-F]}; REP=${2:-3}
HFS=$TOP/user/build; R=$W/risultati; C=$W/corpus
mkdir -p "$R"
[ -d "$C/rappresentativo" ] || python3 "$HERE/gen_corpus.py" "$C" 1.0 | tee "$R/corpus.txt"

now() { date +%s.%N; }
used_ext4() { dumpe2fs -h "$1" 2>/dev/null | awk -F: '/^Block count/{b=$2} /^Free blocks/{f=$2} /^Block size/{s=$2} END{printf "%d", (b-f)*s}'; }

echo "== Prova A: Maildir su ext4 (mke2fs -d, nessun montaggio) e su HyperFS senza ottimizzazioni (hyperfs-import)"
for set in rappresentativo ripetizioni incomprimibile; do
  d=$C/$set; logical=$(du -sb "$d" | cut -f1); nfiles=$(find "$d" -type f | wc -l)
  size_mb=$(( logical / 1048576 * 5 / 4 + 96 ))
  img=$W/a_ext4_$set.img; empty=$W/a_ext4_empty.img
  rm -f "$img" "$empty"; truncate -s ${size_mb}M "$img"; truncate -s ${size_mb}M "$empty"
  mke2fs -q -t ext4 -b 4096 -F "$empty" >/dev/null 2>&1
  t0=$(now); mke2fs -q -t ext4 -b 4096 -F -d "$d" "$img" >/dev/null 2>&1; t1=$(now)
  e_used=$(used_ext4 "$img"); e_empty=$(used_ext4 "$empty")
  hi=$W/a_hfs_$set.img
  t2=$(now); out=$("$HFS/hyperfs-import" --slack-mb 16 "$d" "$hi"); t3=$(now)
  h_used=$(echo "$out" | sed 's/.*(\([0-9]*\) usati).*/\1/')
  "$HFS/fsck.hyperfs" "$hi" >/dev/null
  python3 - "$set" "$logical" "$nfiles" "$e_used" "$e_empty" "$t0" "$t1" "$h_used" "$t2" "$t3" > "$R/A_$set.json" <<'PY'
import json,sys
s,logical,nf,eu,ee,t0,t1,hu,t2,t3=sys.argv[1:]
print(json.dumps({"insieme":s,"byte_logici":int(logical),"file":int(nf),"ext4_occupati":int(eu),"ext4_vuoto":int(ee),"ext4_netto":int(eu)-int(ee),
  "ext4_durata_s":round(float(t1)-float(t0),2),"hyperfs_occupati":int(hu)*4096,"hyperfs_durata_s":round(float(t3)-float(t2),2)}))
PY
  cat "$R/A_$set.json"
done

echo "== Prove B-E: analizzatore offline (due esecuzioni per verificare la ripetibilita')"
for set in rappresentativo ripetizioni incomprimibile; do
  "$HFS/hyperfs-f6" "$C/$set" > "$R/BE_$set.json"
  "$HFS/hyperfs-f6" "$C/$set" > "$R/BE_${set}_bis.json"
  python3 - "$R/BE_$set.json" "$R/BE_${set}_bis.json" <<'PY'
import json,sys,re
def strip(d):
    if isinstance(d,dict): return {k:strip(v) for k,v in d.items() if not re.search(r'(^|_)(cpu|durata|tempo|ram)', k) and not k.endswith('_s') and k!='ram_max_mb'}
    return d
a,b=[strip(json.load(open(f))) for f in sys.argv[1:]]
assert a==b, "risultati diversi fra due esecuzioni: " + sys.argv[1]
print("ripetibile:", sys.argv[1].split('/')[-1])
PY
done

echo "== Prova F: traffico di posta con l'ottimizzatore, $REP ripetizioni per 1 e 2 vCPU"
unset KERNEL KO
for cpus in 1 2; do for i in $(seq 1 "$REP"); do
  VM_CPUS=$cpus F6_SECS=12 "$TOP/tools/vm/run-vm-f6-test.sh" "$W/f_${cpus}_$i" "$C/rappresentativo" > "$R/F_${cpus}_$i.txt" 2>&1 || { echo "prova F fallita ($cpus,$i)"; tail -5 "$R/F_${cpus}_$i.txt"; exit 1; }
  cp "$W/f_${cpus}_$i/vm.log" "$R/F_${cpus}_$i.vm.log"
  echo "  vCPU=$cpus ripetizione $i: ok"
done; done
echo "== fatto: $R"

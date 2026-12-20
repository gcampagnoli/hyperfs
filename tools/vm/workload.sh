#!/bin/sh
# Carico di scrittura deterministico: lo stesso script gira nella VM su /mnt (HyperFS)
# e sull'host su una copia dell'albero; i risultati devono coincidere byte per byte.
# uso: workload.sh <radice> <file-casuale-di-1MiB>
D=$1; P=$2
set -e
sl() { dd if="$P" bs=4096 skip="$1" count="$2" 2>/dev/null; }     # fetta di blocchi da 4 KiB

# --- albero nuovo, file piccoli e grandi
mkdir -p $D/w/a/b/c $D/w/d
for i in $(seq 1 300); do echo "contenuto del file $i" > $D/w/a/f$i; done
sl 0 256 > $D/w/big                    # 1 MiB
sl 0 256 >> $D/w/big                   # append -> 2 MiB
sl 10 5 | dd of=$D/w/big bs=4096 seek=10 conv=notrunc 2>/dev/null      # sovrascrittura allineata
printf 'XYZ0123456789' | dd of=$D/w/big bs=1 seek=5001 conv=notrunc 2>/dev/null   # non allineata
sl 3 7 > $D/w/mid
truncate -s 20000 $D/w/mid             # accorcia a meta' blocco
truncate -s 60000 $D/w/mid             # allunga (buco a zero)
printf 'in coda' | dd of=$D/w/mid bs=1 seek=59990 conv=notrunc 2>/dev/null
truncate -s 3000000 $D/w/sparso
printf 'dopo il buco' | dd of=$D/w/sparso bs=1 seek=2999000 conv=notrunc 2>/dev/null
sl 100 30 > $D/w/d/x; truncate -s 0 $D/w/d/x; sl 200 3 > $D/w/d/x      # svuota e riscrive

# --- rinomina, link, symlink, speciali
mv $D/w/a/f1 $D/w/a/b/c/f1_spostato
mv $D/w/a/f2 $D/w/a/f3                                  # rinomina con sovrascrittura
mv $D/w/a/b $D/w/d/b_spostata                           # directory fra genitori diversi
ln $D/w/a/f4 $D/w/a/hardlink4
ln $D/w/big $D/w/d/big_link
ln -s ../a/f4 $D/w/d/simbolico
ln -s "$(printf 'x%.0s' $(seq 1 300))" $D/w/d/simbolico_lungo
mkfifo $D/w/fifo
chmod 640 $D/w/a/f6; chmod 4755 $D/w/a/f7 2>/dev/null || true

# --- cancellazioni
for i in $(seq 5 60); do rm $D/w/a/f$i; done
rm $D/w/a/hardlink4                                     # f4 resta (nlink 1)
mkdir $D/w/vuota; rmdir $D/w/vuota

# --- molte voci in una directory (split dell'albero), poi cancellazione di meta'
mkdir $D/w/molti
for i in $(seq 1 1500); do echo $i > $D/w/molti/riga_numero_$i; done
for i in $(seq 1 2 1500); do rm $D/w/molti/riga_numero_$i; done
for i in $(seq 1 100); do sl $((i % 200)) 1 > $D/w/molti/pieno_$i; done

# --- su file preesistenti (se ci sono): inline -> normale, accorciamenti, cancellazioni
if [ -d $D/nuovi ]; then
  echo "aggiunta" >> $D/nuovi/piccolo.txt                # inline piccolo
  echo "aggiunta" >> $D/nuovi/senza_estensione           # file che era in blocchi
  truncate -s 10 $D/nuovi/spostato.bin
  mv $D/nuovi/foto.jpg $D/nuovi/foto_rinominata.jpg
  rm $D/nuovi/vuoto.txt
  sl 50 4 > $D/nuovi/vuoto2.txt
  rm -r $D/nuovi/sotto
  truncate -s 5000 $D/vecchi/testo.txt
  echo "riscritto" > $D/vecchi/copia_casuale.bin         # tronca e riscrive
fi
sync

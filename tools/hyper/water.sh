#!/bin/bash
# water.sh OUTDIR W H [THREADS [HZ]]: the tiles' water as pictures (no THREADS) or as a measurement
# water.sh OUTDIR DESK.ppm PERCENT [THREADS]: the same for the panel of a question
set -e
cd "$(dirname "$0")"; O=$1; mkdir -p "$O"; rm -f "$O"/*.ppm "$O"/*.o; P=water; case "$2" in *.ppm) P=look;; esac
F="-std=c++17 -O2 -Wall -Wno-unused -DHV_FB_VA=0ull -DHV_VA=0ull -DHV_HOST -fno-builtin -I../../src/hyper"
for f in water look; do g++ $F -msse4.1 -O3 -ffast-math -mno-avx -c ../../src/hyper/hv_$f.cpp -o "$O/$f.o"; done
g++ $F -include atomic -c ${P}_host.cpp -o "$O/m.o"
for f in hv_draw tile_word tile_rescue tile_spares tile_ask; do g++ $F -msse4.1 -c ../../src/hyper/$f.cpp -o "$O/$f.o"; done
g++ -o "$O/$P" "$O"/*.o -lpthread
"$O/$P" "$@"

#!/bin/bash
# walk.sh PICS_DIR OUT_DIR : every place, every choice and three screen sizes, one picture of
# each (ppm). play.cpp checks at every key that no brightness jumps; a wild run presses keys
# in the middle of everything. also a damaged file.
set -e; export ASAN_OPTIONS=detect_leaks=0
H=$(cd "$(dirname "$0")" && pwd); mkdir -p "$2"; T=$(mktemp -d); trap 'rm -rf $T' EXIT
g++ -std=c++17 -O1 -g -fwrapv -fsanitize=address,undefined -fno-sanitize-recover "$H/play.cpp" "$H"/../../../src/faultscreen/*.cpp -o $T/play
n=0
for f in "$1"/F*.PIC plain; do
    b=$(basename "$f" .PIC); [ $b = plain ] && f=-
    for s in "2560 1600 4" "1920 1080 4" "1024 768 2"; do
        set -- "$1" "$2" $s; z=$3x$4
        for c in 0 1 2 3; do
            name=(restore rebuild what off); o="$2/$b-$z-${name[$c]}.ppm"
            { echo "details Kurono stopped itself to keep your data safe.|When: 2026-12-25 12:02:01|Why: a page fault"
              for i in $(seq 1 $c); do echo "key down $((3000 + i * 90))"; done
              [ $c = 0 ] && echo "frame $2/$b-$z-calm.ppm $3 $4 $5 3000"
              echo "key enter 4000"; echo "due 4499"; echo "due 4500"
              [ $c = 1 ] && echo "progress 2500 5200"
              echo "frame $o $3 $4 $5 $([ $c = 2 ] && echo 6200 || echo 5300)"
              [ $c = 1 ] && echo "done 6500"
              echo "over 9500"; } | $T/play "$f" > $T/log || { cat $T/log; exit 1; }
            grep -q "due 4499 0" $T/log && grep -q "due 4500 $((c + 1))" $T/log || { echo "$o: the action came at the wrong time"; cat $T/log; exit 1; }
            [ $c = 2 ] || grep -q "over 9500 1" $T/log || { echo "$o: does not end"; exit 1; }
            n=$((n + 1))
        done
    done
done
for f in "$1"/F*.PIC; do
    { t=1000; for i in $(seq 1 400); do t=$((t + RANDOM % 330)); k=(up down enter back back); echo "key ${k[$((RANDOM % 5))]} $t"
        [ $((RANDOM % 9)) = 0 ] && echo "progress $((RANDOM % 4096)) $t"; [ $((RANDOM % 40)) = 0 ] && echo "fail $t"; [ $((RANDOM % 60)) = 0 ] && echo "done $t"; done; } > $T/wild
    $T/play "$f" < $T/wild > $T/log || { cat $T/log; exit 1; }
done
head -c 300000 "$(ls "$1"/F*.PIC | head -1)" > $T/cut.PIC; echo "over 1" | $T/play $T/cut.PIC | grep -q "plain 1"
echo "PASS $n walks"

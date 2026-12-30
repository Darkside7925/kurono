#!/bin/bash
# cutboot20.sh WT [TAG] - make saved cut states and boot 20 of them in Kurono, each with a
# second cut inside its replay/mount.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: cutboot20.sh WT [TAG]}; TAG=${2:-cutboot20}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}
GEN="${TAG}_gen"; FAILS=0; N=20
check() { if [ "$2" -eq 0 ]; then echo "cutboot20: PASS $1"; else echo "cutboot20: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
rm -rf "$P".*; mkdir -p "$P"
SAVE=20 KEEP=1 bash "$HERE/cutlog.sh" "$WT" 80 "$GEN" > "$P.gen.out" 2>&1; r=$?
tail -3 "$P.gen.out"
grep -aq '^CUTLOG: PASS' "$P.gen.out" && [ $r -eq 0 ]; check "cutlog made the saved states" $?
states=()
for f in "$R/${WT}_${GEN}.work"/c.raw.*.img "$R/${WT}_${GEN}.work2"/c.raw.*.img; do [ -f "$f" ] && states+=("$f"); done
[ "${#states[@]}" -ge "$N" ]; check "at least $N saved states (${#states[@]})" $?
n=0
for raw in "${states[@]}"; do
  [ "$n" -lt "$N" ] || break
  n=$((n + 1))
  CUTS2=2 KEEP=1 bash "$HERE/cutboot.sh" "$WT" "$R/${WT}_${GEN}.img" "$raw" "${TAG}_$n" > "$P.$n.out" 2>&1; r=$?
  grep -aq '^cutboot: PASS' "$P.$n.out" && [ $r -eq 0 ]; check "booted cut state $n" $?
  rm -f "$raw" "${raw%.img}.promise"
done
[ "$n" -eq "$N" ]; check "booted $n of $N cut states" $?
rm -rf "$R/${WT}_${GEN}".* "$R/${WT}_${TAG}_"[0-9]*.img "$R/${WT}_${TAG}_"[0-9]*.work "$R/${WT}_${TAG}_"[0-9]*.wlog "$R/${WT}_${TAG}_"[0-9]*.serve
[ $FAILS -eq 0 ] && echo "cutboot20: PASS all ($WT $TAG)" || echo "cutboot20: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS -eq 0 ]

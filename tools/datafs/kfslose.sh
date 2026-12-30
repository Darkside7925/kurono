#!/bin/bash
# kfslose.sh WT [TAG] - the KURONO.KFS store: a restore that ran out of memory must not cost
# the user files at the next save (kurono.kfs.losetest drops every Nth entry), and a change in
# /apps or /opt alone must be saved.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: kfslose.sh WT [TAG]}; TAG=${2:-kfslose}; W=$(wt_dir "$WT"); P=$R/${WT##*/}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "kfslose: PASS $1"; else echo "kfslose: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
rm -f "$P".*
PACK="${PACKDIR:-$W/build/pack}" DEVKIT=0 PARTSZ_MB=1024 bash "$HERE/mkdisk.sh" "$P.img" nvme old > "$P.mk" 2>&1 || die mkdisk
go() { # NAME FLAGS STEPS
    STOP_RX='\[power\] powering the machine off' STOP_GRACE=2 bash "$HERE/boot.sh" "$WT" "${P##*/}_$1" "$P.img" 150 "kurono.ken.enforce=0 $2 kurono.backuptest=$3+poweroff" > "$P.$1.boot" 2>&1
    L=${P}_$1.log
    grep -aE 'kbtest\] (step [0-9]*: get|step FAILED|FAILED|ALL)|RESTORE incomplete|save (ok|FAILED)|could not be saved' "$L" | cut -c1-160 | grep -B1 -A1 -E 'FAILED|incomplete|save' | head -20
    [ "$(panic_count "$L")" = 0 ] && grep -aq '\[power\] powering the machine off' "$L"
}
passed() { grep -aq '\[kbtest\] step' "$L" && ! grep -aq '\[kbtest\] step FAILED' "$L"; }
puts=""; gets=""
for i in 1 2 3 4 5 6 7 8; do
    puts="$puts+put:/home/user/l/d$i/f:v$i+put:/opt/t/f$i:o$i"; gets="$gets+get:/home/user/l/d$i/f:v$i+get:/opt/t/f$i:o$i"
done
go w1 "" "${puts#+}+save"; check "files written and saved" $?; passed; check "first save" $?
go w2 "" "put:/apps/t/a:a1+put:/apps/t/b:b1+put:/apps/t/c:c1+save"; check "apps written" $?; passed; check "second save" $?
for n in ${LOSE:-2 3 5}; do
    go lose$n "kurono.kfs.losetest=$n" "apps+put:/home/user/new$n:n$n+save"; check "start that lost every ${n}th entry" $?
    grep -aq 'RESTORE incomplete' "$L"; check "the loss is in the log ($n)" $?
    go read$n "" "${gets#+}+get:/home/user/new$n:n$n"; passed; check "nothing lost at home or in /opt ($n)" $?
    go apps$n "" "apps+get:/apps/t/a:a1+get:/apps/t/b:b1+get:/apps/t/c:c1"; passed; check "nothing lost in /apps ($n)" $?
done
# the first save of a boot always writes; it is the next one that has to see the change
go oa "" "apps+save+put:/apps/t/only:y1+save"; go ob "" "apps+get:/apps/t/only:y1"; passed; check "a change in /apps alone is saved" $?
go oc "" "save+put:/opt/t/only:z1+save"; go od "" "get:/opt/t/only:z1"; passed; check "a change in /opt alone is saved" $?
go oe "" "apps+save"; grep -aq 'user data unchanged' "$L"; check "no change: no rewrite" $?
[ "$FAILS" = 0 ] && { echo "KFSLOSE: PASS"; rm -f "$P.img" "$P.img".*; exit 0; }
echo "KFSLOSE: FAIL ($FAILS)"; exit 1

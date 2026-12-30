#!/bin/bash
# storeapps.sh WT [TAG] [APPS] - install and start store apps on the ext4 volume, once on a new disk
# and again on the same one (then the packages are linked, not unpacked). needs the internet.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: storeapps.sh WT [TAG] [APPS]}; TAG=${2:-storeapps}; APPS=${3:-foot mousepad mousepad mousepad}; W=$(wt_dir "$WT"); P=$R/${WT##*/}_${TAG}; FAILS=0; n=0
check() { if [ "$2" -eq 0 ]; then echo "storeapps: PASS $1"; else echo "storeapps: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
rm -f "$P".*
PACK="${PACKDIR:-$W/build/pack}" DEVKIT=0 DATA_MB=2048 KFS=0 bash "$HERE/mkdisk.sh" "$P.img" nvme datafs > "$P.mk" 2>&1 || die mkdisk
for a in $APPS; do
    n=$((n + 1)); L=${P}_$n.log
    STOP_RX='storetest\] native (PASS|FAIL)' STOP_GRACE=2 bash "$HERE/boot.sh" "$WT" "${P##*/}_$n" "$P.img" ${SECS:-900} "kurono.storetest=native:$a" > "$P.$n.boot" 2>&1
    grep -aE 'trial verdict|files missing in the trial|could not link|xkbcommon: ERROR|match font|RAM-ONLY' "$L" | cut -c1-170 | sort | uniq -c | head -8
    grep -aq 'storetest\] native PASS' "$L" && [ "$(panic_count "$L")" = 0 ]; check "$a, start $n" $?
done
extract_part "$P.img" KURONO-DATA "$P.vol"; e2fsck -fy "$P.vol" > "$P.fsck" 2>&1; e2fsck -fn "$P.vol" > "$P.fsck2" 2>&1; check "e2fsck clean after the journal" $?
grep -qE 'Fix|Inode .* (wrong|corrupt)|differ' "$P.fsck" && { grep -E 'Fix|differ' "$P.fsck" | head -5; check "nothing to fix" 1; }
rm -f "$P.vol"
[ $FAILS = 0 ] && { rm -f "$P.img" "$P.img".*; echo "storeapps: PASS all ($WT $TAG)"; exit 0; }
echo "storeapps: FAIL $FAILS check(s) ($WT $TAG)"; exit 1

#!/bin/bash
# limtest.sh WT [TAG] - the whole limtest suite with the data volume mounted; no fail.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: limtest.sh WT [TAG]}; TAG=${2:-limtest}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "limtest: PASS $1"; else echo "limtest: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need sgdisk truncate e2fsck
rm -rf "$P".*; mkdir -p "$P.serve"
PACK="$W/build/pack" DEVKIT=0 DATA_MB=200 KFS=0 bash "$HERE/mkdisk.sh" "$P.img" nvme datafs > "$P.mk" 2>&1 || die "mkdisk, see $P.mk"
DOWN_RX='\[limtest\] DONE pass=' bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_lim" "$P.img" 300 "kurono.limtest=1" > "$P.boot" 2>&1 || true
L="$R/${WT}_${TAG}_lim.log"
grep -aE '\[limtest\] (part A done|ext4 volume|suite done|DONE)' "$L" | tr -d '\0' | tail -12
grep -aqE '\[limtest\] DONE pass=[0-9]+ fail=0' "$L"; check "limtest DONE fail=0 with the data volume mounted" $?
grep -aq '\[datafs\] mounted KURONO-DATA read-write' "$L" && grep -aq '\[datafs\] Active: the mount table serves the volume' "$L"; check "data volume was mounted and served" $?
[ "$(panic_count "$L")" = 0 ]; check "no panic" $?
extract_part "$P.img" KURONO-DATA "$P.vol"; e2fsck -fn "$P.vol" > "$P.fsck" 2>&1; r=$?; [ $r -eq 0 ] || head -8 "$P.fsck"
check "e2fsck -fn rc=$r after limtest" $r
[ -n "${KEEP:-}" ] || rm -rf "$P.img" "$P.vol" "$P".img.* "$P".*
[ $FAILS = 0 ] && echo "limtest: PASS all ($WT $TAG)" || echo "limtest: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS -eq 0 ]

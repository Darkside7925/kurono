#!/bin/bash
# migsmall.sh WT [TAG] - KURONO-DATA is too small for what is in KURONO.KFS.
#
# The move cannot finish: that session must go on with KURONO.KFS, save there, and say so on the
# screen (runs/WT_TAG_small1.png). Files changed and deleted meanwhile count: once the volume is big
# enough the move finishes with the newest of everything and nothing deleted comes back.
# Env SMALL_MB=40, KEEP=1.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: migsmall.sh WT [TAG]}; TAG=${2:-migsmall}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0; MB=${SMALL_MB:-40}
check() { if [ "$2" -eq 0 ]; then echo "migsmall: PASS $1"; else echo "migsmall: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
rm -rf "$P".*; mkdir -p "$P.serve"
python3 "$HERE/migcut.py" tree "$P.serve" || die tree
python3 - "$P.serve" <<'PY'
import json, sys
w = json.load(open(sys.argv[1] + "/want.json"))["want"]
skip = ("/home/user/mig/small/n1", "/home/user/mig/small/n2")
open(sys.argv[1] + "/sums", "w").write("".join(f"{v[1]}  {k}\n" for k, v in w.items() if v[0] == "f" and "\t" not in k and k not in skip))
PY
# in a KURONO.KFS session /apps comes back only when firefox starts, so it is checked after the move
grep -v "  /apps/" "$P.serve/sums" > "$P.serve/sums_kfs"; N=$(wc -l < "$P.serve/sums_kfs"); NA=$(wc -l < "$P.serve/sums")
PACK="$W/build/pack" DEVKIT=0 bash "$HERE/mkdisk.sh" "$P.img" nvme old > "$P.mk" 2>&1 || die "mkdisk, see $P.mk"
read -r SRVPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"; trap 'kill $SRVPID 2>/dev/null' EXIT
for x in fill change; do sed "s/@PORT@/$PORT/; s/@MODE@/$x/" "$HERE/workloads/migcut_guest.sh" > "$P.serve/$x.sh"; done
for x in small1 small2 grown; do sed "s/@PORT@/$PORT/; s/@MODE@/$x/" "$HERE/workloads/migsmall_guest.sh" > "$P.serve/$x.sh"; done
go() { DOWN_RX='\[migcut\] (FILL DONE|CHANGE DONE|SMALL DONE)' bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_$1" "$P.img" 400 "kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/$1.sh ${EXTRA_FLAGS:-}" > "$P.boot_$1" 2>&1
    grep -aq '\[power\] powering the machine off' "${P}_$1.log" && [ "$(panic_count "${P}_$1.log")" = 0 ]; check "$1: ran, clean shutdown, no panic" $?; }
go fill; go change
END=$(sgdisk -i 1 "$P.img" | awk '/Last sector/ { print $3 }'); S=$(((END + 2048) / 2048 * 2048)); I=$(sgdisk -p "$P.img" | awk '$1 ~ /^[0-9]+$/ { n = $1 } END { print n + 1 }')
truncate -s $(((S + 600 * 2048 + 4096) * 512)) "$P.img"; sgdisk -e "$P.img" > /dev/null 2>&1
sgdisk -n "$I:$S:+$((MB * 2048 - 1))" -t "$I:8300" -c "$I:KURONO-DATA" "$P.img" > /dev/null || die sgdisk
G=$(sgdisk -i "$I" "$P.img" | awk '/unique GUID/ { print $4 }')
truncate -s ${MB}M "$P.d"; mkfs.ext4 -q -b 4096 -L KURONO-DATA "$P.d" || die mkfs
dd if="$P.d" of="$P.img" bs=1M seek=$((S * 512)) oflag=seek_bytes conv=notrunc status=none
EXTRA_FLAGS="kurono.datafs=ext4 ${EXTRA_FLAGS:-}"
for x in small1 small2; do
    SNAP_AT_RX='SMALL START' SNAP_DELAY=1 SNAP_OUT="${P}_$x.png" go $x; L=${P}_$x.log
    grep -a '\[datafs\]' "$L" | cut -c1-150 | tail -6
    grep -aq 'migrate INCOMPLETE' "$L" && grep -aq 'KURONO.KFS stays the store' "$L"; check "$x: the move stops, KURONO.KFS stays the store" $?
    grep -aq "\[migcut\] CHECK ok=$N bad=0" "$L"; r=$?; check "$x: every file is there: $(grep -ao 'CHECK ok.*' "$L" | head -1 | tr -d '\r')" $r
    read -r a b <<< "$(part_extent "$P.img" KURONO)"; mdir -b -i "$P.img@@$((a * 512))" :: > "$P.ls" 2>&1
    grep -q 'KURONO.KFS' "$P.ls" && ! grep -q 'KURONO.OLD' "$P.ls"; check "$x: KURONO.KFS kept" $?
done
grep -aq '\[migcut\] KEPT saved in small1 gone' "${P}_small2.log"; r=$?; check "small2: what small1 saved is there ($(grep -ao 'KEPT.*' "${P}_small2.log" | tr -d '\r'))" $r
dd if="$P.img" of="$P.d" bs=1M iflag=skip_bytes,count_bytes skip=$((S * 512)) count=$((MB << 20)) status=none
e2fsck -fn "$P.d" > "$P.fsck" 2>&1; r=$?; [ $r -eq 0 ] || grep -vE '^Pass [0-9]|^e2fsck [0-9]|^$' "$P.fsck" | head -8; check "e2fsck -fn rc=$r on the small volume" $r
e2fsck -fy "$P.d" > /dev/null 2>&1 || true
truncate -s 600M "$P.d"; resize2fs "$P.d" > /dev/null 2>&1 || die resize2fs
sgdisk -d "$I" -n "$I:$S:+$((600 * 2048 - 1))" -t "$I:8300" -c "$I:KURONO-DATA" -u "$I:$G" "$P.img" > /dev/null || die "sgdisk grow"
dd if="$P.d" of="$P.img" bs=1M seek=$((S * 512)) oflag=seek_bytes conv=notrunc status=none
go grown; L=${P}_grown.log; grep -a '\[datafs\]' "$L" | cut -c1-150 | tail -6
grep -aq '\[datafs\] migrate ok' "$L"; check "grown: the move finishes" $?
grep -aq "\[migcut\] CHECK ok=$NA bad=0" "$L"; r=$?; check "grown: every file is there: $(grep -ao 'CHECK ok.*' "$L" | head -1 | tr -d '\r')" $r
grep -aq '\[migcut\] KEPT saved in small2 gone' "$L"; r=$?; check "grown: the newest of everything ($(grep -ao 'KEPT.*' "$L" | tr -d '\r'))" $r
mdir -b -i "$P.img@@$((a * 512))" :: > "$P.ls" 2>&1; grep -q 'KURONO.OLD' "$P.ls" && ! grep -q 'KURONO.KFS' "$P.ls"; check "grown: KURONO.KFS set aside as KURONO.OLD" $?
extract_part "$P.img" KURONO-DATA "$P.d"; e2fsck -fn "$P.d" > "$P.fsck" 2>&1; r=$?; [ $r -eq 0 ] || grep -vE '^Pass [0-9]|^e2fsck [0-9]|^$' "$P.fsck" | head -8; check "e2fsck -fn rc=$r after the move" $r
[ -n "${KEEP:-}" ] || rm -rf "$P.img" "$P".img.* "$P.d" "$P.serve"
[ $FAILS = 0 ] && echo "migsmall: PASS all ($WT $TAG)" || echo "migsmall: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]

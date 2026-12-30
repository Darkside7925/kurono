#!/bin/bash
# migcut.sh WT [CUTS=60] [TAG] - power cuts while KURONO.KFS moves to KURONO-DATA. The boot that moves
# the files is recorded with blklogwrites. migcut.py builds CUTS states of the disk that a cut in that
# boot can leave. Until DATAFS.CFG says ready, KURONO.KFS must be there unchanged; after that the
# volume must hold every file.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: migcut.sh WT [CUTS] [TAG]}; N=${2:-60}; TAG=${3:-migcut}
W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; SEED=${SEED:-1}; MB=${DATA_MB:-600}; BOOTS=${BOOTS:-4}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "migcut: PASS $1"; else echo "migcut: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need sgdisk e2fsck debugfs python3
rm -rf "$P".*; mkdir -p "$P.serve" "$P.work"
python3 "$HERE/migcut.py" tree "$P.serve" || die tree
python3 - "$P.serve" <<'PY'
import json, sys
w = json.load(open(sys.argv[1] + "/want.json"))["want"]
open(sys.argv[1] + "/sums", "w").write("".join(f"{v[1]}  {k}\n" for k, v in w.items() if v[0] == "f" and "\t" not in k))
PY
SUMS=$(wc -l < "$P.serve/sums")
PACK="$W/build/pack" DEVKIT=0 bash "$HERE/mkdisk.sh" "$P.img" nvme old > "$P.mk" 2>&1 || die "mkdisk, see $P.mk"
read -r SRVPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"
trap 'kill $SRVPID 2>/dev/null' EXIT
for x in fill change check; do sed "s/@PORT@/$PORT/; s/@MODE@/$x/" "$HERE/workloads/migcut_guest.sh" > "$P.serve/$x.sh"; done
go() {   # TAG IMG MODE FLAGS [LOG]
    BLKLOG=${5:-} DOWN_RX="\\[migcut\\] (FILL DONE|CHANGE DONE|AFTER)" bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_$1" "$2" 150 "kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/$3.sh $4 ${EXTRA_FLAGS:-}" > "${P}_$1.boot" 2>&1
    grep -aq '\[power\] powering the machine off' "${P}_$1.log" && [ "$(panic_count "${P}_$1.log")" = 0 ]; }
go fill "$P.img" fill ""; r=$?; check "first session: $(grep -ao 'FILL DONE.*' "${P}_fill.log" | head -1)" $r
go change "$P.img" change ""; r=$?; check "second session: $(grep -ao 'CHANGE DONE.*' "${P}_change.log" | head -1)" $r
grep -a 'persist\] save' "${P}_change.log" | tail -2 | cut -c1-160
# KURONO-DATA behind KURONO
END=$(sgdisk -i 1 "$P.img" | awk '/Last sector/ { print $3 }'); START=$(((END + 2048) / 2048 * 2048)); IDX=$(sgdisk -p "$P.img" | awk '$1 ~ /^[0-9]+$/ { n = $1 } END { print n + 1 }')
truncate -s $(((START + MB * 2048 + 2048) * 512)) "$P.img"; sgdisk -e "$P.img" > /dev/null 2>&1
sgdisk -n "$IDX:$START:+$((MB * 2048))" -t "$IDX:8300" -c "$IDX:KURONO-DATA" "$P.img" > /dev/null || die sgdisk
mkfs_data_volume "$P.d" $MB || die mkfs; dd if="$P.d" of="$P.img" bs=1M seek=$((START * 512)) oflag=seek_bytes conv=notrunc,sparse status=none; rm -f "$P.d"
cp --sparse=always "$P.img" "$P.base"; truncate -s 16G "$P.wlog"
go move "$P.img" check "kurono.datafs=ext4" "$P.wlog"; r=$?; check "the move, clean shutdown: $(grep -ao '\[datafs\] migrate ok.*' "${P}_move.log" | cut -c1-120)" $r
grep -aq "CHECK ok=$SUMS bad=0" "${P}_move.log"; r=$?; check "guest reads every file after the move: $(grep -ao 'CHECK ok.*' "${P}_move.log" | head -1)" $r
python3 "$HERE/migcut.py" check "$P.img" "$P.serve/want.json"; check "host reads every file after the move" $?
SAVE=$BOOTS python3 "$HERE/migcut.py" cuts "$P.base" "$P.wlog" "$N" "$SEED" "$P.work" "$P.serve/want.json"; check "$N power cuts in the move" $?
k=0
for S in $(ls "$P".work/m.[0-9]*.img 2>/dev/null | sort -V | head -$BOOTS); do
    k=$((k + 1)); cp --sparse=always "$S" "$P.s$k.img"; rm -f "$P.wl$k"; truncate -s 16G "$P.wl$k"
    ( go s$k "$P.s$k.img" check "kurono.datafs=ext4" "$P.wl$k"; a=$?
      grep -aq "CHECK ok=$SUMS bad=0" "${P}_s$k.log"; b=$?
      python3 "$HERE/migcut.py" check "$P.s$k.img" "$P.serve/want.json" > "$P.c$k"; c=$?
      mkdir -p "$P.w$k"; python3 "$HERE/migcut.py" cuts "$S" "$P.wl$k" $((N / 3)) "$SEED" "$P.w$k" "$P.serve/want.json" > "$P.r$k" 2>&1; d=$?
      echo "$a $b $c $d" > "$P.v$k"; [ -n "${KEEP:-}" ] || rm -rf "$P.s$k.img" "$P.wl$k" ) &
done; wait
for i in $(seq 1 $k); do
    [ "$(cat "$P.v$i")" = "0 0 0 0" ]; r=$?; check "cut state $i booted (shutdown, guest, host, second cuts = $(cat "$P.v$i")): $(grep -aoE '\[datafs\] (migrate ok.*|migrate: removed.*|own Ext4Vol.*)' "${P}_s$i.log" | head -2 | cut -c1-90 | tr '\n' ' ') $(tail -1 "$P.r$i")" $r
    [ "$(cat "$P.v$i")" = "0 0 0 0" ] || cat "$P.c$i" "$P.r$i" | cut -c1-400
done
[ -n "${KEEP:-}" ] || rm -rf "$P.img" "$P".img.* "$P.base" "$P.wlog" "$P.work" "$P.serve"
[ $FAILS = 0 ] && echo "migcut: PASS all ($WT $TAG)" || echo "migcut: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]

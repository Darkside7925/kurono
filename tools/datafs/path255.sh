#!/bin/bash
# path255.sh WT [TAG] - limtest on the mounted data volume, and a 255-byte name created,
# renamed, stat'ed, kept across a restart, then unlinked; e2fsck -fn clean.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: path255.sh WT [TAG]}; TAG=${2:-path255}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "path255: PASS $1"; else echo "path255: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need sgdisk truncate dd debugfs e2fsck
rm -rf "$P".*; mkdir -p "$P.serve"
PACK="$W/build/pack" DEVKIT=0 DATA_MB=200 KFS=0 bash "$HERE/mkdisk.sh" "$P.img" nvme datafs > "$P.mk" 2>&1 || die "mkdisk, see $P.mk"
python3 - "$P" <<'PY'
import sys, os
p = sys.argv[1]
n1 = "n" * 255
n2 = "m" * 255
scripts = {
 "create.sh": f'''#!/busybox sh
F=/home/user/{n1}
G=/home/user/{n2}
echo hello > "$F"
[ -f "$F" ] && echo "[p7] created" > /dev/kmsg
mv "$F" "$G"
[ -f "$G" ] && echo "[p7] renamed" > /dev/kmsg
[ "$(cat "$G")" = hello ] && echo "[p7] content" > /dev/kmsg
[ "$(busybox wc -c < "$G")" -eq 6 ] && echo "[p7] size" > /dev/kmsg
sync
''',
 "check.sh": f'''#!/busybox sh
G=/home/user/{n2}
[ -f "$G" ] && [ "$(cat "$G")" = hello ] && echo "[p7] PERSIST" > /dev/kmsg
rm "$G"
[ ! -e "$G" ] && echo "[p7] UNLINKED" > /dev/kmsg
sync
'''}
for k, v in scripts.items():
    open(os.path.join(p + ".serve", k), "w").write(v)
PY
read -r SPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"; trap 'kill $SPID 2>/dev/null' EXIT
F="kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT"
DOWN_RX='\[p7\] size' bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_write" "$P.img" 150 \
  "$F/create.sh" > "$P.write.boot" 2>&1
L="$R/${WT}_${TAG}_write.log"
grep -aq '\[p7\] created' "$L" && grep -aq '\[p7\] renamed' "$L" && grep -aq '\[p7\] content' "$L" && grep -aq '\[p7\] size' "$L"; check "255-byte name create/rename/stat" $?
grep -aq 'powering the machine off' "$L" && [ "$(panic_count "$L")" = 0 ]; check "write boot clean, no panic" $?
extract_part "$P.img" KURONO-DATA "$P.vol"; e2fsck -fn "$P.vol" > "$P.fs1" 2>&1; r=$?; [ $r -eq 0 ] || head -8 "$P.fs1"; check "e2fsck -fn rc=$r after create" $r
N2=$(python3 -c 'print("m"*255)')
debugfs -R "stat /home/user/$N2" "$P.vol" 2>/dev/null | grep -q 'Type: regular'; check "255-byte file is on the ext4 volume" $?
DOWN_RX='\[p7\] UNLINKED' bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_restart" "$P.img" 150 \
  "$F/check.sh" > "$P.restart.boot" 2>&1
L2="$R/${WT}_${TAG}_restart.log"
grep -aq '\[p7\] PERSIST' "$L2" && grep -aq '\[p7\] UNLINKED' "$L2"; check "255-byte file survived the restart and unlinked" $?
grep -aq 'powering the machine off' "$L2" && [ "$(panic_count "$L2")" = 0 ]; check "restart boot clean, no panic" $?
extract_part "$P.img" KURONO-DATA "$P.vol"; e2fsck -fn "$P.vol" > "$P.fs2" 2>&1; r=$?; [ $r -eq 0 ] || head -8 "$P.fs2"; check "e2fsck -fn rc=$r after unlink" $r
debugfs -R "stat /home/user/$N2" "$P.vol" 2>/dev/null | grep -q 'Type: regular'; [ $? -ne 0 ]; check "255-byte file is gone" $?
# limtest with the data volume mounted
DOWN_RX='\[limtest\] DONE pass=' bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_lim" "$P.img" 300 \
  "kurono.limtest=1" > "$P.lim.boot" 2>&1 || true
LL="$R/${WT}_${TAG}_lim.log"
grep -aE '\[limtest\] (part A done|ext4 volume|suite done|DONE)' "$LL" | tr -d '\0' | tail -10
grep -aqE '\[limtest\] DONE pass=[0-9]+ fail=0' "$LL"; check "limtest DONE fail=0 with the data volume mounted" $?
extract_part "$P.img" KURONO-DATA "$P.vol"; e2fsck -fn "$P.vol" > "$P.fs3" 2>&1; r=$?; [ $r -eq 0 ] || head -8 "$P.fs3"; check "e2fsck -fn rc=$r after limtest" $r
[ -n "${KEEP:-}" ] || rm -rf "$P.img" "$P.vol" "$P".img.* "$P.serve" "$P".*
[ $FAILS = 0 ] && echo "path255: PASS all ($WT $TAG)" || echo "path255: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]

#!/bin/bash
# synclat.sh WT [TAG] - msync and sync on the data volume must not hold up the other programs: the
# longest short call of another process is shown while MB of mapped pages are written back
# (workloads/synclat.c), with the global sync (kurono.kls.sync=global) next to it. Env: MB=128
# ROUNDS=6
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: synclat.sh WT [TAG]}; TAG=${2:-synclat}; W=$(wt_dir "$WT"); P=$R/${WT##*/}_${TAG}; FAILS=0; MB=${MB:-128}; ROUNDS=${ROUNDS:-6}
check() { if [ "$2" -eq 0 ]; then echo "synclat: PASS $1"; else echo "synclat: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
rm -rf "$P".*; mkdir -p "$P.serve"
musl-gcc -static -O2 -o "$P.serve/synclat" "$HERE/workloads/synclat.c" || die build
PACK="${PACKDIR:-$W/build/pack}" DEVKIT=0 DATA_MB=1024 bash "$HERE/mkdisk.sh" "$P.img" nvme datafs > "$P.mk" 2>&1 || die mkdisk
read -r SRVPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"; trap 'kill $SRVPID 2>/dev/null' EXIT
cat > "$P.serve/go.sh" <<EOF
#!/busybox sh
B=busybox
\$B wget -q -O /home/user/synclat http://10.0.2.2:$PORT/synclat; \$B chmod 755 /home/user/synclat
{ /home/user/synclat /home/user/lat.bin $MB $ROUNDS; echo "rc=\$?"; } 2>&1 | while IFS= read -r l; do echo "[sl] \$l" > /dev/kmsg; done
echo "[sl] DONE" > /dev/kmsg
EOF
for m in new old; do
    f=""; [ $m = old ] && f="kurono.kls.sync=global"
    DOWN_RX='\[sl\] DONE' bash "$HERE/boot.sh" "$WT" "${P##*/}_$m" "$P.img" 900 "kurono.ken.enforce=0 kurono.klsprof=1 kurono.gui.script=http://10.0.2.2:$PORT/go.sh $f" > "$P.$m.boot" 2>&1
    L=${P}_$m.log; grep -a '\[sl\] syn' "$L" | sed "s/.*\[sl\]/  $m:/" | tr -d '\r'
    grep -aq '\[sl\] rc=0' "$L" && [ "$(panic_count "$L")" = 0 ]; check "$m: ran, the bytes are right, no panic" $?
    # kurono.klsprof=1 names every hold of 20 ms and more: none may be msync (26), sync (162) or syncfs
    held=$(grep -aE '\[klslong\] ms=[0-9]+ nr=(26|162|306) ' "$L" | sed 's/.*ms=\([0-9]*\).*/\1/' | sort -n | tail -1)
    if [ $m = new ]; then [ -z "$held" ] && ! grep -aq 'HARD steal' "$L"; check "new: neither call holds the kernel lock (${held:-0} ms)" $?
    else [ "${held:-0}" -gt 1000 ] || grep -aq 'HARD steal' "$L"; check "old: they do, so the check bites" $?; fi
done
extract_part "$P.img" KURONO-DATA "$P.vol"; e2fsck -fn "$P.vol" > "$P.fsck" 2>&1; check "e2fsck -fn" $?
rm -rf "$P.vol" "$P.serve" "$P.img" "$P.img".*
[ $FAILS = 0 ] && { echo "synclat: PASS all ($WT $TAG)"; exit 0; }; echo "synclat: FAIL $FAILS check(s) ($WT $TAG)"; exit 1

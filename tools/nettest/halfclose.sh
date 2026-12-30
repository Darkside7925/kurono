#!/bin/bash
# halfclose.sh WT [TAG] - the peer sends data and a fin; the guest then writes, and reads the data
# afterwards. linux allows both, a broken pipe here is a failure.
set -u
N=$(cd "$(dirname "$0")" && pwd); D=$N/../datafs   # lib.sh sets HERE itself
. "$D/lib.sh"
WT=${1:?usage: halfclose.sh WT [TAG]}; TAG=${2:-halfclose}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "halfclose: PASS $1"; else echo "halfclose: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
rm -rf "$P".*; mkdir -p "$P.serve"
PACK="$W/build/pack" DEVKIT=0 DATA_MB=200 KFS=0 bash "$D/mkdisk.sh" "$P.img" nvme datafs > "$P.mk" 2>&1 || die "mkdisk, see $P.mk"
python3 "$N/halfclose.py" "$P.port" "$P.got" & HP=$!
read -r SPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"; trap 'kill $SPID $HP 2>/dev/null' EXIT
for _ in $(seq 50); do [ -s "$P.port" ] && break; sleep .1; done
cat > "$P.serve/hc.sh" <<X
#!/busybox sh
cat > /tmp/hc.bash <<'Y'
exec 3<>/dev/tcp/10.0.2.2/$(cat "$P.port") || { echo "[hc] no connection" > /dev/kmsg; exit; }
sleep 2
if echo after >&3; then echo "[hc] WROTE" > /dev/kmsg; else echo "[hc] write failed" > /dev/kmsg; fi
read -r l <&3; echo "[hc] READ=\$l" > /dev/kmsg
exec 3>&-
Y
/system/bin/bash /tmp/hc.bash; echo "[hc] rc=\$?" > /dev/kmsg
X
STOP_RX='\[hc\] rc=' STOP_GRACE=3 bash "$D/boot.sh" "$WT" "${WT}_${TAG}" "$P.img" 120 "kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/hc.sh" > "$P.boot" 2>&1
L=$P.log; grep -aoE '\[hc\] .*' "$L" | head -6; [ -f "$P.got" ] && sed 's/^/halfclose: the peer got /' "$P.got"
grep -aq '\[hc\] WROTE' "$L"; check "write after the peer's fin" $?
grep -aq '\[hc\] READ=hello' "$L"; check "data sent before the fin is still readable" $?
grep -q "^b'after.n' eof" "$P.got" 2>/dev/null; check "the peer received it, then our fin" $?
[ "$(panic_count "$L")" = 0 ]; check "no panic" $?
kill $HP 2>/dev/null
[ -n "${KEEP:-}" ] || rm -rf "$P.img" "$P".img.* "$P.serve" "$P.port" "$P.mk"
[ $FAILS = 0 ] && echo "halfclose: PASS all ($WT $TAG)" || echo "halfclose: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]

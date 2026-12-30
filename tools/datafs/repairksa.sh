#!/bin/bash
# repairksa.sh WT [TAG] - the data-volume repair prompt: Enter alone denies, Tab then Enter
# approves, a click on Deny and on Approve works, and another KSA prompt still answers Enter with
# Approve.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: repairksa.sh WT [TAG]}; TAG=${2:-repairksa}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "repairksa: PASS $1"; else echo "repairksa: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need sgdisk truncate dd debugfs python3
rm -rf "$P".*; mkdir -p "$P"
PACK="$W/build/pack" DEVKIT=0 DATA_MB=200 KFS=0 bash "$HERE/mkdisk.sh" "$P.base" nvme datafs > "$P.mk" 2>&1 || die "mkdisk, see $P.mk"
# damage the journal superblock: the volume mounts read-only and the repair prompt appears
cp --sparse=always "$P.base" "$P.bad"
extract_part "$P.bad" KURONO-DATA "$P.vol"
J=$(debugfs -R 'blocks <8>' "$P.vol" 2>/dev/null | awk '{ print $1 }')
read -r a b <<< "$(part_extent "$P.bad" KURONO-DATA)"
[ -n "$J" ] && dd if=/dev/urandom of="$P.bad" bs=512 seek=$((a + J * 8)) count=8 conv=notrunc status=none
needkey() { python3 - "$1" "$2" <<'PY'
import socket, sys, time
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.settimeout(3)
try: s.recv(4096)
except Exception: pass
for k in sys.argv[2:]:
    s.send(("sendkey " + k + "\n").encode()); time.sleep(0.5)
PY
}
click() { python3 - "$1" "$2" "$3" <<'PY'
import socket, json, sys, time
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.settimeout(3); f = s.makefile('rw'); f.readline()
def cmd(c, a=None):
    f.write(json.dumps({"execute": c, **({"arguments": a} if a else {})}) + "\n"); f.flush()
    while True:
        l = json.loads(f.readline())
        if 'return' in l or 'error' in l: return l
cmd('qmp_capabilities')
W, H, x, y = 1280, 800, int(sys.argv[2]), int(sys.argv[3])
ax = x * 32767 // (W - 1); ay = y * 32767 // (H - 1)
cmd('input-send-event', {"events": [{"type":"abs","data":{"axis":"x","value":ax}},{"type":"abs","data":{"axis":"y","value":ay}}]})
time.sleep(0.3)
try:
    cmd('input-send-event', {"events": [{"type":"btn","data":{"down":True,"button":"left"}}]}); time.sleep(0.12)
    cmd('input-send-event', {"events": [{"type":"btn","data":{"down":False,"button":"left"}}]})
except (BrokenPipeError, ConnectionResetError):
    pass
PY
}
prompt_wait() {   # LOG TAGNAME
    local l=$1 tag=$2 i
    for i in $(seq 1 600); do [ -f "$l" ] && grep -aq 'KSA: prompt up' "$l" 2>/dev/null && return 0; sleep 0.5; done; return 1; }
repair_case() {   # NAME ACTION EXPECT
    local name=$1 act=$2 exp=$3 img=$P.$1.img qp=""
    cp --sparse=always "$P.bad" "$img"
    if [ "$act" = clickdeny ] || [ "$act" = clickapprove ]; then qp=1; fi
    local tag="${WT}_${TAG}_$name" log="$R/${WT}_${TAG}_$name.log"
    if [ "$name" = tabapprove ] || [ "$name" = clickapprove ]; then
        STOP_RX='\[kslot\] restarting into Recovery' STOP_GRACE=3 QMP=$qp bash "$HERE/boot.sh" "$WT" "$tag" "$img" 120 "kurono.datafs.fakereal=1 kurono.boot.nodecide=1 kurono.apthreads=1 kurono.ken.enforce=0 kurono.gui.run=settings" > "$P.$name.boot" 2>&1 &
    else
        STOP_RX='\[power\] repair put off' STOP_GRACE=3 QMP=$qp bash "$HERE/boot.sh" "$WT" "$tag" "$img" 120 "kurono.datafs.fakereal=1 kurono.boot.nodecide=1 kurono.apthreads=1 kurono.ken.enforce=0 kurono.gui.run=settings" > "$P.$name.boot" 2>&1 &
    fi
    local bp=$!
    prompt_wait "$log" "$name" || { check "$name: prompt appeared" 1; kill $bp 2>/dev/null; return; }
    sleep 2
    case "$act" in
        enterdeny) needkey "$R/$tag.mon" ret ;;
        tabapprove) needkey "$R/$tag.mon" tab; needkey "$R/$tag.mon" ret ;;
        clickdeny) click "$R/$tag.mon.qmp" 486 501 ;;
        clickapprove) click "$R/$tag.mon.qmp" 794 501 ;;
    esac
    wait $bp 2>/dev/null
    grep -aq "$exp" "$log"; local r=$?
    check "$name: $exp" $r
    [ "$(panic_count "$log")" = 0 ]; check "$name: no panic" $?
    rm -f "$img"
}
repair_case enterdeny enterdeny '\[power\] repair put off'
repair_case tabapprove tabapprove '\[kslot\] restarting into Recovery'
repair_case clickdeny clickdeny '\[power\] repair put off'
repair_case clickapprove clickapprove '\[kslot\] restarting into Recovery'
# another prompt (the KSA demo) still answers Enter with Approve
cp --sparse=always "$P.base" "$P.img"
tag="${WT}_${TAG}_other"; log="$R/${WT}_${TAG}_other.log"
STOP_RX='KSA-PROMPT-DEMO: prompt' STOP_GRACE=3 bash "$HERE/boot.sh" "$WT" "$tag" "$P.img" 120 "kurono.datafs.fakereal=1 kurono.boot.nodecide=1 kurono.apthreads=1 kurono.ken.enforce=0 kurono.gui.run=settings kurono.ksa.prompt=nocred" > "$P.other.boot" 2>&1 &
bp=$!
for i in $(seq 1 600); do [ -f "$log" ] && grep -aq 'KSA: prompt up' "$log" 2>/dev/null && break; sleep 0.5; done
sleep 2; needkey "$R/$tag.mon" ret; wait $bp 2>/dev/null
grep -aq 'KSA-PROMPT-DEMO: prompt ran, verdict=APPROVE' "$log"; check "another admin prompt: Enter still approves" $?
[ -n "${KEEP:-}" ] || rm -rf "$P.base" "$P.bad" "$P.img" "$P.vol" "$P".*
[ $FAILS = 0 ] && echo "repairksa: PASS all ($WT $TAG)" || echo "repairksa: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]

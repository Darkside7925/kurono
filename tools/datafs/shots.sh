#!/bin/bash
# shots.sh WT [TAG] - setup layout/confirm screenshots at 1280x800 and 2560x1600 for a fresh
# install and an old KURONO.KFS install being split by a reinstall.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: shots.sh WT [TAG]}; TAG=${2:-shots}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "shots: PASS $1"; else echo "shots: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need sgdisk truncate mcopy mmd python3
rm -rf "$P".*; mkdir -p "$P"
# empty GPT disk for the fresh layout
truncate -s 4G "$P.fresh.img"; l=$(losetup --find --show "$P.fresh.img"); sgdisk -o "$l" > /dev/null; losetup -d "$l"
# old KURONO.KFS install for the split reinstall pages
PACK="$W/build/pack" DEVKIT=0 PARTSZ_MB=2048 bash "$HERE/mkdisk.sh" "$P.old.img" nvme old > "$P.mk" 2>&1 || die "mkdisk old"
sgdisk -t 1:0700 "$P.old.img" > /dev/null || die "KURONO type 0700"
# setup stick
sz=$(stat -c%s "$W/build/kurono.elf"); kb=$(stat -c%s "$W/build/kurono_base.elf"); wb=0; [ -f "$W/build/boot/WALLS.PAK" ] && wb=$(stat -c%s "$W/build/boot/WALLS.PAK"); mb=$(( (sz + kb + wb) / 1048576 + 32 ))
truncate -s $((mb * 1048576)) "$P.spart"; mkfs.fat -F 32 -n KURONOSET "$P.spart" > /dev/null || die mkfs.fat
export MTOOLS_SKIP_CHECK=1
mmd -i "$P.spart" ::EFI ::EFI/BOOT ::boot
mcopy -i "$P.spart" "$W/build/boot/kurono_setup_file.efi" ::EFI/BOOT/BOOTX64.EFI
mcopy -i "$P.spart" "$W/build/kurono.elf" ::boot/kurono.elf
mcopy -i "$P.spart" "$W/build/kurono_base.elf" ::boot/kurono_base.elf
[ -f "$W/build/boot/WALLS.PAK" ] && mcopy -i "$P.spart" "$W/build/boot/WALLS.PAK" ::boot/WALLS.PAK
python3 "$HERE/../kboot/mkkboot.py" "$P.kb"
mcopy -i "$P.spart" "$P.kb" ::KBOOT.CFG
truncate -s $(( (mb + 2) * 1048576 )) "$P.stick"
sgdisk -o -n 1:2048:+$((mb * 2048)) -t 1:ef00 -c 1:SETUP "$P.stick" > /dev/null
dd if="$P.spart" of="$P.stick" bs=1M seek=1 conv=notrunc status=none
rm -f "$P.spart"
click() {   # QMP W H X Y
    python3 - "$1" "$2" "$3" "$4" "$5" <<'PY'
import socket, json, sys, time
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.settimeout(3); f = s.makefile('rw'); f.readline()
def cmd(c, a=None):
    f.write(json.dumps({"execute": c, **({"arguments": a} if a else {})}) + "\n"); f.flush()
    while True:
        l = json.loads(f.readline())
        if 'return' in l or 'error' in l: return l
cmd('qmp_capabilities')
W, H, x, y = int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5])
ax = x * 32767 // (W - 1); ay = y * 32767 // (H - 1)
cmd('input-send-event', {"events": [{"type":"abs","data":{"axis":"x","value":ax}},{"type":"abs","data":{"axis":"y","value":ay}}]})
time.sleep(0.3)
cmd('input-send-event', {"events": [{"type":"btn","data":{"down":True,"button":"left"}}]}); time.sleep(0.12)
cmd('input-send-event', {"events": [{"type":"btn","data":{"down":False,"button":"left"}}]})
PY
}
hmp() {
    python3 - "$1" "$2" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.settimeout(3)
try: s.recv(4096)
except Exception: pass
s.sendall((sys.argv[2] + "\n").encode())
PY
}
shot_reinstall_layout() {   # NAME BASE W H
    local name=$1 base=$2 vx=$3 vy=$4 img=$P.$1.img
    cp --sparse=always "$base" "$img"
    printf '%s\n' "kurono.datafs.fakereal=1 kurono.boot.nodecide=1 kurono.apthreads=1 kurono.installer=1 kurono.installer.auto=1 kurono.setup.linux=none kurono.setup.download=0 kurono.setup.hold=layout kurono.setup.reinstall=1" > "$P.kf"
    mcopy -o -i "$P.stick@@1048576" "$P.kf" ::KFLAGS.TXT
    mcopy -o -i "$P.stick@@1048576" "$P.kb" ::KBOOT.CFG
    local tag="${WT}_${TAG}_$name" log="$R/${WT}_${TAG}_$name.log" out="$R/${WT}_${TAG}_$name.png"
    VGA_X=$vx VGA_Y=$vy STOP_RX='\[setup\] page layout' STOP_GRACE=30 QMP=1 EFI=1 STICK="$P.stick" \
        bash "$HERE/boot.sh" "$WT" "$tag" "$img" 120 "" > "$P.$name.boot" 2>&1 &
    local bp=$!
    local i c=0
    for i in $(seq 1 600); do [ -f "$log" ] && grep -aq '\[installer\] KURONO partition holds a working install' "$log" 2>/dev/null && break; sleep 0.5; done
    c=$(grep -ac '\[installer\] KURONO partition holds a working install' "$log" 2>/dev/null || echo 0)
    sleep 1
    if [ "$vx" = 2560 ]; then click "$R/$tag.mon.qmp" "$vx" "$vy" 758 1011; else click "$R/$tag.mon.qmp" "$vx" "$vy" 403 514; fi
    for i in $(seq 1 100); do
        local n; n=$(grep -ac '\[installer\] KURONO partition holds a working install' "$log" 2>/dev/null || echo 0)
        [ "$n" -gt "$c" ] && break
        sleep 0.2
    done
    sleep 3
    python3 "$HERE/snap.py" "$R/$tag.mon" "$out" >/dev/null 2>&1 || true
    hmp "$R/$tag.mon" quit || true
    wait "$bp" 2>/dev/null
    [ -f "$out" ]; check "$name: screenshot taken" $?
    python3 - "$out" "$vx" "$vy" <<'PY'
import struct, sys
p, x, y = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
d = open(p, 'rb').read(24)
w, h = struct.unpack('>II', d[16:24])
sys.exit(0 if (w, h) == (x, y) else 1)
PY
    check "$name: ${vx}x${vy}" $?
    grep -aq '\[setup\] page layout' "$log" && [ "$(panic_count "$log")" = 0 ]; check "$name: setup page and no panic" $?
    rm -f "$img"
}

shot() {   # NAME BASE W H FLAGS STOP DELAY
    local name=$1 base=$2 vx=$3 vy=$4 flags=$5 stop=$6 delay=$7 img=$P.$1.img
    cp --sparse=always "$base" "$img"
    printf '%s\n' "kurono.datafs.fakereal=1 kurono.boot.nodecide=1 kurono.apthreads=1 kurono.installer=1 kurono.installer.auto=1 kurono.setup.linux=none kurono.setup.download=0 $flags" > "$P.kf"
    mcopy -o -i "$P.stick@@1048576" "$P.kf" ::KFLAGS.TXT
    mcopy -o -i "$P.stick@@1048576" "$P.kb" ::KBOOT.CFG
    VGA_X=$vx VGA_Y=$vy STOP_RX="$stop" STOP_GRACE=$((delay + 4)) SNAP_AT_RX="$stop" SNAP_DELAY=$delay \
        SNAP_OUT="$R/${WT}_${TAG}_$name.png" EFI=1 STICK="$P.stick" bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_$name" "$img" 120 "" > "$P.$name.boot" 2>&1
    [ -f "$R/${WT}_${TAG}_$name.png" ]; check "$name: screenshot taken" $?
    python3 - "$R/${WT}_${TAG}_$name.png" "$vx" "$vy" <<'PY'
import struct, sys
p, x, y = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
d = open(p, 'rb').read(24)
w, h = struct.unpack('>II', d[16:24])
sys.exit(0 if (w, h) == (x, y) else 1)
PY
    check "$name: ${vx}x${vy}" $?
    grep -aq '\[setup\] page' "${P}_$name.log" && [ "$(panic_count "${P}_$name.log")" = 0 ]; check "$name: setup page and no panic" $?
    rm -f "$img"
}
for res in "1280 800" "2560 1600"; do
    set -- $res; vx=$1; vy=$2
    [ -n "${ONLY:-}" ] && [ "$ONLY" != fresh_layout ] || shot "fresh_layout_${vx}" "$P.fresh.img" $vx $vy "kurono.setup.hold=layout" '\[setup\] page layout' 7
    [ -n "${ONLY:-}" ] && [ "$ONLY" != split_layout ] || shot_reinstall_layout "split_layout_${vx}" "$P.old.img" $vx $vy
    [ -n "${ONLY:-}" ] && [ "$ONLY" != split_confirm ] || shot "split_confirm_${vx}" "$P.old.img" $vx $vy "kurono.setup.hold=confirm kurono.setup.reinstall=1" '\[setup\] page confirm' 6
done
[ -n "${KEEP:-}" ] || rm -rf "$P.fresh.img" "$P.old.img" "$P.fresh.img.*" "$P.old.img.*" "$P".img "$P".img.* "$P".*
[ $FAILS = 0 ] && echo "shots: PASS all ($WT $TAG)" || echo "shots: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]

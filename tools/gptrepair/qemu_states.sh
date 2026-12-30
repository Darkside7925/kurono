#!/bin/bash
# qemu_states.sh [STATE...] - installed-system home saves + foreign refusal per table state
# states: healthy backup displaced copies primary
set -u
MYHERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$MYHERE/../.." && pwd)
. "$ROOT/tools/datafs/lib.sh"
W=${W:-$ROOT}
R=$HOME/kw/runs
RUND=gp_states_$$
BASE=$R/$RUND.base.img
SERVE=$R/$RUND.serve
STATES=${*:-healthy backup displaced copies primary both}
FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "qemu_states: PASS $1"; else echo "qemu_states: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need qemu-system-x86_64 python3
rm -f "$BASE"; rm -rf "$SERVE"; mkdir -p "$SERVE"
W=$W bash "$MYHERE/mkinstalled.sh" "$BASE" "$RUND.mk" >/dev/null || { echo "qemu_states: install base failed"; exit 1; }
STAMP="gpstate-$$"
cat > "$SERVE/write.sh" <<EOS
#!/busybox sh
B=busybox; \$B mkdir -p /home/user; printf '%s\n' '$STAMP' > /home/user/gp_state.txt; \$B sync; echo "[gpstate] WROTE $STAMP" > /dev/kmsg; echo "[gpstate] WROTE $STAMP"
EOS
cat > "$SERVE/read.sh" <<EOS
#!/busybox sh
B=busybox; v=\$(\$B cat /home/user/gp_state.txt 2>/dev/null); [ "\$v" = "$STAMP" ] && ok=1 || ok=0; echo "[gpstate] READ \$v ok=\$ok" > /dev/kmsg; echo "[gpstate] READ \$v ok=\$ok"
EOS
read -r SRVPID PORT <<< "$(serve_start "$SERVE" "$R/$RUND.port")"
trap 'kill $SRVPID 2>/dev/null' EXIT
for STATE in $STATES; do
    TAG="${RUND}_${STATE}"
    DISK=$R/$TAG.img
    LOG=$R/$TAG.log
    cp --sparse=always "$BASE" "$DISK"
    case "$STATE" in
    healthy) ;;
    backup) python3 - "$DISK" <<'PYD'
import os, sys
p=sys.argv[1]; n=os.path.getsize(p)
with open(p,'r+b') as f: f.seek(n-512); f.write(b'\0'*512)
PYD
        ;;
    displaced) python3 - "$DISK" <<'PYD'
import os, sys
p=sys.argv[1]; n=os.path.getsize(p); os.truncate(p, n + 64*512)
PYD
        ;;
    copies) python3 - "$DISK" <<'PYD'
import struct, sys, zlib
p=sys.argv[1]
with open(p,'r+b') as f:
    f.seek(512); hdr=f.read(92)
    alt=struct.unpack_from('<Q', hdr, 32)[0]
    nent,esz=struct.unpack_from('<II', hdr, 80)
    f.seek(alt*512); bh=bytearray(f.read(512))
    bent=struct.unpack_from('<Q', bh, 72)[0]
    f.seek(bent*512); ents=bytearray(f.read(nent*esz))
    for i in range(nent):
        off=i*esz
        if any(ents[off:off+16]): ents[off+56] ^= 0x01; break
    f.seek(bent*512); f.write(bytes(ents))
    struct.pack_into('<I', bh, 88, zlib.crc32(ents) & 0xffffffff)
    hsize=struct.unpack_from('<I', bh, 12)[0]
    struct.pack_into('<I', bh, 16, 0)
    struct.pack_into('<I', bh, 16, zlib.crc32(bytes(bh[:hsize])) & 0xffffffff)
    f.seek(alt*512); f.write(bytes(bh))
PYD
        ;;
    primary) python3 - "$DISK" <<'PYD'
import sys
p=sys.argv[1]
with open(p,'r+b') as f:
    f.seek(512+16); b=f.read(1); f.seek(512+16); f.write(bytes([b[0]^0x55]))   # header crc byte only
PYD
        ;;
    both) python3 - "$DISK" <<'PYD'
import os, sys
p=sys.argv[1]; n=os.path.getsize(p)
with open(p,'r+b') as f:
    for off in (512+16, n-512+16):
        f.seek(off); b=f.read(1); f.seek(off); f.write(bytes([b[0]^0x55]))
PYD
        ;;
    *) echo "qemu_states: unknown state $STATE"; FAILS=$((FAILS+1)); continue ;;
    esac
    T0=$(python3 "$MYHERE/tabhash.py" "$DISK")
    python3 "$ROOT/tools/qemu-test/realhw/hashparts.py" "$DISK" > "$R/$TAG.hb"
    if [ "$STATE" = both ]; then
        echo "== both: fail closed boot"
        STOP_RX='\[foreigntest\] (PASS|FAIL)' STOP_GRACE=2 \
            bash "$ROOT/tools/datafs/boot.sh" "$W" "$TAG" "$DISK" 120 "kurono.foreigntest=1" > "$R/$TAG.boot1" 2>&1
        grep -aq '\[diskguard\] nvme: partition table not readable, the disk is read-only' "$LOG"
        check "both: table failed closed (disk read-only)" $?
        grep -aq '\[foreigntest\] PASS 1/1 refused' "$LOG"; check "both: foreign write refused" $?
        [ "$(panic_count "$LOG")" = 0 ]; check "both: no panic" $?
        T1=$(python3 "$MYHERE/tabhash.py" "$DISK")
        [ "$T0" = "$T1" ]; check "both: table bytes unchanged" $?
        continue
    fi
    echo "== $STATE: boot write + foreigntest"
    STOP_RX='\[foreigntest\] (PASS|FAIL)' STOP_GRACE=2 SNAP_AT_RX='\[gpstate\] WROTE' SNAP_DELAY=1 SNAP_OUT="$R/$TAG.notify.png" \
        bash "$ROOT/tools/datafs/boot.sh" "$W" "$TAG" "$DISK" 120 \
        "kurono.foreigntest=1 kurono.gui.script=http://10.0.2.2:$PORT/write.sh" > "$R/$TAG.boot1" 2>&1
    grep -aq "\[gpstate\] WROTE $STAMP" "$LOG"; check "$STATE: home file written" $?
    grep -aq '\[foreigntest\] PASS' "$LOG"; check "$STATE: foreign write refused (foreigntest PASS)" $?
    grep -aq '\[foreigntest\] FAIL' "$LOG" && { echo "qemu_states: FAIL foreigntest said FAIL"; FAILS=$((FAILS+1)); }
    [ "$(panic_count "$LOG")" = 0 ]; check "$STATE: no panic (write boot)" $?
    T1=$(python3 "$MYHERE/tabhash.py" "$DISK")
    [ "$T0" = "$T1" ]; check "$STATE: table bytes unchanged by normal boot" $?
    python3 "$ROOT/tools/qemu-test/realhw/hashparts.py" "$DISK" > "$R/$TAG.ha"
    ok=0
    for n in 1 2 3 4 6 7 8 9; do
        a=$(grep "^p$n " "$R/$TAG.hb"); b=$(grep "^p$n " "$R/$TAG.ha")
        if [ -n "$a" ] && [ "$a" = "$b" ]; then
            h=${a##*sha256=}; h=${h%% *}
            echo "qemu_states: $STATE sha256 p$n same $h"
        else echo "qemu_states: $STATE p$n CHANGED"; ok=1; fi
    done
    check "$STATE: foreign partitions sha256 same" $ok
    case "$STATE" in
    backup|copies|primary)
        grep -aq "\[gptrepair\] nvme: the partition table's spare copy is damaged. Recovery > Disks can repair it." "$LOG"
        check "$STATE: spare copy notification line once" $?
        [ "$(grep -ac "the partition table's spare copy is damaged" "$LOG")" = 1 ]
        check "$STATE: one notification serial line per boot" $?
        ;;
    esac
    echo "== $STATE: reboot read"
    cp "$R/$TAG.log" "$R/$TAG.boot1.log" 2>/dev/null || true
    STOP_RX='\[gpstate\] READ' STOP_GRACE=2 \
        bash "$ROOT/tools/datafs/boot.sh" "$W" "$TAG" "$DISK" 120 \
        "kurono.gui.script=http://10.0.2.2:$PORT/read.sh" > "$R/$TAG.boot2" 2>&1
    grep -aq "\[gpstate\] READ $STAMP ok=1" "$LOG"; check "$STATE: home file survives reboot" $?
    [ "$(panic_count "$LOG")" = 0 ]; check "$STATE: no panic (read boot)" $?
    T2=$(python3 "$MYHERE/tabhash.py" "$DISK")
    [ "$T0" = "$T2" ]; check "$STATE: table bytes unchanged by reboot" $?
done
rm -f "$BASE"
if [ "$FAILS" -eq 0 ]; then echo "qemu_states: PASS ($STATES)"; exit 0; else echo "qemu_states: FAIL $FAILS"; exit 1; fi

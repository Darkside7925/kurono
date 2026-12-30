#!/bin/bash
set -u
MYHERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$MYHERE/../.." && pwd)
. "$ROOT/tools/datafs/lib.sh"
CASE=${1:?usage: qemu_case.sh CASE [RES] [OUTDIR]}
RES=${2:-1280x800}
OUTDIR=${3:-${SHOTS:-/tmp/kurono/gptfix/shots}}
W=${W:-$ROOT}
R=$HOME/kw/runs
TAG="gp_${CASE}_${RES//x/_}"
DISKNAME=nvme0n1
case "$CASE" in *sata*) DISKNAME=sda ;; esac
BASE=$R/$TAG.base.img
DISK=$R/$TAG.img
STICK=$R/$TAG.stick.img
LOG=$R/$TAG.log
MON=$R/$TAG.mon
QMP=$R/$TAG.qmp
mkdir -p "$OUTDIR"
FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "qemu_case: PASS $1"; else echo "qemu_case: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
wait_log() { # PATTERN SECS
    local i n=$(( $2 * 2 ))
    for i in $(seq 1 "$n"); do grep -aqE "$1" "$LOG" 2>/dev/null && return 0; sleep 0.5; done
    return 1
}
drive() { python3 "$MYHERE/drive.py" "$@"; }
snap() { drive snap "$MON" "$OUTDIR/$1"; }
sq() { drive quit "$QMP" >/dev/null 2>&1 || true; }
check_part_hashes() {
    python3 "$ROOT/tools/qemu-test/realhw/hashparts.py" "$DISK" > "$R/$TAG.ha"
    local ok=0 line n h a
    while read -r line; do
        case "$line" in p[0-9]*)
            n=${line%% *}
            h=${line##*sha256=}; h=${h%% *}
            a=$(grep "^$n " "$R/$TAG.ha")
            if [ "$line" = "$a" ]; then echo "qemu_case: sha256 $n same $h"; else echo "qemu_case: FAIL sha256 $n before '$line' after '$a'"; ok=1; fi
        ;; esac
    done < "$R/$TAG.hb"
    while read -r line; do
        case "$line" in p[0-9]*)
            n=${line%% *}
            grep -q "^$n " "$R/$TAG.hb" || echo "qemu_case: sha256 $n new after: $line"
        ;; esac
    done < "$R/$TAG.ha"
    return $ok
}

need sgdisk mkfs.vfat mkntfs mkfs.ext4 mkswap mcopy mmd losetup python3 qemu-system-x86_64 grub-mkrescue
rm -f "$BASE" "$DISK" "$LOG" "$MON" "$QMP"
bash "$MYHERE/mkowner.sh" "$BASE" >/dev/null || { echo "qemu_case: mkowner failed"; exit 1; }
[ -r "$W/build/kurono_base.elf" ] || { echo "qemu_case: no kernel in $W/build"; exit 1; }
cp --sparse=always "$BASE" "$DISK"
python3 "$ROOT/tools/qemu-test/realhw/hashparts.py" "$BASE" > "$R/$TAG.hb"
BASE_HASH=$(python3 "$MYHERE/hashimg.py" "$BASE")
case "$CASE" in
    *_both) python3 - "$DISK" <<'PYD'
import os, sys
p=sys.argv[1]; n=os.path.getsize(p)
with open(p,'r+b') as f:
    for off in (512 + 16, n - 512 + 16):
        f.seek(off); b = f.read(1); f.seek(off); f.write(bytes([b[0] ^ 0x55]))
PYD
    ;;
    *_copies*) python3 - "$DISK" <<'PYD'
import struct, sys, zlib
p=sys.argv[1]
with open(p,'r+b') as f:
    f.seek(512); hdr=f.read(92)
    ent_lba, nent, esz = struct.unpack_from('<QII', hdr, 72)
    alt = struct.unpack_from('<Q', hdr, 32)[0]
    f.seek(alt*512); bh=bytearray(f.read(512))
    bent = struct.unpack_from('<Q', bh, 72)[0]
    f.seek(bent*512); ents=bytearray(f.read(nent*esz))
    for i in range(nent):
        off=i*esz
        if any(ents[off:off+16]):
            ents[off+56] ^= 0x01   # change only the name
            break
    f.seek(bent*512); f.write(ents)
    ecrc = zlib.crc32(ents) & 0xffffffff
    struct.pack_into('<I', bh, 88, ecrc)
    hsize = struct.unpack_from('<I', bh, 12)[0]
    struct.pack_into('<I', bh, 16, 0)
    hcrc = zlib.crc32(bytes(bh[:hsize])) & 0xffffffff
    struct.pack_into('<I', bh, 16, hcrc)
    f.seek(alt*512); f.write(bytes(bh))
PYD
    ;;
    *_displaced*) python3 - "$DISK" <<'PYD'
import os, sys
p=sys.argv[1]; n=os.path.getsize(p)
os.truncate(p, n + 64 * 512)   # a grown disk: the backup stays at the old end
PYD
    ;;
    *primary|*diskguard*) python3 - "$DISK" 512 <<'PYD'
import sys
p=sys.argv[1]; off=int(sys.argv[2])
with open(p,'r+b') as f: f.seek(off); f.write(b'\0'*512)
PYD
    ;;
    *backup) python3 - "$DISK" <<'PYD'
import os, sys
p=sys.argv[1]; n=os.path.getsize(p)
with open(p,'r+b') as f: f.seek(n-512); f.write(b'\0'*512)
PYD
    ;;
esac
BEFORE_HASH=$(python3 "$MYHERE/hashimg.py" "$DISK")

case "$CASE" in
setup_*)
    FLAGS="kurono.boot.nodecide=1 kurono.apthreads=1 kurono.installer=1 kurono.setup.linux=none kurono.setup.download=0 kurono.setup.firstboot=0 kurono.res=$RES"
    DISKBUS=nvme
    case "$CASE" in *sata*) DISKBUS=sata ;; esac
    case "$CASE" in *diskguard*) FLAGS="$FLAGS kurono.diskguard=1" ;; esac
    W=$W bash "$MYHERE/mkstick.sh" "$STICK" "$FLAGS" >/dev/null || { echo "qemu_case: mkstick failed"; exit 1; }
    QX="-qmp unix:$QMP,server,nowait" EFI=1 STICK="$STICK" BUS=$DISKBUS MEM=2G SMP=4 \
        setsid bash "$ROOT/tools/datafs/boot.sh" "$W" "$TAG" "$DISK" 180 "" > "$R/$TAG.boot" 2>&1 < /dev/null &
    BOOTPID=$!
    wait_log '\[setup\] page welcome' 600 || { echo "qemu_case: setup did not reach welcome"; kill "$BOOTPID" 2>/dev/null; exit 1; }
    sleep 2
    if [ "$RES" = 1280x800 ]; then W1=1280; H1=800; X_REPAIR="182 503"; X_TICK="140 490"; X_RBTN="395 545"; X_CONT1="216 449"
    else W1=2560; H1=1600; X_REPAIR="355 987"; X_TICK="269 970"; X_RBTN="742 1064"; X_CONT1="420 884"; fi
    # the welcome page focuses Install Kurono; retry until the glass has come in
    for i in $(seq 1 12); do
        grep -aq '\[setup\] page disks' "$LOG" && break
        drive key "$QMP" ret >/dev/null 2>&1 || true
        sleep 1
    done
    wait_log '\[setup\] page disks' 30 || { echo "qemu_case: no disks page"; sq; exit 1; }
    if [ "$CASE" = setup_both ] || [ "$CASE" = setup_displaced ]; then
        if [ "$CASE" = setup_both ]; then RXPAT="\\[gptrepair\\] inspect ${DISKNAME}: both damaged"; RXTXT='both damaged'
        else RXPAT="\\[gptrepair\\] inspect ${DISKNAME}: backup damaged"; RXTXT='displaced backup'; fi
        wait_log "$RXPAT" 20 || echo "qemu_case: note: expected inspect not seen ($RXTXT)"
        sleep 1
        snap "${CASE}_${RES}_both.png"
        sleep 1
        # try the repair click position: there is no Repair button, nothing may happen
        drive click "$QMP" "$W1" "$H1" $X_REPAIR
        sleep 2
        grep -aq '\[setup\] page gptrepair' "$LOG" && { echo "qemu_case: FAIL repair page opened for $RXTXT"; FAILS=$((FAILS+1)); }
        grep -aq '\[gptrepair\] repaired' "$LOG" && { echo "qemu_case: FAIL repaired $RXTXT"; FAILS=$((FAILS+1)); }
        snap "${CASE}_${RES}_refused.png"
        sq
        wait "$BOOTPID" 2>/dev/null
        AFTER_HASH=$(python3 "$MYHERE/hashimg.py" "$DISK")
        [ "$AFTER_HASH" = "$BEFORE_HASH" ]; check "$RXTXT: whole image unchanged" $?
        check_part_hashes; check "$RXTXT: every partition sha256 same" $?
        grep -aq "$RXPAT" "$LOG"; check "$RXTXT reported" $?
        [ "$(panic_count "$LOG")" = 0 ]; check "no panic" $?
    elif [ "$CASE" = setup_diskguard ]; then
        wait_log "\\[gptrepair\\] inspect ${DISKNAME}: primary damaged" 20 || { echo "qemu_case: no damaged inspect"; sq; exit 1; }
        sleep 1
        drive click "$QMP" "$W1" "$H1" $X_REPAIR
        wait_log '\[setup\] page gptrepair' 20 || { echo "qemu_case: repair page not opened"; sq; exit 1; }
        sleep 1
        drive click "$QMP" "$W1" "$H1" $X_TICK
        sleep 1
        drive click "$QMP" "$W1" "$H1" $X_RBTN
        wait_log "\\[gptrepair\\] refused ${DISKNAME}" 20 || { echo "qemu_case: guard refusal not logged"; sq; exit 1; }
        sleep 1
        snap "${CASE}_${RES}_refused.png"
        grep -aq 'turn off the disk write guard first' "$LOG"; check "disk guard refusal message" $?
        grep -aq '\[gptrepair\] repaired' "$LOG" && { echo "qemu_case: FAIL repaired with guard on"; FAILS=$((FAILS+1)); }
        sq
        wait "$BOOTPID" 2>/dev/null
        AFTER_HASH=$(python3 "$MYHERE/hashimg.py" "$DISK")
        [ "$AFTER_HASH" = "$BEFORE_HASH" ]; check "disk guard refusal: whole image unchanged" $?
        [ "$(panic_count "$LOG")" = 0 ]; check "no panic" $?
    else
        wait_log "\\[gptrepair\\] inspect ${DISKNAME}: (primary|backup) damaged|copies differ" 20 || { echo "qemu_case: no damaged inspect"; sq; exit 1; }
        sleep 1
        snap "${CASE}_${RES}_damaged.png"
        drive click "$QMP" "$W1" "$H1" $X_REPAIR
        wait_log '\[setup\] page gptrepair' 20 || { echo "qemu_case: repair page not opened"; sq; exit 1; }
        sleep 2
        snap "${CASE}_${RES}_repair.png"
        drive click "$QMP" "$W1" "$H1" $X_TICK
        sleep 1
        drive click "$QMP" "$W1" "$H1" $X_RBTN
        wait_log "\\[gptrepair\\] repaired ${DISKNAME}" 20 || { echo "qemu_case: repair did not run"; sq; exit 1; }
        sleep 1
        snap "${CASE}_${RES}_result.png"
        drive click "$QMP" "$W1" "$H1" $X_CONT1
        wait_log '\[setup\] page disks' 20 || { echo "qemu_case: back to disks failed"; sq; exit 1; }
        wait_log "\\[gptrepair\\] inspect ${DISKNAME}: healthy" 15 || echo "qemu_case: note: healthy inspect not seen after repair"
        sleep 1
        snap "${CASE}_${RES}_after.png"
        # focus starts on the disk row: tab to the stick row, Back and Continue
        drive key "$QMP" tab tab tab ret
        wait_log '\[setup\] page layout' 20 || { echo "qemu_case: layout not reached"; sq; exit 1; }
        sleep 2
        drive key "$QMP" ret
        wait_log '\[setup\] page confirm' 20 || { echo "qemu_case: confirm not reached"; sq; exit 1; }
        sleep 2
        # the confirm page focuses Keep the existing partitions: tick it, then Install
        drive key "$QMP" spc tab tab ret
        wait_log '\[setup\] page done' 60 || { echo "qemu_case: install did not finish"; sq; exit 1; }
        sleep 1
        snap "${CASE}_${RES}_done.png"
        sq
        wait "$BOOTPID" 2>/dev/null
        sgdisk --verify "$DISK" > "$R/$TAG.verify" 2>&1
        grep -q 'No problems found' "$R/$TAG.verify"; check "sgdisk verify clean" $?
        check_part_hashes; check "every partition sha256 same before and after" $?
        grep -aq "\\[gptrepair\\] repaired ${DISKNAME}" "$LOG"; check "repair ran" $?
        grep -aq "\\[gptrepair\\] inspect ${DISKNAME}: healthy" "$LOG"; check "table healthy after repair" $?
        grep -aq '\[installer\] job done' "$LOG"; check "install finished" $?
        [ "$(panic_count "$LOG")" = 0 ]; check "no panic" $?
    fi
    ;;
recovery_*|recovery_both)
    [ -r "$W/build/boot/kurono_efi_file.efi" ] || { echo "qemu_case: missing build/boot/kurono_efi_file.efi"; exit 1; }
    FLAGS="kurono.boot.nodecide=1 kurono.apthreads=1 kurono.mode=recovery kurono.recovery.page=disks kurono.res=$RES"
    case "$CASE" in *off*) FLAGS="$FLAGS kurono.gptrepair=0" ;; esac
    EFI_LOADER="$W/build/boot/kurono_efi_file.efi" W=$W bash "$MYHERE/mkstick.sh" "$STICK" "$FLAGS" >/dev/null || { echo "qemu_case: mkstick failed"; exit 1; }
    QX="-qmp unix:$QMP,server,nowait -global VGA.xres=${RES%x*} -global VGA.yres=${RES#*x}" EFI=1 STICK="$STICK" MEM=2G SMP=4 \
        setsid bash "$ROOT/tools/datafs/boot.sh" "$W" "$TAG" "$DISK" 180 "" > "$R/$TAG.boot" 2>&1 < /dev/null &
    BOOTPID=$!
    wait_log '\[recovery\] home screen reached' 300 || { echo "qemu_case: recovery did not reach home"; kill "$BOOTPID" 2>/dev/null; exit 1; }
    sleep 1
    snap "${CASE}_${RES}_disks.png"
    if [ "$CASE" = recovery_off ]; then
        grep -aq '\[gptrepair\] turned off by kurono.gptrepair=0' "$LOG"; check "recovery gptrepair=0 logged" $?
        drive key "$QMP" down ret
        sleep 2
        grep -aq '\[gptrepair\] inspect' "$LOG" && { echo "qemu_case: FAIL repair option ran with gptrepair=0"; FAILS=$((FAILS+1)); }
        grep -aq 'Repair the partition table' "$LOG" && true
        snap "${CASE}_${RES}_after.png"
        sq
        wait "$BOOTPID" 2>/dev/null
        AFTER_HASH=$(python3 "$MYHERE/hashimg.py" "$DISK")
        [ "$AFTER_HASH" = "$BEFORE_HASH" ]; check "recovery gptrepair=0: whole image unchanged" $?
        [ "$(panic_count "$LOG")" = 0 ]; check "no panic" $?
    elif [ "$CASE" = recovery_both ]; then
        drive key "$QMP" down ret
        wait_log "\\[gptrepair\\] inspect ${DISKNAME}: both damaged" 15 || echo "qemu_case: note: both damaged not seen"
        sleep 1
        snap "${CASE}_${RES}_refusal.png"
        drive key "$QMP" ret
        sleep 2
        grep -aq '\[gptrepair\] repaired' "$LOG" && { echo "qemu_case: FAIL repaired both damaged"; FAILS=$((FAILS+1)); }
        sq
        wait "$BOOTPID" 2>/dev/null
        AFTER_HASH=$(python3 "$MYHERE/hashimg.py" "$DISK")
        [ "$AFTER_HASH" = "$BEFORE_HASH" ]; check "recovery both damaged: whole image unchanged" $?
        check_part_hashes; check "recovery both damaged: every partition sha256 same" $?
        grep -aq "\\[gptrepair\\] inspect ${DISKNAME}: both damaged" "$LOG"; check "recovery both damaged reported" $?
    else
        drive key "$QMP" down ret
        wait_log "\\[gptrepair\\] inspect ${DISKNAME}: (primary|backup) damaged" 15 || { echo "qemu_case: recovery inspect failed"; sq; exit 1; }
        sleep 1
        snap "${CASE}_${RES}_choose.png"
        drive key "$QMP" ret
        sleep 1
        snap "${CASE}_${RES}_confirm.png"
        drive key "$QMP" ret
        sleep 1
        snap "${CASE}_${RES}_confirm2.png"
        drive key "$QMP" down ret
        wait_log "\\[gptrepair\\] repaired ${DISKNAME}" 20 || { echo "qemu_case: recovery repair failed"; sq; exit 1; }
        sleep 1
        snap "${CASE}_${RES}_result.png"
        sq
        wait "$BOOTPID" 2>/dev/null
        sgdisk --verify "$DISK" > "$R/$TAG.verify" 2>&1
        grep -q 'No problems found' "$R/$TAG.verify"; check "sgdisk verify clean" $?
        AFTER_HASH=$(python3 "$MYHERE/hashimg.py" "$DISK")
        [ "$AFTER_HASH" = "$BASE_HASH" ]; check "recovery repaired the disk to the good table" $?
        check_part_hashes; check "recovery: every partition sha256 same before and after" $?
        grep -aq "\\[gptrepair\\] repaired ${DISKNAME}" "$LOG"; check "repair ran" $?
        [ "$(panic_count "$LOG")" = 0 ]; check "no panic" $?
    fi
    ;;
*) echo "qemu_case: unknown case $CASE"; exit 2 ;;
esac
rm -f "$STICK" "${ISO:-}" 2>/dev/null || true
if [ "$FAILS" -eq 0 ]; then echo "qemu_case: $CASE $RES PASS"; exit 0; else echo "qemu_case: $CASE $RES FAIL $FAILS"; exit 1; fi

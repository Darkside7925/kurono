#!/bin/bash
# gates.sh WT TAG
#
# The datafs phase gate battery on a worktree's kernel:
#   devtest (kurono.devtest=1 -> KSELFTEST: PASS n/n)
#   uatest  (kurono.uatest=1  -> [uatest] OVERALL PASS)
#   storetest (kurono.storetest=native:foot -> [storetest] native PASS)
#   ext4 bench NVMe (KURONO-LINUX on the nvme disk) and SATA (whole-disk ext4
#                   attached as AHCI, prepared by tools/lwext4/test/ext4img.sh)
#   EXT4TEST stress with the journal off and on (kurono.ext4.journal=1)
# each on a datafs boot (default: DATAFS.CFG ready + QEMU disk) AND on a
# kurono.datafs=kfs boot of the SAME GPT layout (KURONO FAT32 + KURONO.KFS +
# KURONO-LINUX + KURONO-DATA + DATAFS.CFG, built by mkdisk.sh).
#
# Every gate boots a fresh copy of the master disk (isolation: storetest writes
# /apps, ext4test writes KURONO-LINUX). In datafs mode the KURONO.KFS file on
# the KURONO FAT32 partition is hashed before/after: a datafs boot may rename it
# to KURONO.OLD but must not change a byte of it.
#
# Env: ONLY=regex (run matching gate names only), E4SECS=30 (ext4test stress
#      seconds), DEVKIT=1, REUSE_DISK=1 (keep the existing master disk),
#      GATE_EXTRA="..." appended to every boot.
# Prints one "gates: PASS|FAIL ..." line per gate and a final summary.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"

WT=${1:?usage: gates.sh WT TAG}
TAG=${2:?usage: gates.sh WT TAG}
W=$(wt_dir "$WT")
KERNEL=$W/build/kurono_base.elf
[ -f "$KERNEL" ] || die "kernel not found: $KERNEL (build $WT first)"
PACK="$W/build/pack"
[ -d "$PACK" ] || die "pack dir not found: $PACK"
E4SECS=${E4SECS:-30}
ONLY=${ONLY:-}
GATE_EXTRA=${GATE_EXTRA:-}
need sgdisk mkfs.ext4 e2fsck dd mcopy mtype sha256sum

MASTER=$R/datafs_${WT}_${TAG}_master.img
if [ "${REUSE_DISK:-0}" != 1 ] || [ ! -f "$MASTER" ]; then
    echo "gates: building master disk $MASTER"
    PACK="$PACK" LINUX=1 KFS=1 DEVKIT="${DEVKIT:-1}" DATA_MB=${DATA_MB:-1024} LINUX_MB=${LINUX_MB:-1024} \
        bash "$HERE/mkdisk.sh" "$MASTER" "${BUS:-nvme}" datafs > "$R/${WT}_${TAG}_mkdisk.log" 2>&1
    if [ $? -ne 0 ] || ! grep -q 'mkdisk: PASS' "$R/${WT}_${TAG}_mkdisk.log"; then
        tail -8 "$R/${WT}_${TAG}_mkdisk.log"
        die "mkdisk failed (see $R/${WT}_${TAG}_mkdisk.log)"
    fi
fi

SATA_BASE=$R/${WT}_${TAG}_sata_base.img
if [ ! -f "$SATA_BASE" ]; then
    TMPDIR="$R" bash "$W/tools/lwext4/test/ext4img.sh" "$SATA_BASE" 256M > "$R/${WT}_${TAG}_sata.log" 2>&1 \
        || { tail -5 "$R/${WT}_${TAG}_sata.log"; die "ext4img.sh failed"; }
    rm -f "$SATA_BASE.tmp"
fi

kfs_hash() {  # kfs_hash IMG [NAME] -> sha256 of the old store in the FAT partition, "missing" without it
    mdir -b -i "$1@@1048576" "::${2:-KURONO.KFS}" > /dev/null 2>&1 || { echo missing; return; }
    mtype -i "$1@@1048576" "::${2:-KURONO.KFS}" 2>/dev/null | sha256sum | awk '{print $1}'
}
MASTER_KFS_HASH=$(kfs_hash "$MASTER")
[ "$MASTER_KFS_HASH" != missing ] || die "master disk has no KURONO.KFS"

FAILS=0
PASSES=0
SUMMARY=$R/datafs_${WT}_${TAG}_gates.out
: > "$SUMMARY"

gate() {  # gate NAME MODE SECS RESULT_PATTERN STOP_PATTERN FLAGS [SATA]
    local name=$1 mode=$2 secs=$3 pat=$4 stoppat=$5 flags="$6" sata=${7:-0}
    local full="${mode}_${name}"
    if [ -n "$ONLY" ] && ! echo "$full" | grep -Eq "$ONLY"; then return 0; fi
    local copy=$R/${WT}_${TAG}_${full}.img
    local stab=$R/${WT}_${TAG}_${full}.sata.img
    local gtag=${WT}_${TAG}_${full}
    local log=$R/$gtag.log
    local xf="$flags $GATE_EXTRA"
    [ "$mode" = kfs ] && xf="$xf kurono.datafs=kfs"
    rm -f "$copy" "$stab"
    cp --sparse=always "$MASTER" "$copy" || die "copy master disk"
    [ "$mode" = kfs ] && { mdel -i "$copy@@1048576" ::DATAFS.CFG || die "mdel DATAFS.CFG"; }   # the record wins over the flag
    local qx=""
    if [ "$sata" = 1 ]; then
        cp --sparse=always "$SATA_BASE" "$stab" || die "copy sata base"
        qx="-drive file=$stab,if=none,id=s0,format=raw,cache=writeback -device ahci,id=ah -device ide-hd,drive=s0,bus=ah.0"
    fi
    echo "== gate $full =="
    STOP_RX="$stoppat" STOP_GRACE=4 QX="$qx" \
        bash "$HERE/boot.sh" "$WT" "$gtag" "$copy" "$secs" "$xf" > "$R/$gtag.boot" 2>&1
    local panics; panics=$(panic_count "$log")
    local verdict; verdict=$(grep -aoE "$pat" "$log" 2>/dev/null | tail -1)
    local ok=1
    [ -n "$verdict" ] && [ "$panics" -eq 0 ] || ok=0
    local note=""
    if [ "$mode" = datafs ]; then
        # with the volume as the store the old file is put aside as KURONO.OLD, same bytes
        local hnow; hnow=$(kfs_hash "$copy"); [ "$hnow" = missing ] && hnow=$(kfs_hash "$copy" KURONO.OLD)
        if [ "$hnow" = "$MASTER_KFS_HASH" ]; then note="$note kfs_unchanged=1"; else note="$note kfs_unchanged=0"; ok=0; fi
    fi
    # e2fsck the ext4 volumes this gate touched. ext4test/bench write KURONO-LINUX
    # (and the SATA image), datafs boots write KURONO-DATA.
    if [ "$sata" = 1 ]; then
        e2fsck -fn "$stab" > "$R/.gfsck.$$.txt" 2>&1
        local frc=$?
        if [ $frc -ne 0 ]; then
            note="$note sata_fsck=$frc"
            grep -vE '^Pass [0-9]|^e2fsck [0-9]|^$' "$R/.gfsck.$$.txt" | head -6 | sed 's/^/  fsck: /'
            [ -n "${STRICT_FSCK:-}" ] && ok=0
        else
            note="$note sata_fsck=0"
        fi
        rm -f "$R/.gfsck.$$.txt"
    elif [ "$name" = test-joff ] || [ "$name" = test-jon ] || [ "$name" = bench-nvme ]; then
        extract_part "$copy" KURONO-LINUX "$R/.gfsck.$$.img"
        e2fsck -fn "$R/.gfsck.$$.img" > "$R/.gfsck.$$.txt" 2>&1
        local frc=$?
        if [ $frc -ne 0 ]; then
            note="$note linux_fsck=$frc"
            grep -vE '^Pass [0-9]|^e2fsck [0-9]|^$' "$R/.gfsck.$$.txt" | head -6 | sed 's/^/  fsck: /'
            [ -n "${STRICT_FSCK:-}" ] && ok=0
        else
            note="$note linux_fsck=0"
        fi
        rm -f "$R/.gfsck.$$.img" "$R/.gfsck.$$.txt"
    fi
    if [ "$mode" = datafs ]; then
        # the gate kills the VM right after the verdict with KURONO-DATA mounted
        # rw, so e2fsck -fn may see the un-replayed journal (informational; the
        # next Kurono boot is the proper judge). No e2fsck -fy here; only hard
        # structural findings fail the gate.
        extract_part "$copy" KURONO-DATA "$R/.gfsck.$$.img"
        e2fsck -fn "$R/.gfsck.$$.img" > "$R/.gfsck.$$.fn" 2>&1
        local drc=$?
        if grep -qiE "cross-link|multiply-claimed|checksum does not match|Unreachable|bad magic|Directory inode.*invalid|Illegal block" "$R/.gfsck.$$.fn"; then
            note="$note data_hard=1"
            grep -iE "cross-link|multiply|checksum|Unreachable|bad magic|Directory inode|Illegal block" "$R/.gfsck.$$.fn" | head -6 | sed 's/^/  fsck: /'
            ok=0
        else
            note="$note data_fsck=$drc"
            [ $drc -ne 0 ] && grep -vE '^Pass [0-9]|^e2fsck [0-9]|^$' "$R/.gfsck.$$.fn" | grep -viE "Fix\? no|WARNING: Filesystem still has errors" | head -4 | sed 's/^/  fsck(info): /'
        fi
        rm -f "$R/.gfsck.$$.img" "$R/.gfsck.$$.fn"
    fi
    if [ "$ok" = 1 ]; then
        echo "gates: PASS $full result='$verdict' panics=$panics$note"
        echo "PASS $full result='$verdict' panics=$panics$note" >> "$SUMMARY"
        PASSES=$((PASSES + 1))
    else
        echo "gates: FAIL $full result='${verdict:-NONE}' panics=$panics$note"
        echo "FAIL $full result='${verdict:-NONE}' panics=$panics$note" >> "$SUMMARY"
        FAILS=$((FAILS + 1))
        grep -aE '\[datafs\]|\[ext4part\]|\[ext4\]|FAIL|panic|RAWEXC' "$log" | tail -8 | cut -c1-170 | sed 's/^/  /'
    fi
    rm -f "$copy" "$stab"
}

for mode in datafs kfs; do
    gate devtest "$mode" 220 'KSELFTEST: PASS [0-9]+/[0-9]+' 'KSELFTEST: (PASS|FAIL)' 'kurono.devtest=1'
    gate uatest "$mode" 150 '\[uatest\] OVERALL PASS' '\[uatest\] OVERALL (PASS|FAIL)' 'kurono.uatest=1'
    gate storetest "$mode" 300 '\[storetest\] native PASS' '\[storetest\] native (PASS|FAIL)' 'kurono.storetest=native:foot'
    gate bench-nvme "$mode" 120 'EXT4BENCH: PASS' 'EXT4BENCH: (PASS|FAIL)' 'kurono.ext4test=1 kurono.ext4bench=1'
    gate bench-sata "$mode" 120 'EXT4BENCH: PASS' 'EXT4BENCH: (PASS|FAIL)' 'kurono.ext4test=1 kurono.ext4bench=1' 1
    gate test-joff "$mode" 220 'EXT4TEST: PASS' 'EXT4TEST: (PASS|FAIL)' "kurono.ext4test=1 kurono.ext4test.secs=$E4SECS"
    gate test-jon "$mode" 220 'EXT4TEST: PASS' 'EXT4TEST: (PASS|FAIL)' "kurono.ext4test=1 kurono.ext4test.secs=$E4SECS kurono.ext4.journal=1"
done

if [ -z "${KEEP:-}" ] && [ "${REUSE_DISK:-0}" != 1 ]; then
    rm -f "$MASTER" "$MASTER".* "$SATA_BASE" "$SATA_BASE".*
fi
echo "GATES $WT $TAG: $PASSES passed, $FAILS failed (summary: $SUMMARY)"
[ "$FAILS" -eq 0 ]

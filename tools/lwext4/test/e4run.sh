#!/bin/bash
# e4run.sh WT TAG MODE "flags" [SECS]
#   WT   worktree name under $HOME/kw/wt (its build/kurono_base.elf and build/pack disk)
#   MODE sata  : fresh 1G ext4 image (ext4img.sh) attached as an AHCI disk
#        nvme  : a 1G ext4 gpt partition named KURONO-LINUX on a copy of the
#                worktree's QEMU nvme test disk (mknvme.sh); the ext4 runner
#                finds it and mounts it at its partition offset
#   flags: boot flags, e.g. "kurono.ext4test=1 kurono.ext4bench=1"
# prints the bench lines, panics, then e2fsck -fn (report) and e2fsck -fy rc.
set -u
WT=$1; TAG=$2; MODE=$3; FL=$4; SECS=${5:-100}
S=$HOME/kw; R=$S/runs; W=$S/wt/$WT; I=$R/${WT}_$TAG.e4.img
MKN=$S/p7/ext4/mknvme.sh
cd $W || exit 1
[ -z "${STOP_RX+x}" ] && export STOP_RX="EXT4BENCH: (PASS|FAIL)|EXT4TEST: (PASS|FAIL)|EXT4REPLAY: (PASS|FAIL)|HOMEEXT4: (PASS|FAIL)"
export TMPDIR=$HOME/kw/runs
case $MODE in
sata)
    bash $W/tools/lwext4/test/ext4img.sh $I ${E4SIZE:-1G} >/dev/null 2>&1 || { echo "ext4img failed"; exit 1; }
    QX="-drive file=$I,if=none,id=s0,format=raw,cache=${E4CACHE:-writeback} -device ahci,id=ah -device ide-hd,drive=s0,bus=ah.0"
    VM_SLOTS=${VM_SLOTS:-5} MEM=${MEM:-2G} QX="$QX" bash $S/p7/ktest.sh $TAG $SECS "$FL" >/dev/null 2>&1
    FSIMG=$I
    ;;
nvme)
    N=$R/${WT}_$TAG.nvme.img
    bash "$MKN" $WT $N > $N.mk.log 2>&1 || { echo "mknvme failed"; tail -5 $N.mk.log; exit 1; }
    VM_SLOTS=${VM_SLOTS:-5} MEM=${MEM:-2G} DISK=$N KERNEL=$W/build/kurono_base.elf bash $S/smoke.sh ${WT}_$TAG $SECS "$FL" >/dev/null 2>&1
    read -r START SECT SSZ < $N.part
    FSIMG=$R/${WT}_$TAG.part.img
    rm -f $FSIMG
    dd if=$N of=$FSIMG bs=512 skip=$START count=$SECT status=none
    rm -f $N
    ;;
*) echo "mode?"; exit 1 ;;
esac
L=$R/${WT}_$TAG.log
# a boot that never started writes no log; e2fsck of the untouched image would
# still be clean and the run would look like a pass. refuse instead.
if [ ! -f "$L" ]; then
    echo "e4run: FAIL no serial log for $WT/$TAG (the boot did not run)"
    rm -f "$FSIMG"
    exit 1
fi
grep -aE 'EXT4BENCH|EXT4TEST|EXT4REPLAY|\[ext4\] (UNCLEAN|replay|features|REFUSED|READ-ONLY)|\[ext4part\]|\[ext4t\] volume' $L | sed 's/^\[[0-9]*\] //' | cut -c1-170
echo "panics: $(grep -acE 'RAWEXC|KERNEL PANIC' $L)"
e2fsck -fn $FSIMG > $FSIMG.fsck 2>&1; echo "e2fsck -fn rc=$?"; grep -vE "^Pass|^e2fsck [0-9]" $FSIMG.fsck | head -20
e2fsck -fy $FSIMG > $FSIMG.fsck 2>&1; echo "e2fsck -fy rc=$?"; grep -vE "^Pass|^e2fsck [0-9]" $FSIMG.fsck | head -8; rm -f $FSIMG.fsck
rm -f $FSIMG

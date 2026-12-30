#!/bin/bash
# powercut.sh WT [N=5] Crash sweeps on the data volume with the journal on. Each cut kills qemu at a
# random point after the start marker (/home/user/powercut/start.txt = "start") is synced and CUT
# START is logged. The guest loops writing /home, /etc and /apps until then, and nothing is unmounted
# or shut down cleanly. The killed disk is booted again by Kurono with no host e2fsck in between:
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"

WT=${1:?usage: powercut.sh WT [N]}
N=${2:-5}
case "$N" in ''|*[!0-9]*) die "N must be a positive integer" ;; esac
[ "$N" -ge 1 ] || die "N must be >= 1"
W=$(wt_dir "$WT")
KERNEL=$W/build/kurono_base.elf
[ -f "$KERNEL" ] || die "kernel not found: $KERNEL (build $WT first)"
PACK="$W/build/pack"
[ -d "$PACK" ] || die "pack dir not found: $PACK"
TAG=${TAG:-powercut}
SECS=${SECS:-180}
NEXTDELAY=${NEXTDELAY:-12000}
EXTRA_FLAGS=${EXTRA_FLAGS:-}
CUT_FLAGS=${CUT_FLAGS:-}   # extra flags only on the write boot (e.g. kurono.ext4.jbdstop=1)
need sgdisk mkfs.ext4 e2fsck dumpe2fs debugfs dd mcopy mtype sha256sum

BASE=${BASE:-$R/datafs_${WT}_${TAG}_base.img}
BASE_PRE=0
[ -f "$BASE" ] && BASE_PRE=1
if [ "$BASE_PRE" = 0 ]; then
    PACK="$PACK" DEVKIT=0 bash "$HERE/mkdisk.sh" "$BASE" nvme datafs > "$R/${WT}_${TAG}_mkdisk.log" 2>&1
    if [ $? -ne 0 ] || ! grep -q 'mkdisk: PASS' "$R/${WT}_${TAG}_mkdisk.log"; then
        tail -8 "$R/${WT}_${TAG}_mkdisk.log"
        die "mkdisk failed"
    fi
fi

SERVE=$R/${WT}_${TAG}.serve
rm -rf "$SERVE"; mkdir -p "$SERVE"
cp "$HERE/workloads/powercut_rig_write.sh" "$HERE/workloads/powercut_rig_check.sh" "$SERVE/"
SRVPID=""
trap '[ -n "$SRVPID" ] && kill "$SRVPID" 2>/dev/null; true' EXIT
read -r SRVPID PORT <<< "$(serve_start "$SERVE" "$R/.srv.$$.port")"

marked=0; clean=0; repaired=0; touched=0; hard=0
nb_ok=0; nb_fsck_ok=0; replays=0
clean0=0; host_replay=0; oldpath=0
for i in $(seq 1 "$N"); do
    IMG=$R/${WT}_${TAG}_$i.img
    run_ok=1
    rm -f "$IMG" "$IMG".* "$IMG.data" "$IMG".data.* "$IMG".txt
    cp --sparse=always "$BASE" "$IMG" || die "copy base disk"
    # random kill point after the workload starts: 0.05 .. 2.0 s after CUT START
    GRACE=$(awk -v r=$RANDOM 'BEGIN { printf "%.3f", 0.05 + (r % 195) / 100.0 }')
    FLAGS="kurono.ken.enforce=0 kurono.ext4.journal=1 kurono.gui.script=http://10.0.2.2:$PORT/powercut_rig_write.sh $EXTRA_FLAGS $CUT_FLAGS"
    gtag=${WT}_${TAG}_$i
    STOP_RX='\[datafs-rig\] CUT START' STOP_GRACE=$GRACE \
        bash "$HERE/boot.sh" "$WT" "$gtag" "$IMG" "$SECS" "$FLAGS" > "$R/$gtag.boot" 2>&1
    L=$R/$gtag.log
    if ! grep -aq '\[datafs-rig\] CUT START' "$L"; then
        echo "run $i: FAIL workload never started (grace=$GRACE), see $L"
        hard=$((hard + 1)); run_ok=0
        [ -n "${KEEP:-}" ] || rm -f "$IMG" "$IMG".* "$L"
        continue
    fi

    # host replay leg on the untouched killed image (extracted before next boot)
    extract_part "$IMG" KURONO-DATA "$IMG.data" || { echo "run $i: FAIL no KURONO-DATA"; hard=$((hard + 1)); run_ok=0; continue; }
    ST=$(dumpe2fs -h "$IMG.data" 2>/dev/null | sed -n 's/^Filesystem state: *//p')
    INCOMPAT=$(od -An -tu4 -j 1120 -N4 "$IMG.data" 2>/dev/null | tr -d ' ')
    NEEDREC=0
    [ $(( ${INCOMPAT:-0} & 4 )) -ne 0 ] && NEEDREC=1
    FS=$IMG.data.fsck
    if [ $NEEDREC = 1 ]; then
        # every journaled session looks like this until it unmounts (recover stays set, as on linux):
        # e2fsck replays what the log holds. it may also finish open deleted files and recount the
        # totals; any other repair is damage.
        host_replay=$((host_replay + 1))
        echo "run $i: host: state='$ST' needs_recovery=1 (committed log, replayable, grace=$GRACE)"
        e2fsck -fy "$IMG.data" > "$FS" 2>&1
        FRC=$?
        if grep -vE '^(Pass|e2fsck|$)|recovering journal|Clearing orphaned inode|Free (blocks|inodes) count wrong \(|FILE SYSTEM WAS MODIFIED|[0-9]+/[0-9]+ files|^Fix\? yes' "$FS" | grep -q .; then
            hard=$((hard + 1)); run_ok=0
            echo "  FAIL hard inconsistency after e2fsck -fy:"
            grep -vE '^(Pass|e2fsck|$)' "$FS" | head -6 | sed 's/^/    /'
        else
            if [ $FRC -eq 0 ]; then
                echo "  host: e2fsck -fy rc=0 (no repair needed)"
            else
                repaired=$((repaired + 1))
                echo "  host: e2fsck -fy rc=$FRC repaired/replayed:"
                grep -vE '^(Pass|e2fsck|$)' "$FS" | head -6 | sed 's/^/    /'
            fi
        fi
        rm -f "$FS"
        e2fsck -fn "$IMG.data" > "$IMG.data.fn" 2>&1
        NRC=$?
        if [ $NRC -eq 0 ]; then
            marked=$((marked + 1)); clean=$((clean + 1))
            echo "  host: e2fsck -fn rc=0 clean after replay"
        else
            hard=$((hard + 1)); run_ok=0
            echo "  FAIL host e2fsck -fn rc=$NRC after replay:"
            grep -vE '^(Pass|e2fsck|$)' "$IMG.data.fn" | head -8 | sed 's/^/    /'
        fi
        rm -f "$IMG.data.fn"
    elif [ "$ST" = clean ]; then
        # the journaled-session rule: the superblock stays clean; the untouched
        # killed image must already pass e2fsck -fn rc 0 BEFORE any -fy.
        e2fsck -fn "$IMG.data" > "$FS" 2>&1
        NRC=$?
        if [ $NRC -eq 0 ]; then
            marked=$((marked + 1)); clean=$((clean + 1)); clean0=$((clean0 + 1))
            rm -f "$FS"
            echo "run $i: host: state=clean needs_recovery=0, e2fsck -fn rc=0 on the untouched image (grace=$GRACE)"
        else
            hard=$((hard + 1)); run_ok=0
            echo "run $i: FAIL state=clean needs_recovery=0 but e2fsck -fn rc=$NRC on the untouched image (grace=$GRACE)"
            grep -vE '^(Pass|e2fsck|$)' "$FS" | head -8 | sed 's/^/    /'
            rm -f "$FS"
        fi
    else
        # not clean and no committed log: the old journal-off/bypass path.
        oldpath=$((oldpath + 1))
        echo "run $i: host: state='${ST:-?}' needs_recovery=0 (not clean, journal off/bypass -> read-only path, grace=$GRACE)"
        e2fsck -fy "$IMG.data" > "$FS" 2>&1
        FRC=$?
        if grep -qiE "cross-link|multiply-claimed|checksum does not match|Unreachable|bad magic|Directory inode.*invalid|Illegal block" "$FS"; then
            hard=$((hard + 1)); run_ok=0
            grep -iE "cross-link|multiply|checksum|Unreachable|bad magic|Directory inode|Illegal block" "$FS" | head -6 | sed 's/^/    /'
        elif [ $FRC -ne 0 ]; then
            repaired=$((repaired + 1))
        fi
        rm -f "$FS"
        e2fsck -fn "$IMG.data" > "$IMG.data.fn" 2>&1
        NRC=$?
        if [ $NRC -eq 0 ]; then
            clean=$((clean + 1))
            echo "  host: e2fsck -fn rc=0 clean after replay"
        else
            hard=$((hard + 1)); run_ok=0
            echo "  FAIL host e2fsck -fn rc=$NRC after replay:"
            grep -vE '^(Pass|e2fsck|$)' "$IMG.data.fn" | head -8 | sed 's/^/    /'
        fi
        rm -f "$IMG.data.fn"
    fi
    nls=$(debugfs -R "ls /home/user/powercut" "$IMG.data" 2>/dev/null | grep -cE '^ *[0-9]+')
    if [ "${nls:-0}" -gt 0 ]; then
        touched=$((touched + 1))
        echo "  host: volume written: /home/user/powercut entries=$nls"
    else
        echo "  FAIL /home/user/powercut is not on KURONO-DATA"
        run_ok=0
    fi

    # next Kurono boot on the SAME killed disk, no host e2fsck in between
    NBFLAGS="kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/powercut_rig_check.sh kurono.power.test=shutdown kurono.power.test.delay=$NEXTDELAY $EXTRA_FLAGS"
    ngtag=${WT}_${TAG}_${i}_next
    bash "$HERE/boot.sh" "$WT" "$ngtag" "$IMG" "$SECS" "$NBFLAGS" > "$R/$ngtag.boot" 2>&1
    NLOG=$R/$ngtag.log
    rw=0; rep=0
    grep -aq '\[datafs\] mounted KURONO-DATA read-write' "$NLOG" && rw=1
    grep -aq '\[ext4\] journal replayed' "$NLOG" && { rep=1; replays=$((replays + 1)); }
    nbp=0; grep -aq '\[datafs-rig\] NEXTBOOT PASS files=2' "$NLOG" && nbp=1
    nshut=0; grep -aq '\[power\] powering the machine off' "$NLOG" && nshut=1
    NP=$(panic_count "$NLOG")
    echo "run $i: next boot: rw=$rw journal_replayed=$rep guest_pass=$nbp clean_shutdown=$nshut panics=$NP"
    if [ $rw -eq 0 ] || [ $nbp -eq 0 ] || [ $nshut -eq 0 ] || [ "$NP" -ne 0 ]; then
        echo "  FAIL next boot (see $NLOG)"
        grep -aE '\[datafs\]|\[ext4\]|NEXTBOOT|FAIL|panic' "$NLOG" | tail -8 | cut -c1-170 | sed 's/^/    /'
        run_ok=0
    fi
    extract_part "$IMG" KURONO-DATA "$IMG.data.next" || die "extract after next boot"
    e2fsck -fn "$IMG.data.next" > "$IMG.data.next.fn" 2>&1
    NBC=$?
    if [ $NBC -eq 0 ]; then
        nb_fsck_ok=$((nb_fsck_ok + 1))
        echo "  next boot: host e2fsck -fn rc=0 clean"
    else
        echo "  FAIL next boot host e2fsck -fn rc=$NBC:"
        grep -vE '^(Pass|e2fsck|$)' "$IMG.data.next.fn" | head -8 | sed 's/^/    /'
        run_ok=0
    fi
    rm -f "$IMG.data.next.fn"
    if [ $rw -eq 1 ] && [ $nbp -eq 1 ] && [ $nshut -eq 1 ] && [ "$NP" -eq 0 ] && [ $NBC -eq 0 ]; then
        nb_ok=$((nb_ok + 1))
    fi
    if [ "$run_ok" = 0 ]; then
        keep_img=$R/keep_${WT}_${TAG}_$i.img
        cp --sparse=always "$IMG.data" "$keep_img" 2>/dev/null || mv -f "$IMG.data" "$keep_img"
        echo "  kept failing killed-volume image $keep_img"
    elif [ -n "${KEEP:-}" ]; then
        cp --sparse=always "$IMG.data" "$R/${WT}_${TAG}_$i.host.img" 2>/dev/null || true
        echo "  kept $R/${WT}_${TAG}_$i.host.img and $NLOG"
    fi
    rm -f "$IMG.data" "$IMG.data.next" "$IMG" "$IMG".* "$R/$ngtag.boot" "$R/$ngtag.timeout" "$R/$ngtag.stoprx"
done

kill "$SRVPID" 2>/dev/null; SRVPID=""
rm -rf "$SERVE"
[ -n "${KEEP:-}" ] || [ "$BASE_PRE" = 1 ] || rm -f "$BASE" "$BASE".*
echo "powercut host-replay: $marked/$N clean-or-replayable (clean_untouched=$clean0 host_replay=$host_replay old_path=$oldpath), $clean/$N e2fsck -fn rc 0, $repaired/$N needed -fy replay/repair, $touched/$N volume written, $hard/$N hard failures"
echo "powercut next-boot:   $nb_ok/$N boots mounted rw+data checked+clean shutdown, $nb_fsck_ok/$N e2fsck -fn rc 0 after, $replays/$N journal replayed by the kernel"
if [ "$hard" -eq 0 ] && [ "$marked" -eq "$N" ] && [ "$clean" -eq "$N" ] && [ "$touched" -eq "$N" ] && [ "$nb_ok" -eq "$N" ] && [ "$nb_fsck_ok" -eq "$N" ]; then
    echo "POWERCUT: PASS"
    exit 0
fi
echo "POWERCUT: FAIL"
exit 1

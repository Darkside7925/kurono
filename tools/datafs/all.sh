#!/bin/bash
# all.sh WT [TAG] - run every datafs rig in one go and print one summary line
# per rig (plus the summary file path). Exit 0 only if every job passed.
#
#   WT   worktree name under $HOME/kw/wt (already built), e.g. datafs-lead
#   TAG  run label (default: all); per-rig logs: runs/all_<TAG>_<job>.out
#
# Jobs: gates, persist-nvme, persist-sata, powercut, upgrade-empty,
#       upgrade-ext4, install-nvme, install-sata, firefox, realdisk.
# Env: JOBS=3 (concurrent jobs), POWER_N=10, SKIP=regex of job names,
#      KEEP=1 (keep images), FIREFOX_TAR=path, and rig-specific EXTRA_FLAGS /
#      E4SECS etc are inherited by the child rigs.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"

WT=${1:?usage: all.sh WT [TAG]}
TAG=${2:-all}
W=$(wt_dir "$WT")
JOBS=${JOBS:-3}
POWER_N=${POWER_N:-10}
SKIP=${SKIP:-}
[ -f "$W/build/kurono_base.elf" ] || die "kernel not found: $W/build/kurono_base.elf (build $WT first)"
[ -d "$W/build/pack" ] || die "pack dir not found: $W/build/pack"

RUN=$R/all_${TAG}_run.d
rm -rf "$RUN"; mkdir -p "$RUN"
summary=$R/all_${TAG}_summary.txt
: > "$summary"
start_ms=$(date +%s)

echo "all: WT=$WT tag=$TAG jobs=$JOBS powercut_n=$POWER_N skip='$SKIP'"
if [ -z "${FIREFOX_TAR:-}" ] && [ ! -f "$R/datafs-FIREFOX.TAR" ]; then
    echo "all: warning: $R/datafs-FIREFOX.TAR missing; firefox boot 1 will download from the origin"
fi

JOBLIST="gates persist-nvme persist-sata powercut upgrade-empty upgrade-ext4 install-nvme install-sata firefox realdisk"

run_one() {  # run_one JOB -> runs in the current (subshell) process
    local job=$1 out="$R/all_${TAG}_$1.out"
    local T=${TAG}_${job}
    case "$job" in
        gates)         bash "$HERE/gates.sh" "$WT" "$T" > "$out" 2>&1 ;;
        persist-nvme)  bash "$HERE/persist.sh" "$WT" "$T" > "$out" 2>&1 ;;
        persist-sata)  BUS=sata bash "$HERE/persist.sh" "$WT" "$T" > "$out" 2>&1 ;;
        powercut)      TAG="$T" bash "$HERE/powercut.sh" "$WT" "$POWER_N" > "$out" 2>&1 ;;
        upgrade-empty) bash "$HERE/upgrade.sh" "$WT" "$T" > "$out" 2>&1 ;;
        upgrade-ext4)  UPGRADE_DATA=ext4 bash "$HERE/upgrade.sh" "$WT" "$T" > "$out" 2>&1 ;;
        install-nvme)  bash "$HERE/install.sh" "$WT" nvme "$T" > "$out" 2>&1 ;;
        install-sata)  bash "$HERE/install.sh" "$WT" sata "$T" > "$out" 2>&1 ;;
        firefox)       bash "$HERE/firefox.sh" "$WT" "$T" > "$out" 2>&1 ;;
        realdisk)      bash "$HERE/realdisk.sh" "$WT" "$T" > "$out" 2>&1 ;;
        *) return 2 ;;
    esac
}

active=0
for job in $JOBLIST; do
    if [ -n "$SKIP" ] && echo "$job" | grep -Eq "$SKIP"; then
        echo "skip" > "$RUN/rc_$job"
        echo "all: SKIP $job"
        continue
    fi
    (
        rc=0
        run_one "$job" || rc=$?
        echo "$rc" > "$RUN/rc_$job"
        exit 0
    ) &
    active=$((active + 1))
    while [ "$active" -ge "$JOBS" ]; do
        wait -n 2>/dev/null || true
        active=$((active - 1))
    done
done
wait

verdict=$RUN/summary.tmp
: > "$verdict"
passes=0; fails=0
for job in $JOBLIST; do
    rc=$(cat "$RUN/rc_$job" 2>/dev/null || echo 2)
    out=$R/all_${TAG}_${job}.out
    if [ "$rc" = "skip" ]; then
        line="SKIP"
        echo "ALL $job: SKIP" | tee -a "$summary"
        continue
    fi
    if [ "$rc" = "0" ]; then ok=PASS; passes=$((passes + 1)); else ok=FAIL; fails=$((fails + 1)); fi
    case "$job" in
        gates)         key=$(grep -a '^GATES ' "$out" 2>/dev/null | tail -1) ;;
        powercut)      key=$(grep -aE '^powercut (host-replay|next-boot):|^POWERCUT:' "$out" 2>/dev/null | tr '\n' ' ') ;;
        persist-nvme|persist-sata|upgrade-empty|upgrade-ext4|install-nvme|install-sata|firefox|realdisk)
                       key=$(grep -aE '^[a-z]+: (PASS all|FAIL [0-9]+ check)' "$out" 2>/dev/null | tail -1) ;;
        *)             key="" ;;
    esac
    [ -n "$key" ] || key=$(tail -1 "$out" 2>/dev/null)
    line="ALL $job: $ok | ${key} | log=$out"
    echo "$line" | tee -a "$summary"
done
elapsed=$(( $(date +%s) - start_ms ))
echo "ALL $WT $TAG: $passes passed, $fails failed (${elapsed}s) summary=$summary" | tee -a "$summary"
[ "$fails" -eq 0 ]

#!/bin/bash
# Host-run regression for the imported kernel/time/hrtimer.c core (DDE stage 3c).
# No qemu and no broker: the container ELF runs directly on Linux and drives
# hrtimer_init/start/start_range_ns/cancel/try_to_cancel/forward/active through
# the real (low-res) queues, expired by the container's periodic tick thread
# (lx_timerup.c calling hrtimer_run_queues once per jiffy).
#
#   REGRESS hrtimer: PASS      (exit 0)
#   REGRESS hrtimer: FAIL why  (exit 1)
#
# env: LINUX (configured 6.12.99 tree), KLD_SCRATCH (build log dir)
# end
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
KVER=$(cat "$ROOT/kld/KLD_KERNEL_VERSION")
SCRATCH=${KLD_SCRATCH:-$ROOT/kld/build/regress_hrtimer}
if [ -z "${LINUX:-}" ]; then
    for c in "$ROOT/../third_party/linux-$KVER" \
             "$HOME/kw/linuxsrc/linux-$KVER" \
             "$ROOT/../linuxsrc/linux-$KVER"; do
        [ -d "$c/include/linux" ] && LINUX=$c && break
    done
fi
[ -n "${LINUX:-}" ] && [ -d "$LINUX/include/linux" ] || {
    echo "REGRESS hrtimer: FAIL no configured linux-$KVER tree (set LINUX=)"; exit 1; }
mkdir -p "$SCRATCH"
make -C "$ROOT/kld" driver=hrtimertest LINUX="$LINUX" -j"$(nproc)" \
    >"$SCRATCH/build.log" 2>&1 || {
    echo "REGRESS hrtimer: FAIL build (see $SCRATCH/build.log)"; exit 1; }
ELF=$ROOT/kld/build/hrtimertest/kld-hrtimertest.elf
[ -x "$ELF" ] || { echo "REGRESS hrtimer: FAIL no $ELF"; exit 1; }
OUT=$(timeout 60 "$ELF" 2>&1)
if printf '%s\n' "$OUT" | tail -1 | grep -qE '[0-9]+/[0-9]+ PASS'; then
    echo "REGRESS hrtimer: PASS"
    exit 0
fi
printf '%s\n' "$OUT" | tail -20 >&2
echo "REGRESS hrtimer: FAIL tests"
exit 1

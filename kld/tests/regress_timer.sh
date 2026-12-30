#!/bin/bash
# Host-run regression for the imported kernel/time/timer.c timer wheel
# (DDE stage 3a). No qemu and no broker: the container ELF runs directly on
# Linux and drives timer_setup/mod_timer/add_timer_on/add_timer_global/
# timer_delete_sync and the msleep/usleep_range_state paths against the real
# wheel, driven by the container's periodic tick thread (lx_timerup.c).
#
#   REGRESS timer: PASS      (exit 0)
#   REGRESS timer: FAIL why  (exit 1)
#
# env: LINUX (configured 6.12.99 tree), KLD_SCRATCH (build log dir)
# end
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
KVER=$(cat "$ROOT/kld/KLD_KERNEL_VERSION")
SCRATCH=${KLD_SCRATCH:-$ROOT/kld/build/regress_timer}
if [ -z "${LINUX:-}" ]; then
    for c in "$ROOT/../third_party/linux-$KVER" \
             "$HOME/kw/linuxsrc/linux-$KVER" \
             "$ROOT/../linuxsrc/linux-$KVER"; do
        [ -d "$c/include/linux" ] && LINUX=$c && break
    done
fi
[ -n "${LINUX:-}" ] && [ -d "$LINUX/include/linux" ] || {
    echo "REGRESS timer: FAIL no configured linux-$KVER tree (set LINUX=)"; exit 1; }
mkdir -p "$SCRATCH"
make -C "$ROOT/kld" driver=timertest LINUX="$LINUX" -j"$(nproc)" \
    >"$SCRATCH/build.log" 2>&1 || {
    echo "REGRESS timer: FAIL build (see $SCRATCH/build.log)"; exit 1; }
ELF=$ROOT/kld/build/timertest/kld-timertest.elf
[ -x "$ELF" ] || { echo "REGRESS timer: FAIL no $ELF"; exit 1; }
OUT=$(timeout 60 "$ELF" 2>&1)
if printf '%s\n' "$OUT" | tail -1 | grep -qE '[0-9]+/[0-9]+ PASS'; then
    echo "REGRESS timer: PASS"
    exit 0
fi
printf '%s\n' "$OUT" | tail -20 >&2
echo "REGRESS timer: FAIL tests"
exit 1

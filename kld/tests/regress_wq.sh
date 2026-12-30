#!/bin/bash
# Host-run regression for the imported kernel/workqueue.c workqueue core
# (DDE stage 3b). No qemu and no broker: the container ELF runs directly on
# Linux and drives schedule_work/queue_work/queue_delayed_work/mod_delayed_work/
# flush_work/cancel_work_sync and alloc_workqueue through the real worker pools,
# with the container's scheduler (lx_sched.c) running the kworkers.
#
#   REGRESS wq: PASS      (exit 0)
#   REGRESS wq: FAIL why  (exit 1)
#
# env: LINUX (configured 6.12.99 tree), KLD_SCRATCH (build log dir)
# end
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
KVER=$(cat "$ROOT/kld/KLD_KERNEL_VERSION")
SCRATCH=${KLD_SCRATCH:-$ROOT/kld/build/regress_wq}
if [ -z "${LINUX:-}" ]; then
    for c in "$ROOT/../third_party/linux-$KVER" \
             "$HOME/kw/linuxsrc/linux-$KVER" \
             "$ROOT/../linuxsrc/linux-$KVER"; do
        [ -d "$c/include/linux" ] && LINUX=$c && break
    done
fi
[ -n "${LINUX:-}" ] && [ -d "$LINUX/include/linux" ] || {
    echo "REGRESS wq: FAIL no configured linux-$KVER tree (set LINUX=)"; exit 1; }
mkdir -p "$SCRATCH"
make -C "$ROOT/kld" driver=wqtest LINUX="$LINUX" -j"$(nproc)" \
    >"$SCRATCH/build.log" 2>&1 || {
    echo "REGRESS wq: FAIL build (see $SCRATCH/build.log)"; exit 1; }
ELF=$ROOT/kld/build/wqtest/kld-wqtest.elf
[ -x "$ELF" ] || { echo "REGRESS wq: FAIL no $ELF"; exit 1; }
OUT=$(timeout 60 "$ELF" 2>&1)
if printf '%s\n' "$OUT" | tail -1 | grep -qE '[0-9]+/[0-9]+ PASS'; then
    echo "REGRESS wq: PASS"
    exit 0
fi
printf '%s\n' "$OUT" | tail -20 >&2
echo "REGRESS wq: FAIL tests"
exit 1

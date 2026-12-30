#!/bin/bash
# Host-run regression for the imported drivers/base/regmap core (DDE stage 1).
# No qemu and no broker: the container ELF runs directly on Linux and proves
# the unmodified regmap/regcache and all three cache backends against a
# caller-supplied register backend, the same shape i2c-designware uses.
#
#   REGRESS regmap: PASS      (exit 0)
#   REGRESS regmap: FAIL why  (exit 1)
#
# env: LINUX (configured 6.12.99 tree), KLD_SCRATCH (build log dir)
# end
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
KVER=$(cat "$ROOT/kld/KLD_KERNEL_VERSION")
SCRATCH=${KLD_SCRATCH:-$ROOT/kld/build/regress_regmap}
if [ -z "${LINUX:-}" ]; then
    for c in "$ROOT/../third_party/linux-$KVER" \
             "$HOME/kw/linuxsrc/linux-$KVER" \
             "$ROOT/../linuxsrc/linux-$KVER"; do
        [ -d "$c/include/linux" ] && LINUX=$c && break
    done
fi
[ -n "${LINUX:-}" ] && [ -d "$LINUX/include/linux" ] || {
    echo "REGRESS regmap: FAIL no configured linux-$KVER tree (set LINUX=)"; exit 1; }
mkdir -p "$SCRATCH"
make -C "$ROOT/kld" driver=regmaptest LINUX="$LINUX" -j"$(nproc)" \
    >"$SCRATCH/build.log" 2>&1 || {
    echo "REGRESS regmap: FAIL build (see $SCRATCH/build.log)"; exit 1; }
ELF=$ROOT/kld/build/regmaptest/kld-regmaptest.elf
[ -x "$ELF" ] || { echo "REGRESS regmap: FAIL no $ELF"; exit 1; }
OUT=$("$ELF" 2>&1)
printf '%s\n' "$OUT" | grep -q 'PASS$' || true
if printf '%s\n' "$OUT" | tail -1 | grep -qE '[0-9]+/[0-9]+ PASS'; then
    echo "REGRESS regmap: PASS"
    exit 0
fi
printf '%s\n' "$OUT" | tail -20 >&2
echo "REGRESS regmap: FAIL tests"
exit 1

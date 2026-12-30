#!/bin/bash
# Host-run regression for the imported fs/seq_file.c core (DDE stage 4a).
# No qemu and no broker: the container ELF runs directly on Linux and drives
# seq_open/seq_read/seq_lseek/seq_release, single_open, seq_printf/seq_puts/
# seq_putc/seq_write, seq_put_decimal_ull and seq_hex_dump (through the real
# lib/hexdump.c hex_dump_to_buffer) against the lx_seqbase bottom layer.
#
#   REGRESS seq: PASS      (exit 0)
#   REGRESS seq: FAIL why  (exit 1)
#
# env: LINUX (configured 6.12.99 tree), KLD_SCRATCH (build log dir)
# end
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
KVER=$(cat "$ROOT/kld/KLD_KERNEL_VERSION")
SCRATCH=${KLD_SCRATCH:-$ROOT/kld/build/regress_seq}
if [ -z "${LINUX:-}" ]; then
    for c in "$ROOT/../third_party/linux-$KVER" \
             "$HOME/kw/linuxsrc/linux-$KVER" \
             "$ROOT/../linuxsrc/linux-$KVER"; do
        [ -d "$c/include/linux" ] && LINUX=$c && break
    done
fi
[ -n "${LINUX:-}" ] && [ -d "$LINUX/include/linux" ] || {
    echo "REGRESS seq: FAIL no configured linux-$KVER tree (set LINUX=)"; exit 1; }
mkdir -p "$SCRATCH"
make -C "$ROOT/kld" driver=seqtest LINUX="$LINUX" -j"$(nproc)" \
    >"$SCRATCH/build.log" 2>&1 || {
    echo "REGRESS seq: FAIL build (see $SCRATCH/build.log)"; exit 1; }
ELF=$ROOT/kld/build/seqtest/kld-seqtest.elf
[ -x "$ELF" ] || { echo "REGRESS seq: FAIL no $ELF"; exit 1; }
OUT=$(timeout 60 "$ELF" 2>&1)
if printf '%s\n' "$OUT" | tail -1 | grep -qE '[0-9]+/[0-9]+ PASS'; then
    echo "REGRESS seq: PASS"
    exit 0
fi
printf '%s\n' "$OUT" | tail -20 >&2
echo "REGRESS seq: FAIL tests"
exit 1

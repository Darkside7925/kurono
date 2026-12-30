#!/bin/bash
# core_probe - measure what an upstream Linux source file would cost if it were
# compiled UNMODIFIED into a KLD container, before any of it is wired into a
# family.
#
# It compiles each listed source with the exact kernel-context flags the
# Makefile uses for CORELIB objects (same headers, same KGEN snapshot, same
# -include chain), then classifies every symbol the new objects still need:
#
#   provided by the probe set   intra-set (one file calls another, as in-tree)
#   provided by the family      the family's existing core/emul objects
#   libc/compiler               resolved at link, not a gap
#   MISSING                     somebody must implement or import it
#
# That last list is the bottom-layer contract of the subsystem: the functions
# the DDE cores expect a small fixed emulation layer to supply.
#
# Usage: tools/core_probe.sh <family> <src> [<src> ...]
#   src is relative to the vendored tree, e.g. kernel/workqueue.c
# env: LINUX=<configured tree>   (default: ../third_party/linux-$(KVER))
#      PROBE_OUT=<dir>           (default: build/probe/<family>)
#
# The family is only used for its KGEN snapshot (config/<family>.config
# overlays) and for the provider set already built for it (build/<family>).
# Compile the family first (`make driver=<family> census`) so the provider
# columns are meaningful.
# end
set -u
FAMILY="${1:-}"; shift || true
if [ -z "$FAMILY" ] || [ $# -eq 0 ]; then
  echo "usage: tools/core_probe.sh <family> <src>..." >&2
  exit 2
fi
KLD=$(cd "$(dirname "$0")/.." && pwd)
KVER=$(cat "$KLD/KLD_KERNEL_VERSION")
LINUX=${LINUX:-$KLD/../third_party/linux-$KVER}
OUT=${PROBE_OUT:-$KLD/build/probe/$FAMILY}
FAMBUILD=$KLD/build/$FAMILY
MUSLCC=${MUSLCC:-musl-gcc}

[ -d "$LINUX/include/linux" ] || { echo "core_probe: no tree at $LINUX" >&2; exit 1; }

# per-family generated-header snapshot: same rule as the Makefile.
if [ -f "$KLD/config/$FAMILY.config" ]; then
  KGEN=$KLD/build/kgen-$FAMILY
else
  KGEN=$KLD/build/kgen
fi
[ -f "$KGEN/include/generated/autoconf.h" ] || {
  echo "core_probe: kgen snapshot missing for $FAMILY (run a build first)" >&2
  exit 1
}

INCS="-I$KLD/lx_emul -I$KLD/lx_emul/shim-include \
  -I$KGEN/arch/x86/include/generated -I$LINUX/arch/x86/include \
  -I$KGEN/include -I$LINUX/include \
  -I$LINUX/arch/x86/include/uapi -I$KGEN/arch/x86/include/generated/uapi \
  -I$LINUX/include/uapi -I$KGEN/include/generated/uapi"

# mirror kld/Makefile CFLAGS for kernel-context cores.
CFLAGS="-std=gnu11 -O2 -g -fno-strict-aliasing -fno-common \
  -ffreestanding -fno-stack-protector \
  -include $LINUX/include/linux/kconfig.h \
  -include $LINUX/include/linux/compiler_types.h \
  -include $KLD/lx_emul/kimpl/lx_undef.h \
  -Wno-unused -Wno-implicit-function-declaration \
  -Wno-builtin-declaration-mismatch -Wno-incompatible-pointer-types \
  -Wno-int-conversion -Wno-discarded-qualifiers \
  -D__KERNEL__ $([ "${PROBE_BUILTIN:-0}" = 1 ] || echo -DMODULE) \
  -DKBUILD_MODNAME=\"$FAMILY\" -DCONFIG_X86_64 -DCONFIG_64BIT \
  $INCS"

mkdir -p "$OUT"
objs=()
fails=0
for src in "$@"; do
  o="$OUT/${src%.c}.o"
  mkdir -p "$(dirname "$o")"
  base=$(basename "${src%.c}")
  mod=$(echo "${src%.c}" | tr '/-' '__')
  # kbuild adds -I$(src) for files whose Makefile sets CFLAGS_x.o := -I$(src)
  # (regmap's trace.h lives next to the source). It is harmless elsewhere.
  #
  srcdir=$(dirname "$src")
  ren=""
  [ "${PROBE_BUILTIN:-0}" = 1 ] || ren="-Dinit_module=probe_init_$mod -Dcleanup_module=probe_exit_$mod"
  if $MUSLCC $CFLAGS -I"$LINUX/$srcdir" -DKBUILD_BASENAME=\"$base\" -DKBUILD_MODFILE=\"${src%.c}\" \
        $ren -c -o "$o" "$LINUX/$src" 2>"$o.log"; then
    objs+=("$o")
    echo "  ok   $src"
  else
    fails=$((fails+1))
    echo "  FAIL $src: $(grep -m1 -E 'error:' "$o.log" | sed 's/^.*error: //')"
  fi
done
if [ ${#objs[@]} -eq 0 ]; then
  echo "core_probe: nothing compiled" >&2
  exit 1
fi

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

nm --undefined-only "${objs[@]}" 2>/dev/null | awk '$1=="U"{print $2}' | sort -u > "$TMP/need"
nm --defined-only "${objs[@]}" 2>/dev/null | awk '{print $3}' | sort -u > "$TMP/setdef"
FAM_OBJS=$(find "$FAMBUILD/core" "$FAMBUILD/emul" -name '*.o' 2>/dev/null | grep -v lx_stubs_gen)
if [ -n "$FAM_OBJS" ]; then
  nm --defined-only $FAM_OBJS 2>/dev/null | awk '{print $3}' | sort -u > "$TMP/famdef"
else
  : > "$TMP/famdef"
fi
printf '%s\n' memcpy memset memmove memcmp memchr strlen strcmp strncmp strcpy strncpy \
              strcat strchr strrchr strstr strnlen snprintf vsnprintf sprintf printf \
              puts malloc free calloc realloc abort exit _exit write read \
              __stack_chk_fail __stack_chk_guard __memcpy_chk __memset_chk \
              __udivdi3 __umoddi3 __divdi3 __moddi3 _GLOBAL_OFFSET_TABLE_ \
  | sort -u > "$TMP/libc"

comm -23 "$TMP/need" "$TMP/setdef" > "$TMP/x1"
comm -12 "$TMP/x1" "$TMP/libc" > "$TMP/bylibc"
comm -23 "$TMP/x1" "$TMP/libc" > "$TMP/x2"
comm -12 "$TMP/x2" "$TMP/famdef" > "$TMP/byfam"
comm -23 "$TMP/x2" "$TMP/famdef" > "$TMP/missing"
comm -12 "$TMP/need" "$TMP/setdef" > "$TMP/byintra"

n() { wc -l < "$1"; }
echo
echo "================ core probe: $FAMILY ================"
echo "  sources listed        : $#  (compiled ${#objs[@]}, failed $fails)"
echo "  undefined refs        : $(n "$TMP/need")"
echo "  resolved inside set   : $(n "$TMP/byintra")"
echo "  resolved by family    : $(n "$TMP/byfam")"
echo "  libc/compiler         : $(n "$TMP/bylibc")"
echo "  MISSING (bottom layer): $(n "$TMP/missing")"
echo
if [ -s "$TMP/missing" ]; then
  echo "--- MISSING, sorted (the bottom-layer contract) ---"
  sed 's/^/  /' "$TMP/missing"
fi
cp "$TMP/missing" "$OUT/missing.txt" 2>/dev/null || true
cp "$TMP/byfam"   "$OUT/by_family.txt" 2>/dev/null || true

#!/bin/bash
set -u
BUILD="${1:-build}"
ROOT=$(cd "$(dirname "$0")/../.." && pwd)

if [ ! -d "$BUILD" ]; then
  echo "symcensus: no build dir '$BUILD' - run make first" >&2
  exit 1
fi

DRV_OBJS=$(find "$BUILD/driver" -name '*.o' 2>/dev/null)
# imported upstream cores (unmodified linux .c files linked into the family)
CORE_OBJS=$(find "$BUILD/core" -name '*.o' 2>/dev/null || true)
# hand-written shim only: everything in emul except the generated stubs and lx_aux_fn_stubs. That
# object is a list of aborting LX_STUBs (noop_llseek, seq_read, handle_level_irq and more), so
# counting it as implemented would report an aborting stub as real coverage. Its symbols are counted
# with the stub set below instead.
EMUL_HAND=$(find "$BUILD/emul" -name '*.o' 2>/dev/null \
  | grep -v 'lx_stubs_gen' | grep -v 'lx_aux_fn_stubs' || true)

# The Makefile passes the exact link lists; see gen_stubs.sh for why globbing
# the append-only build dirs reports phantom stubs (a core object dropped from
# CORELIB_<family> keeps its .o). Globs remain the fallback for manual runs.
if [ -n "${KLD_DRV_OBJS:-}" ] || [ -n "${KLD_CORE_OBJS:-}" ] || \
   [ -n "${KLD_EMUL_OBJS:-}" ]; then
  DRV_OBJS="${KLD_DRV_OBJS:-}"
  CORE_OBJS="${KLD_CORE_OBJS:-}"
  EMUL_HAND="${KLD_EMUL_OBJS:-}"
fi

if [ -z "$DRV_OBJS" ]; then
  echo "symcensus: no driver objects in $BUILD/driver - nothing to census"
  exit 0
fi

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

# every symbol that is referenced but not defined, across all driver objects and the imported upstream
# core objects. The core objects count too, because gen_stubs.sh stubs what they reference. Leaving
# them out reports zero stubs for a family that still has some, such as net/ethernet/eth.o and
# lib/scatterlist.o in e1000e.
nm --undefined-only $DRV_OBJS 2>/dev/null \
  | awk '$1=="U"{print $2}' | sort -u > "$TMP/undef_drv"
if [ -n "$CORE_OBJS" ]; then
  nm --undefined-only $CORE_OBJS 2>/dev/null \
    | awk '$1=="U"{print $2}' | sort -u > "$TMP/undef_core"
else
  : > "$TMP/undef_core"
fi
sort -u "$TMP/undef_drv" "$TMP/undef_core" > "$TMP/undef"

# (1) the driver's own definitions - intra-driver, not external
nm --defined-only $DRV_OBJS 2>/dev/null | awk '{print $3}' | sort -u > "$TMP/drvdef"

# libc and compiler builtins. This list must match the exclusion list in
# gen_stubs.sh: a symbol that gen_stubs leaves out because musl provides it must not
# be reported MISSING here, or the census calls a family that links fine broken.
# sscanf, vsscanf, strsep and the strto* family resolve to musl at link time.
printf '%s\n' memcpy memset memmove memcmp memchr strlen strcmp strncmp strcpy strncpy \
              strcat strchr strrchr strstr strnlen snprintf vsnprintf sprintf printf \
              sscanf vsscanf strsep \
              strtol strtoul strtoll strtoull strtoimax strtoumax \
              puts malloc free calloc realloc abort exit _exit write read \
              __stack_chk_fail __stack_chk_guard __memcpy_chk __memset_chk \
              __udivdi3 __umoddi3 __divdi3 __moddi3 \
              _GLOBAL_OFFSET_TABLE_ \
  | sort -u > "$TMP/libc"

# symbols the imported upstream cores define
if [ -n "$CORE_OBJS" ]; then
  nm --defined-only $CORE_OBJS 2>/dev/null | awk '{print $3}' | sort -u > "$TMP/coredef"
else
  : > "$TMP/coredef"
fi

# a core-to-core reference (defined by one core object, needed only by core
# objects) is internal to the imported set, not an external dependency. only
# references the DRIVER makes stay in needed, so they can be counted as
# provided-by-core below.
comm -13 "$TMP/undef_drv" "$TMP/undef_core" > "$TMP/core_only"
comm -12 "$TMP/core_only" "$TMP/coredef"    > "$TMP/core_internal"

# true external surface = undefined, minus intra-driver, minus libc, minus
# core-to-core references
comm -23 "$TMP/undef" "$TMP/drvdef"       > "$TMP/x1"
comm -23 "$TMP/x1"    "$TMP/libc"         > "$TMP/x2"
comm -23 "$TMP/x2"    "$TMP/core_internal" > "$TMP/needed"

# (2) hand-written implementations only
if [ -n "$EMUL_HAND" ]; then
  nm --defined-only $EMUL_HAND 2>/dev/null | awk '{print $3}' | sort -u > "$TMP/handdef"
else
  : > "$TMP/handdef"
fi

# generated stubs
if [ -f "$BUILD/lx_stubs_gen.c" ]; then
  grep -oE 'LX_STUB\([A-Za-z0-9_]+\)' "$BUILD/lx_stubs_gen.c" 2>/dev/null \
    | sed 's/LX_STUB(//; s/)//' | sort -u > "$TMP/stubs"
else
  : > "$TMP/stubs"
fi
# the hand-written aborting stubs (lx_aux_fn_stubs.c): excluded from handdef
# above, so add them here or they fall through to MISSING ("will NOT link"),
# which they do not - they abort loudly, they do not fail to link.
AUXFN=$ROOT/kld/lx_emul/kimpl/lx_aux_fn_stubs.c
if [ -f "$AUXFN" ]; then
  grep -oE 'LX_STUB(_WEAK)?\([A-Za-z0-9_]+\)' "$AUXFN" 2>/dev/null \
    | sed -E 's/LX_STUB(_WEAK)?\(//; s/\)//' | sort -u >> "$TMP/stubs"
  sort -u "$TMP/stubs" -o "$TMP/stubs"
fi

comm -12 "$TMP/needed" "$TMP/coredef" > "$TMP/bycore"
comm -23 "$TMP/needed" "$TMP/coredef" > "$TMP/needed2"
comm -12 "$TMP/needed2" "$TMP/handdef" > "$TMP/impl"
comm -23 "$TMP/needed2" "$TMP/handdef" > "$TMP/rest"
comm -12 "$TMP/rest"   "$TMP/stubs"   > "$TMP/stubbed"
comm -23 "$TMP/rest"   "$TMP/stubs"   > "$TMP/missing"

NEED=$(wc -l < "$TMP/needed")
IMPL=$(wc -l < "$TMP/impl")
CORE=$(wc -l < "$TMP/bycore")
STUB=$(wc -l < "$TMP/stubbed")
MISS=$(wc -l < "$TMP/missing")

# a generated stub must never stand in for DATA, such as the _ctype class. Classify each stubbed
# symbol by where the objects reference it, not only by the relocation type. A direct call (PLT32)
# means it is a function. A reference from an executable section means the code reads the symbol's
# value or passes on its address, and a function stub would corrupt that.
objdump -r $DRV_OBJS $CORE_OBJS 2>/dev/null | awk '
  /^RELOCATION RECORDS FOR \[/ { sec = $4; gsub(/[\[\]:]/, "", sec); next }
  /^[^ \t].*\.o:/ { sec = ""; next }
  NF >= 3 && $2 ~ /^R_X86_64_/ {
    s = $3; sub(/[-+]0x[0-9a-f]+$/, "", s)
    print s "\t" $2 "\t" sec
  }
' > "$TMP/relmap"
awk -F'\t' '$2 ~ /PLT32/ { print $1 }' "$TMP/relmap" | sort -u > "$TMP/rels_call"
awk -F'\t' '$3 ~ /^\.(text|init\.text|exit\.text|ref\.text)(\.|$)/ { print $1 }' \
  "$TMP/relmap" | sort -u > "$TMP/rels_text"
# stubbed, not called anywhere, and referenced from executable code
comm -23 "$TMP/stubbed"   "$TMP/rels_call" > "$TMP/notcall"
comm -12 "$TMP/notcall"   "$TMP/rels_text" > "$TMP/stubdata"
STUBDATA=$(wc -l < "$TMP/stubdata")

echo "======================================================"
echo " KLD symbol census"
echo "======================================================"
echo "  external symbols needed : $NEED"
echo "  IMPLEMENTED (shim, real): $IMPL"
echo "  IMPORTED CORE (upstream): $CORE"
echo "  STUBBED (aborts)        : $STUB   <- phase 2 work queue"
echo "  STUBBED AS DATA (read)  : $STUBDATA   <- data read in code behind a function stub"
AUXDIR=$ROOT/kld/lx_emul/kimpl
AUXFN=$(grep -c '^LX_STUB(' "$AUXDIR/lx_aux_fn_stubs.c" 2>/dev/null || echo 0)
AUXDATA=$(grep -cE '^(struct list_head|int acpi_disabled|DEFINE_MUTEX|struct irq_chip|struct flow_dissector|const struct fwnode_operations|const struct kernel_param_ops|const struct kobj_ns_type_operations|struct static_call_key)' "$AUXDIR/lx_aux_providers.c" 2>/dev/null || echo 0)
echo "  address-taken fn stubs  : $AUXFN   <- address stored, prints if called"
echo "  typed data providers    : $AUXDATA (poison 0)"
echo "  MISSING (no provider)   : $MISS   <- will NOT link"
if [ "$NEED" -gt 0 ]; then
  echo "  real coverage           : $(( (IMPL + CORE) * 100 / NEED ))%"
fi
echo

if [ "$STUBDATA" -gt 0 ]; then
  echo "  stubbed, referenced from code but never called (read as data -> must become real):"
  sed 's/^/    /' "$TMP/stubdata"
  echo
fi

if [ "$MISS" -gt 0 ]; then
  echo "--- MISSING (link will fail) ---"
  cat "$TMP/missing"
  echo
fi

# the work queue, most referenced first. A symbol pulled in from many call sites is
# usually a core primitive, so it unblocks the most driver code for the work it
# costs.
if [ "$STUB" -gt 0 ]; then
  echo "--- STUBBED, by reference count (implement from the top) ---"
  # count driver AND core references: a stub a core object needs (the original
  # blind spot) belongs in this queue just as much.
  nm --undefined-only $DRV_OBJS $CORE_OBJS 2>/dev/null | awk '$1=="U"{print $2}' \
    | grep -Fxf "$TMP/stubbed" 2>/dev/null \
    | sort | uniq -c | sort -rn | head -40
fi

# machine-readable for CI
cp "$TMP/missing" "$BUILD/census_missing.txt" 2>/dev/null || true
cp "$TMP/stubbed" "$BUILD/census_stubbed.txt" 2>/dev/null || true
cp "$TMP/impl"    "$BUILD/census_impl.txt"    2>/dev/null || true
cp "$TMP/bycore"  "$BUILD/census_core.txt"    2>/dev/null || true
cp "$TMP/needed"  "$BUILD/census_needed.txt"  2>/dev/null || true
# data-referenced stubs (a generated function stub standing in for data): the
# census_all report needs this list per driver, it is the corrupting class.
cp "$TMP/stubdata" "$BUILD/census_stubdata.txt" 2>/dev/null || true

# CI rule from the doc: fail the build when a symbol is MISSING (unprovided),
# not merely when it is hit at runtime. STUBBED is expected - that is the queue.
if [ "${KLD_CENSUS_STRICT:-0}" = "1" ] && [ "$MISS" -gt 0 ]; then
  echo "symcensus: FAIL - $MISS unprovided symbols (KLD_CENSUS_STRICT=1)" >&2
  exit 1
fi
exit 0

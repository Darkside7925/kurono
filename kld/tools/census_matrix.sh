#!/bin/bash
# census_matrix - build the census for a list of drivers and write ONE table.
#
# For each driver it runs `make driver=X census` in kld/ (the same command a
# developer runs by hand), parses the numbers symcensus prints and appends one
# row. The table answers "which upstream drivers are close": a driver with few
# STUBBED symbols and none MISSING links and mostly runs; one that fails to
# compile, or has many MISSING, is far.
#
#   kld/tools/census_matrix.sh                       # drivers from kld/census_drivers.txt
#   kld/tools/census_matrix.sh e1000e iwlwifi igb    # an explicit list
#   OUT=/tmp/census.md JOBS=12 kld/tools/census_matrix.sh
#
# env:
#   OUT     table path (default kld/build/census_matrix.md; also printed)
#   LIST    driver list file (default kld/census_drivers.txt; "name  # note")
#   JOBS    make -j (default: nproc)
#   LINUX   the pinned linux tree, passed through to make (default: the
#           Makefile's own ../third_party/linux-$KVER)
#   KEEP=1  keep each driver's build dir (default: remove the objects of a
#           driver that was NOT already built before this run, to save disk)
#
# Columns: driver | build | needed | real | stubbed | missing | coverage | note
#   build    ok / FAIL(compile) / unknown(no Makefile entry) / timeout
#   needed   external symbols the driver references (minus its own and libc)
#   real     provided by hand-written lx_emul or an imported upstream core
#   stubbed  provided only by an aborting generated stub: the work queue
#   missing  nobody provides it: the container will not link
#   coverage (real) / needed
# A row is "close" when build=ok, missing=0 and stubbed is small; the footer
# sorts the ok rows by stubbed count.
#
# Exit status is 0 unless the script itself cannot run; a failing driver is a
# row, not an error.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
KLD=$(cd "$HERE/.." && pwd)
OUT=${OUT:-$KLD/build/census_matrix.md}
LIST=${LIST:-$KLD/census_drivers.txt}
JOBS=${JOBS:-$(nproc)}
KEEP=${KEEP:-0}
TMO=${TMO:-1500}

mkdir -p "$(dirname "$OUT")"
TMPD=$(mktemp -d)
trap 'rm -rf "$TMPD"' EXIT

declare -a NAMES NOTES
if [ "$#" -gt 0 ]; then
  for d in "$@"; do NAMES+=("$d"); NOTES+=(""); done
elif [ -f "$LIST" ]; then
  while IFS= read -r line; do
    line=${line%%$'\r'}
    case "$line" in ''|'#'*) continue ;; esac
    name=${line%%[[:space:]#]*}
    note=""
    case "$line" in *'#'*) note=${line#*#}; note=${note# } ;; esac
    NAMES+=("$name"); NOTES+=("$note")
  done < "$LIST"
else
  echo "census_matrix: no drivers given and no $LIST" >&2
  exit 2
fi

LINUX_ARG=()
[ -n "${LINUX:-}" ] && LINUX_ARG=("LINUX=$LINUX")

# the Makefile knows a driver by DRVDIR_<name> or DRVSRCS_<name> (or a TEST_
# family); anything else would make it stop with "unknown driver".
known() {
  grep -Eq "^(DRVDIR|DRVSRCS|TEST)_$1[[:space:]]*[:+]?=" "$KLD/Makefile"
}

num() {  # num <label regex> <file>: the number after the colon of a census line
  sed -n "s/^[[:space:]]*$1[^:]*:[[:space:]]*\([0-9]*\).*/\1/p" "$2" | head -1
}

ROWS="$TMPD/rows"
: > "$ROWS"
ts=$(date '+%Y-%m-%d %H:%M')

for i in "${!NAMES[@]}"; do
  d=${NAMES[$i]}
  note=${NOTES[$i]}
  log="$TMPD/$d.log"
  status="ok"; needed="-"; real="-"; stub="-"; miss="-"; cov="-"

  if ! known "$d"; then
    status="unknown(no Makefile entry)"
    printf '| %s | %s | - | - | - | - | - | %s |\n' "$d" "$status" "$note" >> "$ROWS"
    echo "census_matrix: $d: $status" >&2
    continue
  fi

  prebuilt=0
  [ -d "$KLD/build/$d/driver" ] && prebuilt=1
  echo "census_matrix: $d ..." >&2
  ( cd "$KLD" && timeout "$TMO" make driver="$d" -j"$JOBS" "${LINUX_ARG[@]}" census ) > "$log" 2>&1
  rc=$?
  if [ $rc -eq 124 ]; then
    status="timeout"
  elif ! grep -q 'external symbols needed' "$log"; then
    nerr=$(grep -c ' error:' "$log")
    if [ "$nerr" -eq 0 ] && grep -q 'MISSING DATA symbol' "$log"; then
      # compiles, but the shim has no real provider for symbols the driver
      # stores as pointers (ethtool/ndo tables): gen_stubs refuses to fake them.
      nd=$(grep -c 'MISSING DATA symbol' "$log")
      status="BLOCKED(${nd} fn-pointer symbols need providers)"
      first=$(grep 'MISSING DATA symbol' "$log" | sed "s/.*DATA symbol '\([A-Za-z0-9_]*\)'.*/\1/" | head -3 | paste -sd, -)
      note="${note:+$note; }needs: $first"
    elif [ "$nerr" -eq 0 ]; then
      status="FAIL(make, see build/census_$d.log)"
    else
      status="FAIL(compile, ${nerr} errors)"
      first=$(grep -m1 ' error:' "$log" | sed 's/^.*\/linux-[0-9.]*\///; s/|/\\|/g' | cut -c1-90)
      [ -n "$first" ] && note="${note:+$note; }first: $first"
    fi
  else
    needed=$(num 'external symbols needed' "$log")
    real=$(num 'IMPLEMENTED' "$log")
    core=$(num 'IMPORTED CORE' "$log")
    [ -n "$core" ] && real=$(( ${real:-0} + core ))
    stub=$(num 'STUBBED (aborts)' "$log")
    miss=$(num 'MISSING' "$log")
    cov=$(sed -n 's/^[[:space:]]*real coverage[^:]*:[[:space:]]*\([0-9]*\)%.*/\1/p' "$log" | head -1)
    [ -n "$cov" ] && cov="${cov}%"
  fi
  printf '| %s | %s | %s | %s | %s | %s | %s | %s |\n' \
    "$d" "$status" "$needed" "$real" "$stub" "$miss" "$cov" "$note" >> "$ROWS"
  cp "$log" "$KLD/build/census_$d.log" 2>/dev/null || true
  if [ "$KEEP" != "1" ] && [ "$prebuilt" = "0" ]; then
    rm -rf "$KLD/build/$d"
  fi
done

{
  echo "# KLD census matrix ($ts)"
  echo
  echo "Pinned tree: $(cat "$KLD/KLD_KERNEL_VERSION"). Command per row: \`make driver=X census\` in kld/."
  echo
  echo "| driver | build | needed | real | stubbed | missing | coverage | note |"
  echo "|---|---|---|---|---|---|---|---|"
  cat "$ROWS"
  echo
  echo "## Closest (build ok, nothing missing, fewest stubbed first)"
  echo
  grep '| ok |' "$ROWS" | awk -F'|' '{st=$6; mi=$7; nm=$2; nd=$4; gsub(/ /,"",st); gsub(/ /,"",mi); gsub(/ /,"",nm); gsub(/ /,"",nd); if (mi=="0") print st"\t"nm"\t"nd}' \
    | sort -n | awk -F'\t' '{printf "- %s: %s stubbed of %s needed\n", $2, $1, $3}'
} > "$OUT"
cat "$OUT"
# end

#!/bin/bash
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
SRC=$ROOT/src
T=${TMPDIR:-/tmp}/ext4diff.$$
BIN=$T/ext4host
SEED=${1:-12345}

fail() { echo "EXT4DIFF: FAIL $*"; exit 1; }
ok()   { echo "  PASS $*"; }

command -v g++      >/dev/null || fail "g++ missing"
command -v mkfs.ext4 >/dev/null || fail "mkfs.ext4 missing"
command -v e2fsck   >/dev/null || fail "e2fsck missing"
mkdir -p "$T" || fail "mkdir $T"
trap 'rm -rf "$T"' EXIT

echo "== build"
g++ -std=c++17 -ffreestanding -O2 -Wall -Wextra -fno-exceptions -fno-rtti \
    -mno-red-zone -I "$SRC" -c "$SRC/linux/ext4.cpp" -o "$T/ext4.o" || fail "compile ext4.cpp"
g++ -std=c++17 -ffreestanding -O2 -Wall -Wextra -fno-exceptions -fno-rtti \
    -I "$SRC" -c "$HERE/stubs.cpp" -o "$T/stubs.o" || fail "compile stubs"
g++ -std=c++17 -O2 -Wall -Wextra -fno-exceptions -fno-rtti \
    -I "$SRC" -c "$HERE/ext4host.cpp" -o "$T/ext4host.o" || fail "compile ext4host"
g++ "$T/ext4host.o" "$T/ext4.o" "$T/stubs.o" -o "$BIN" -lpthread || fail "link"
ok "build"

# two images, same size, same mkfs arguments -> same starting bytes apart from the uuid,
# which the driver does not touch. (a uuid difference does not reach the tree dump.)
for m in A B; do
    truncate -s 256M "$T/$m.img" || fail "truncate $m"
    mkfs.ext4 -q -F ${MKFS_ARGS:-} "$T/$m.img" || fail "mkfs $m"
done

echo "== ops A (object locks), seed=$SEED"
"$BIN" ops "$T/A.img" "$SEED" > "$T/A.out" 2>&1 || { cat "$T/A.out"; fail "ops A"; }
e2fsck -fn "$T/A.img" > "$T/A.fsck" 2>&1 || { cat "$T/A.fsck"; fail "e2fsck A"; }
grep -q '^EXT4HOST: PASS' "$T/A.out" || { cat "$T/A.out"; fail "ops A not PASS"; }
ok "A clean + PASS"

echo "== ops B (kurono.ext4.mc=global), seed=$SEED"
EXT4HOST_CMDLINE='kurono.ext4.mc=global' "$BIN" ops "$T/B.img" "$SEED" > "$T/B.out" 2>&1 \
    || { cat "$T/B.out"; fail "ops B"; }
e2fsck -fn "$T/B.img" > "$T/B.fsck" 2>&1 || { cat "$T/B.fsck"; fail "e2fsck B"; }
grep -q '^EXT4HOST: PASS' "$T/B.out" || { cat "$T/B.out"; fail "ops B not PASS"; }
ok "B clean + PASS"

# the tree dump: the "== ops tree" section onward, the D/F lines only (paths + digests). the
# banner and the ok/FAIL lines above it are per-run and not part of the comparison.
sed -n '/^== ops tree/,$p' "$T/A.out" | grep -E '^  [FD] ' > "$T/A.tree"
sed -n '/^== ops tree/,$p' "$T/B.out" | grep -E '^  [FD] ' > "$T/B.tree"
[ -s "$T/A.tree" ] || { cat "$T/A.out"; fail "empty tree dump A"; }

echo "== compare"
if ! diff -u "$T/A.tree" "$T/B.tree" > "$T/tree.diff"; then
    cat "$T/tree.diff"
    echo "EXT4DIFF: the two lock modes left DIFFERENT trees (seed $SEED)"
    echo "  images kept in $T for inspection"   # trap removes them; copy first if needed
    trap - EXIT
    exit 1
fi
n=$(wc -l < "$T/A.tree")
ok "identical trees ($n lines: files + dirs)"

# also A/B the concurrent namespace workload's correctness (not just the serial log), both modes.
echo "== opsscale A/B (4 threads)"
"$BIN" opsscale "$T/A.img" 4 > "$T/A.sc" 2>&1 || { cat "$T/A.sc"; fail "opsscale A"; }
e2fsck -fn "$T/A.img" > "$T/A.fsck2" 2>&1 || { cat "$T/A.fsck2"; fail "e2fsck A after opsscale"; }
EXT4HOST_CMDLINE='kurono.ext4.mc=global' "$BIN" opsscale "$T/B.img" 4 > "$T/B.sc" 2>&1 \
    || { cat "$T/B.sc"; fail "opsscale B"; }
e2fsck -fn "$T/B.img" > "$T/B.fsck2" 2>&1 || { cat "$T/B.fsck2"; fail "e2fsck B after opsscale"; }
grep -E '^  \.\.' "$T/A.sc"
grep -E '^  \.\.' "$T/B.sc"
ok "opsscale both modes clean"

# the namespace stress under both modes: same-dir creates + cross-dir renames + verified bytes.
echo "== nsstress A/B (8 threads x 60)"
"$BIN" nsstress "$T/A.img" 8 60 > "$T/A.ns" 2>&1 || { cat "$T/A.ns"; fail "nsstress A"; }
e2fsck -fn "$T/A.img" > "$T/A.fsck3" 2>&1 || { cat "$T/A.fsck3"; fail "e2fsck A after nsstress"; }
EXT4HOST_CMDLINE='kurono.ext4.mc=global' "$BIN" nsstress "$T/B.img" 8 60 > "$T/B.ns" 2>&1 \
    || { cat "$T/B.ns"; fail "nsstress B"; }
e2fsck -fn "$T/B.img" > "$T/B.fsck3" 2>&1 || { cat "$T/B.fsck3"; fail "e2fsck B after nsstress"; }
grep -q '^EXT4HOST: PASS' "$T/A.ns" || { cat "$T/A.ns"; fail "nsstress A not PASS"; }
grep -q '^EXT4HOST: PASS' "$T/B.ns" || { cat "$T/B.ns"; fail "nsstress B not PASS"; }
grep -E '^  \.\.' "$T/A.ns"
grep -E '^  \.\.' "$T/B.ns"
ok "nsstress both modes clean"

# the kernel ext4test's tree + mix shapes under both modes (correctness, e2fsck).
echo "== tree + mix A/B (8 threads)"
"$BIN" tree "$T/A.img" 8 60 > "$T/A.tr" 2>&1 || { cat "$T/A.tr"; fail "tree A"; }
e2fsck -fn "$T/A.img" > "$T/A.fsck4" 2>&1 || { cat "$T/A.fsck4"; fail "e2fsck A after tree"; }
"$BIN" mix "$T/A.img" 8 100 > "$T/A.mx" 2>&1 || { cat "$T/A.mx"; fail "mix A"; }
e2fsck -fn "$T/A.img" > "$T/A.fsck5" 2>&1 || { cat "$T/A.fsck5"; fail "e2fsck A after mix"; }
EXT4HOST_CMDLINE='kurono.ext4.mc=global' "$BIN" tree "$T/B.img" 8 60 > "$T/B.tr" 2>&1 \
    || { cat "$T/B.tr"; fail "tree B"; }
e2fsck -fn "$T/B.img" > "$T/B.fsck4" 2>&1 || { cat "$T/B.fsck4"; fail "e2fsck B after tree"; }
EXT4HOST_CMDLINE='kurono.ext4.mc=global' "$BIN" mix "$T/B.img" 8 100 > "$T/B.mx" 2>&1 \
    || { cat "$T/B.mx"; fail "mix B"; }
e2fsck -fn "$T/B.img" > "$T/B.fsck5" 2>&1 || { cat "$T/B.fsck5"; fail "e2fsck B after mix"; }
grep -q '^EXT4HOST: PASS' "$T/A.tr" && grep -q '^EXT4HOST: PASS' "$T/A.mx" \
    || { cat "$T/A.tr" "$T/A.mx"; fail "tree/mix A not PASS"; }
grep -q '^EXT4HOST: PASS' "$T/B.tr" && grep -q '^EXT4HOST: PASS' "$T/B.mx" \
    || { cat "$T/B.tr" "$T/B.mx"; fail "tree/mix B not PASS"; }
ok "tree + mix both modes clean"

echo "EXT4DIFF: ALL PASS (seed $SEED, $n tree lines identical)"

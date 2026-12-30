#!/bin/bash
# host test for Kurono's OWN ext4 driver (src/linux/ext4.cpp), judged by e2fsck.
#
#   tools/ext4host/run.sh [IMAGE]
#
# The driver is linked into a host binary (ext4host = the real ext4.cpp + small
# stand-ins for the kernel services it calls), so a write-path change can be
# checked in seconds instead of a QEMU boot. e2fsck -fn is the verdict: the
# driver must leave a filesystem my Linux would accept.
#
# Needs g++ and e2fsprogs. Everything lives in $TMPDIR (default /tmp).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
SRC=$ROOT/src
T=${TMPDIR:-/tmp}/ext4host.$$
BIN=$T/ext4host
IMG=${1:-$T/ext4host.img}

fail() { echo "EXT4HOST: FAIL $*"; rm -rf "$T"; exit 1; }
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
g++ "$T/ext4host.o" "$T/ext4.o" "$T/stubs.o" -o "$BIN" || fail "link"
# Kurono runs the global constructors mid-boot, after an early mount. A static constructor in
# ext4.o would re-initialise live volumes, so the driver must have none.
if objdump -h "$T/ext4.o" | grep -q "init_array\|\.ctors"; then
    objdump -dr "$T/ext4.o" | grep -A3 "_GLOBAL__sub_I" | head -8
    fail "ext4.o has a static constructor (.init_array): it would wipe volumes mounted before RunGlobalConstructors"
fi
ok "build"

echo "== mkfs.ext4 $IMG (Debian 13 default features${MKFS_ARGS:+; $MKFS_ARGS})"
rm -f "$IMG"
truncate -s 256M "$IMG" || fail "truncate"
mkfs.ext4 -q -F ${MKFS_ARGS:-} "$IMG" || fail "mkfs"
e2fsck -fn "$IMG" >/dev/null 2>&1 || fail "e2fsck after mkfs"
ok "mkfs"

echo "== fill"
"$BIN" fill "$IMG" || fail "fill (driver call failed)"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after fill"
ok "fill + e2fsck clean"

echo "== check (read back through the driver)"
"$BIN" check "$IMG" || fail "check (read-back mismatch)"
ok "check"

echo "== meta (mkdir/rename/unlink/rmdir, no file data: checksums only)"
"$BIN" meta "$IMG" || fail "meta"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after meta"
ok "meta + e2fsck clean"

echo "== frag (non-adjacent writes: grows the extent tree to a leaf block)"
"$BIN" frag "$IMG" || fail "frag"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after frag"
ok "frag + e2fsck clean"

echo "== deep (more scattered extents than the inline root can index: depth 2)"
"$BIN" deep "$IMG" || fail "deep"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after deep"
ok "deep + e2fsck clean"

# deep3: goes past one full index node. At 1 KiB an index node holds 84 leaves and the inline root
# holds 4 index nodes, so more than 4*84*84 non-mergeable extents force an index node split and then a
# depth-3 root. It writes those extents (holes between them, so no two merge), reads every one back,
# and e2fsck checks the depth-3 tree.
echo "== deep3 (extent index-node split + depth-3 root)"
"$BIN" deep3 "$IMG" || fail "deep3"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after deep3"
ok "deep3 + e2fsck clean"

# deepfault and deepfault3 check that a deep split is all or nothing when space runs out. The prep
# phase grows a file until the next extent insert must split a full leaf and a full index node (2
# blocks), or also grow a full root (3 blocks). For every block allocation that insert performs, a
# fresh copy of the image gets an ENOSPC at exactly that point.
deepfault_points() {
    name=$1 chain=$2
    BASE=$T/$name.base.img
    cp --sparse=always "$IMG" "$BASE"
    echo "== $name (chain >=$chain: prep, then one ENOSPC point per fresh image + e2fsck)"
    if ! PREP=$("$BIN" deepfaultprep "$BASE" "$chain"); then echo "$PREP"; fail "$name prep"; fi
    if echo "$PREP" | grep -q "^SKIP=1"; then ok "$name skipped (needs 1 KiB)"; return; fi
    need=$(echo "$PREP" | sed -n 's/^NEED=//p')
    [ -n "$need" ] || { echo "$PREP"; fail "$name prep printed no NEED"; }
    e2fsck -fn "$BASE" >/dev/null || fail "e2fsck is not clean after $name prep"
    k=1
    while [ "$k" -le "$need" ]; do
        KIMG=$T/$name.k.img
        cp --sparse=always "$BASE" "$KIMG"
        if ! ST=$( "$BIN" deepfaultstep "$KIMG" "$k" 0 ); then echo "$ST"; fail "$name k=$k"; fi
        e2fsck -fn "$KIMG" >/dev/null || fail "$name: e2fsck not clean after ENOSPC at k=$k"
        k=$((k + 1))
    done
    DIMG=$T/$name.done.img
    cp --sparse=always "$BASE" "$DIMG"
    if ! ST=$( "$BIN" deepfaultstep "$DIMG" "$((need + 1))" 1 ); then echo "$ST"; fail "$name completed"; fi
    e2fsck -fn "$DIMG" >/dev/null || fail "$name: e2fsck not clean after the completed insert"
    ok "$name: e2fsck clean after each of $need ENOSPC points + the completed insert"
}
deepfault_points deepfault 2
deepfault_points deepfault3 3

# deepfaultlazy: the SAME fault sweep with kurono.ext4.lazysplit=1, the OLD lazy ordering (each
# split helper allocates its sibling mid-chain). The phase REQUIRES some injected ENOSPC to corrupt
# the tree - if it does not, the fault test above would be toothless. So this is the A/B: the fix
# passes the sweep, the old ordering provably fails it.
DFLIMG=$T/deepfaultlazy.img
cp --sparse=always "$IMG" "$DFLIMG"
echo "== deepfaultlazy (A/B: the old lazy allocation must corrupt under the same sweep)"
DFLOUT=$(EXT4HOST_CMDLINE='kurono.ext4.lazysplit=1' "$BIN" deepfaultlazy "$DFLIMG") \
    || { echo "$DFLOUT"; fail "deepfaultlazy (the fault test does not bite)"; }
echo "$DFLOUT" | grep -q "skipped" && ok "deepfaultlazy skipped (needs 1 KiB)" \
    || ok "deepfaultlazy + the fault test provably bites"

echo "== bigdir (one directory past the inline extent root)"
"$BIN" bigdir "$IMG" || fail "bigdir"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after bigdir"
ok "bigdir + e2fsck clean"

echo "== filler (40 MB, allocates past group 0: clears BLOCK_UNINIT)"
"$BIN" filler "$IMG" || fail "filler"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after filler"
ok "filler + e2fsck clean"

# roread: the explicit read-only mount (Ext4::MountRo). The driver gets NO write callback, so for
# the whole session it cannot write: no journal replay, no in-use marker, no atime, no orphan
# cleanup. The phase reads every byte of every file in the tree four times and tries every
# mutator; the verdict here is external - the image is opened O_RDONLY and its md5 must be
# identical before and after. This is the "safe to browse a real Linux partition" contract.
echo "== roread (explicit read-only mount: whole tree x4; image must be byte-identical)"
RO_BEFORE=$(md5sum < "$IMG")
"$BIN" roread "$IMG" || fail "roread"
RO_AFTER=$(md5sum < "$IMG")
[ "$RO_BEFORE" = "$RO_AFTER" ] || fail "roread CHANGED the image (a read-only mount issued a write)"
ok "roread + image byte-identical"

# rorefuse: a volume whose journal still needs recovery must be REFUSED by an explicit read-only
# mount - replaying the log is a write, and reading it unreplayed is not a trustworthy picture.
# Set NEEDS_RECOVERY (and clear VALID_FS) on a copy with a raw superblock edit, then require
# MountRo to return EROFS and the copy to come back byte-identical.
echo "== rorefuse (needs_recovery volume refused read-only; image untouched)"
ROIMG=$T/rorecover.img
cp --sparse=always "$IMG" "$ROIMG"
"$BIN" setrecover "$ROIMG" || fail "setrecover"
# RECOVER over an EMPTY log is only "the last session did not unmount": everything is in place, so it
# must be readable. a log with a start is what needs the replay.
"$BIN" roread "$ROIMG" > /dev/null || fail "read-only mount refused RECOVER with an empty journal"
JB=$(debugfs -R "bmap <8> 0" "$IMG" 2>/dev/null); RBS=$(dumpe2fs -h "$IMG" 2>/dev/null | awk '/^Block size/{print $3}')
printf '\0\0\0\1' | dd of="$ROIMG" bs=1 seek=$((JB * RBS + 28)) conv=notrunc status=none || fail "live log mark"
RR_BEFORE=$(md5sum < "$ROIMG")
"$BIN" rorefuse "$ROIMG" || fail "rorefuse (an explicit read-only mount accepted a needs_recovery volume)"
RR_AFTER=$(md5sum < "$ROIMG")
[ "$RR_BEFORE" = "$RR_AFTER" ] || fail "rorefuse changed the image"
ok "rorefuse + refused + image byte-identical"

echo "== clean (remove everything the fill phase made)"
"$BIN" clean "$IMG" || fail "clean"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after clean"
ok "clean + e2fsck clean"

# perf: not a pass/fail criterion for correctness, but it exercises the same
# create/random-read workload as the kernel benchmark and prints the block-layer
# call counts, so a cache regression is visible in a 2 s host run.
echo "== perf (512 small creates + 2000 random reads)"
"$BIN" perf "$IMG" || fail "perf"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after perf"
ok "perf + e2fsck clean"

# crash consistency (DESIGN-multicore.md §9.4). This driver writes metadata without a journal, so the
# only crash signal it can leave is the superblock's in-use bit. Mount clears s_state bit 0 and
# Unmount sets it. Mutate and _exit without unmounting.
echo "== crashimg (mutate, _exit with no unmount)"
CRASH_FS=$T/crash.img
cp --sparse=always "$IMG" "$CRASH_FS"
"$BIN" crashimg "$CRASH_FS" || fail "crashimg"
if dumpe2fs -h "$CRASH_FS" 2>/dev/null | grep -qiE "Filesystem state: +clean$"; then
    fail "volume still claims 'clean' after a crash (in-use bit was never cleared)"
fi
STATE_BEFORE=$(md5sum < "$CRASH_FS")
e2fsck -fn "$CRASH_FS" || fail "e2fsck is not clean after the crash (write-back ordering broke)"
ok "crashimg + marked unclean + e2fsck clean"
echo "== unclean (remount must refuse to write a crash-marked volume)"
"$BIN" unclean "$CRASH_FS" || fail "unclean (driver mounted a crash-marked volume read-write)"
[ "$(md5sum < "$CRASH_FS")" = "$STATE_BEFORE" ] || fail "the refused mount still changed the image"
ok "unclean + refused read-write + image untouched"

# rocrash: the explicit read-only mount must also read a volume that was merely NOT cleanly
# unmounted (VALID_FS clear, empty log - e.g. a power cut on this write-back driver). There is
# nothing to replay, so MountRo allows it, and it must still write nothing: the md5 is unchanged.
# (the crash image was produced by the crashimg step above.)
echo "== rocrash (MountRo reads a crash-marked volume read-only; image byte-identical)"
RC_BEFORE=$(md5sum < "$CRASH_FS")
"$BIN" roread "$CRASH_FS" || fail "rocrash"
[ "$(md5sum < "$CRASH_FS")" = "$RC_BEFORE" ] || fail "rocrash changed the image"
ok "rocrash + read-only on an unclean volume + image byte-identical"

# jbdlog: the transaction layer's write-ahead engine (DESIGN-multicore.md §6). the engine stages
# the NEW image of two blocks into one jbd2 transaction; this proves the three commit boundaries
# with the two REAL recoverers - lwext4's ext4_recover (the driver's own mount path, built here from
# the vendored tree) and e2fsck -E journal_only (my Linux). A crash AFTER the commit
# record must replay the images onto their final blocks; a crash BEFORE it (descriptor+data, no
# commit record) must be scanned and REFUSED (the commit record is the commit point); the clean
# end state must leave the log empty and e2fsck-clean.
echo "== jbdlog (jbd2 write-ahead engine: commit boundary, both real recoverers)"
LWBIN=$T/lwtest
gcc -O2 -std=gnu11 -I"$ROOT/src/third_party/lwext4/include" -DCONFIG_USE_DEFAULT_CFG=1 \
    "$ROOT/tools/lwext4/test/lwtest.c" "$ROOT"/src/third_party/lwext4/src/*.c -o "$LWBIN" \
    || fail "build lwtest (the lwext4 recoverer)"
JIMG=$T/jbd.img
truncate -s 64M "$JIMG" || fail "truncate jbd img"   # small + fast: the engine only needs geometry
mkfs.ext4 -q -F "$JIMG" || fail "mkfs jbd img"
J0=$T/jbd.orig; cp --sparse=always "$JIMG" "$J0"
# the phase prints the two target lbas; read them from its output
JOUT=$T/jbd.out
"$BIN" jbdlog "$JIMG" full > "$JOUT" 2>&1 || { cat "$JOUT"; fail "jbdlog full"; }
LBA_A=$(sed -n 's/^  jbd lbas: \([0-9]*\) \([0-9]*\) .*/\1/p' "$JOUT")
LBA_B=$(sed -n 's/^  jbd lbas: \([0-9]*\) \([0-9]*\) .*/\2/p' "$JOUT")
[ -n "$LBA_A" ] && [ -n "$LBA_B" ] || { cat "$JOUT"; fail "no jbd lbas in output"; }
JBS=$(sed -n 's/^  jbd lbas: [0-9]* [0-9]* bs \([0-9]*\).*/\1/p' "$JOUT")
blk8() { dd if="$1" bs="$JBS" skip="$2" count=1 2>/dev/null | head -c 7; }
# full: clean end state - log empty (start 0), no recovery needed, images checkpointed, e2fsck clean
grep -qiE "Filesystem state: +clean$" <(dumpe2fs -h "$JIMG" 2>/dev/null) || fail "jbdlog full: not clean"
dumpe2fs -h "$JIMG" 2>/dev/null | grep -qi "Journal start: *0" || fail "jbdlog full: log not empty"
[ "$(blk8 "$JIMG" "$LBA_A")" = "JBDLOG" ] || fail "jbdlog full: block A not checkpointed"
e2fsck -fn "$JIMG" >/dev/null 2>&1 || fail "jbdlog full: e2fsck not clean"
ok "jbdlog full + clean end state + e2fsck clean"
# commit: crash after the commit record, before checkpoint. the final blocks must still be OLD
# (never half-applied); a real recoverer must then write the staged images to them.
for mode in commit noatom; do
    cp --sparse=always "$J0" "$JIMG"
    "$BIN" jbdlog "$JIMG" "$mode" > "$JOUT" 2>&1 || { cat "$JOUT"; fail "jbdlog $mode"; }
    [ "$(blk8 "$JIMG" "$LBA_A")" != "JBDLOG" ] || fail "jbdlog $mode: block written before checkpoint"
    for r in lw e2; do
        cp --sparse=always "$JIMG" "$T/jbd.$r.img"
        if [ "$r" = lw ]; then
            "$LWBIN" recover "$T/jbd.$r.img" >/dev/null 2>&1 || fail "jbdlog $mode: lwext4 recover failed"
        else
            e2fsck -E journal_only -fy "$T/jbd.$r.img" >/dev/null 2>&1   # rc 1 = it replayed
        fi
        got=$(blk8 "$T/jbd.$r.img" "$LBA_A")
        if [ "$mode" = commit ]; then
            [ "$got" = "JBDLOG" ] || fail "jbdlog commit/$r: committed txn was NOT replayed"
        else
            [ "$got" != "JBDLOG" ] || fail "jbdlog noatom/$r: uncommitted txn WAS replayed"
        fi
        e2fsck -fn "$T/jbd.$r.img" >/dev/null 2>&1 || fail "jbdlog $mode/$r: e2fsck not clean"
    done
    ok "jbdlog $mode: commit record is the commit point (lwext4 + e2fsck agree)"
done

# crashat: a deterministic power cut sweep of one create. The harness arms a cut before each device
# write in turn. A cut means that write and every later one never happen, which is a real power loss.
# With the journal on, the whole create is one jbd2 transaction, so every cut must recover to an
# e2fsck clean fs (replay with lwext4's ext4_recover, then e2fsck -fn).
echo "== crashat (power-cut at every write of one create: journal recoverable, write-back window real)"
CHBASE=$T/crashat.base.img
rm -f "$CHBASE"; truncate -s 64M "$CHBASE" || fail "truncate crashat base"
mkfs.ext4 -q -F "$CHBASE" || fail "mkfs crashat base"
# measure how many device writes the target create needs (arg 0 = no cut)
CP=$(mktemp "/tmp/crashat.XXXXXX"); cp --sparse=always "$CHBASE" "$CP"
CHW=$(EXT4HOST_CMDLINE='kurono.ext4.journal=1' "$BIN" crashat "$CP" 0 2>/dev/null \
      | sed -n 's/.*create completed: \([0-9]*\) device writes.*/\1/p')
rm -f "$CP"
[ -n "$CHW" ] && [ "$CHW" -ge 1 ] || fail "crashat: could not measure the create's write count"
CHOK=0
for n in $(seq 1 $((CHW+1))); do
    CHI=$T/crashat.j.img
    cp --sparse=always "$CHBASE" "$CHI"
    EXT4HOST_CMDLINE='kurono.ext4.journal=1' "$BIN" crashat "$CHI" "$n" >/dev/null 2>&1
    "$LWBIN" recover "$CHI" >/dev/null 2>&1 || fail "crashat n=$n: lwext4 recover failed"
    e2fsck -fn "$CHI" >/dev/null 2>&1 || fail "crashat n=$n: e2fsck not clean after journal replay"
    CHOK=$((CHOK+1))
done
ok "crashat: $CHW-write create, all $CHOK cut points recover to e2fsck-clean (journal)"
# A/B: write-back (journal off) must show the bitmap/gd window at some cut, else the sweep is blind.
CP=$(mktemp "/tmp/crashat.XXXXXX"); cp --sparse=always "$CHBASE" "$CP"
WBW=$("$BIN" crashat "$CP" 0 2>/dev/null \
      | sed -n 's/.*create completed: \([0-9]*\) device writes.*/\1/p')
rm -f "$CP"
[ -n "$WBW" ] && [ "$WBW" -ge 1 ] || fail "crashat(wb): could not measure"
WBBAD=0
for n in $(seq 1 "$WBW"); do
    CHI=$T/crashat.w.img
    cp --sparse=always "$CHBASE" "$CHI"
    "$BIN" crashat "$CHI" "$n" >/dev/null 2>&1
    e2fsck -fn "$CHI" >/dev/null 2>&1 || WBBAD=$((WBBAD+1))
done
[ "$WBBAD" -ge 1 ] || fail "crashat(wb): no cut left the write-back image unclean (the sweep does not bite)"
ok "crashat(wb): $WBBAD/$WBW cut points leave a bitmap/gd inconsistency (the journal is what fixes it)"

# conc / append: several host threads at once. conc does namespace + data (its
# own files), append does only the data path (WriteFd append to existing files).
# correctness is every file's bytes; e2fsck is the metadata verdict. these bite
# on the multicore locks.
echo "== conc (4 threads, namespace + data)"
"$BIN" conc "$IMG" 4 2048 || fail "conc"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after conc"
ok "conc + e2fsck clean"

echo "== append (4 threads appending to their own files)"
"$BIN" append "$IMG" 4 1024 || fail "append"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after append"
ok "append + e2fsck clean"

# datapath: regression checks for the preallocation window (phases and the write-back sweep).
echo "== winfrag (windows exhausted with a spacer file: i_file_acl/i_generation intact)"
"$BIN" winfrag "$IMG" 4 || fail "winfrag"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after winfrag"
ok "winfrag + e2fsck clean"

echo "== smallfiles (200 one-block files through an fd: the window must be given back)"
SB=$T/small.img; truncate -s 256M "$SB"; mkfs.ext4 -q -F -b 4096 "$SB"
SB0=$(dumpe2fs -h "$SB" 2>/dev/null | awk -F: '/^Free blocks/{gsub(/ /,"",$2);print $2}')
"$BIN" smallfiles "$SB" 200 || fail "smallfiles"
SB1=$(dumpe2fs -h "$SB" 2>/dev/null | awk -F: '/^Free blocks/{gsub(/ /,"",$2);print $2}')
USED=$((SB0 - SB1))
echo "  used $USED blocks for 200 x 1-block files"
[ "$USED" -le 260 ] || fail "smallfiles kept a window ($USED blocks > 260)"
e2fsck -fn "$SB" || fail "e2fsck is not clean after smallfiles"
ok "smallfiles + e2fsck clean ($USED blocks for 200 files)"

echo "== uwwrite (a Linux-preallocated extent in a block-stored tree must be REFUSED)"
UW=$T/uw.img; truncate -s 64M "$UW"; mkfs.ext4 -q -F -b 4096 "$UW"
: > "$T/uwempty"
debugfs -w -R "write $T/uwempty uw.dat" "$UW" >/dev/null 2>&1
for i in 0 1 2 3 4 5; do
  s=$((i * 20)); e=$((s + 9))
  debugfs -w -R "fallocate /uw.dat $s $e" "$UW" >/dev/null 2>&1
done
debugfs -w -R "sif /uw.dat size $((6 * 20 * 4096))" "$UW" >/dev/null 2>&1
UWOUT=$("$BIN" uwwrite "$UW" 41) || { echo "$UWOUT"; fail "uwwrite"; }
echo "$UWOUT" | grep -q "write returned -95" || { echo "$UWOUT"; fail "uwwrite: depth-1 write not refused"; }
e2fsck -fn "$UW" || fail "e2fsck is not clean after uwwrite"
ok "uwwrite depth-1 refused with -EOPNOTSUPP + e2fsck clean"

echo "== crashappendmk / crashappendwin (the window append's power-cut sweep)"
# a cut expectedly leaves the write-back window (unattached inode / stale counts / a leaked bit);
# only a STRUCTURAL finding is a failure (a corrupted directory or an aborted e2fsck).
for ph in crashappendmk crashappendwin; do
  SW=$(bash "$HERE/crashsweep.sh" "$ROOT" "$T/sweep-$ph" "$ph" 2>&1)
  echo "$SW" | grep -q "writes in the op: [1-9]" || { echo "$SW"; fail "$ph: no cut points"; }
  BADSW=$(echo "$SW" | grep -iE "corrupt|aborted|multiply.claimed|couldn't be fixed|Can't fix" || true)
  [ -z "$BADSW" ] || { echo "$BADSW"; fail "$ph: a cut leaves a structural error"; }
  ok "$ph: no structural finding at $(echo "$SW" | grep -c 'cut before write') cut points"
done

# xaapp: the kernel ext4test's "xa record torn" flake, which the append phase cannot hit (its
# per-file extents merge, so the tree stays depth 0). Here churners keep xa.dat's blocks
# discontiguous, so the extent tree grows to depth 1/2 and ExtentInsert splits block-stored leaves;
# a reader that fstat()s then pread()s the tail must never see a hole inside st_size. That was
# exactly the bug: ExtentSplitLeaf rewrites the old leaf in place before the parent/gen is published,
# so a lock-free reader of a depth>=1 tree could read zeroes past a grown size. The fix takes the
# inode lock for a block-stored tree's walk; this phase fails in under a second without it.
echo "== xaapp (4 append writers + churners, block-stored extent tree under a reader)"
"$BIN" xaapp "$IMG" 4 1500 || fail "xaapp (hole inside st_size: a block-stored extent tree was read without its inode lock)"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after xaapp"
ok "xaapp + e2fsck clean"
# openrace: the open resolve then acquire race. Open resolved the whole path first and only then
# acquired the shared inode, so a concurrent unlink could reap that inode and reissue it, and the fd
# pointed at the wrong file. Readers open a churning victim name and require any fd they get to be the
# victim, never a recycled churner inode.
echo "== dcrace (data block cache: rewrites vs version-checking readers)"
"$BIN" dcrace "$IMG" 2 2000 || fail "dcrace (a reader got bytes older than a finished write)"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after dcrace"
ok "dcrace + e2fsck clean"
# the same with a 64-slot cache (test only): misses, racing fills, evictions, read-ahead windows
DCOUT=$(EXT4HOST_CMDLINE='kurono.ext4.dcsmall=1' "$BIN" dcrace "$IMG" 2 2000 2>&1; echo "rc=$?")
echo "$DCOUT" | grep -E "FAIL|\.\. writes|dcache: slots"
echo "$DCOUT" | grep -q "rc=0" || fail "dcrace with a 64-slot cache (fills/evictions/read-ahead raced a writer)"
echo "$DCOUT" | grep -q "rafill=[1-9]" || fail "dcrace small: the read-ahead windows were never filled (the streamer did not reach them)"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after dcrace small"
ok "dcrace with a 64-slot cache + e2fsck clean"
DCIMG=$T/dcrace_break.img
cp --sparse=always "$IMG" "$DCIMG"
if EXT4HOST_CMDLINE='kurono.ext4.dcbreak=1' "$BIN" dcrace "$DCIMG" 2 1000 >/dev/null 2>&1; then
    fail "dcrace with kurono.ext4.dcbreak=1 passed: the phase does not bite"
fi
ok "dcrace bites: without the cache's write update it fails"
rm -f "$DCIMG"
echo "== openrace (Open vs concurrent unlink: never attach a recycled inode)"
"$BIN" openrace "$IMG" 3 400 || fail "openrace (Open returned an fd onto a recycled inode)"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after openrace"
ok "openrace + e2fsck clean"
ORIMG=$T/openrace_lazy.img
cp --sparse=always "$IMG" "$ORIMG"
echo "== openracelazy (A/B: the old Open ordering must attach a recycled inode)"
if EXT4HOST_CMDLINE='kurono.ext4.lazyopen=1' "$BIN" openrace "$ORIMG" 3 400 >/dev/null 2>&1; then
    fail "openracelazy (the fix's phase does not bite: the old ordering passed)"
fi
ok "openracelazy + the Open race provably bites"

# ops: the random operation log the differential test (tools/ext4host/diff.sh) runs under
# both lock modes. here it runs once, in the default mode, so a broken op in the log itself
# (not a lock difference) fails this harness too. e2fsck judges the metadata.
echo "== ops (random op log, seed 12345)"
"$BIN" ops "$IMG" 12345 || fail "ops"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after ops"
ok "ops + e2fsck clean"

# nsstress: 8 threads hammering ONE directory with creates, cross-directory renames into their
# own dirs, read-back verification and unlinks. this is the step-(c) directory-lock gate: the
# shared parent is the same DIR lock, the renames are the exclusive namespace path.
echo "== nsstress (8 threads, shared dir + cross-dir rename, bytes verified)"
"$BIN" nsstress "$IMG" 8 60 || fail "nsstress"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after nsstress"
ok "nsstress + e2fsck clean"

# mix/tree: the kernel ext4test's exact namespace shapes (create+fd-writes+two
# cross-dir renames+verify+unlink in one shared dir; whole 5-dir trees made and
# removed under one parent, with a dir moved inside the tree). sub-second each,
# so a regression in the directory/free-reuse paths is caught here, not only in
# QEMU.
echo "== tree (8 threads making/removing trees, dir move, bytes verified)"
"$BIN" tree "$IMG" 8 60 || fail "tree"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after tree"
ok "tree + e2fsck clean"

echo "== mix (8 threads create+fdwrite+rename x2+verify+unlink, one shared dir)"
"$BIN" mix "$IMG" 8 100 || fail "mix"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after mix"
ok "mix + e2fsck clean"

# the reader side: rename-over a stable name + create/unlink churn in the same dir, while
# lookups go through the validated lock-free readers (StatPathFast/OpenFast/ListDirFast).
# a torn dirent read is a spurious ENOENT on the stable name or a mixed file.
echo "== metarace (8 threads: rename-over stable + churn, validated lookups)"
"$BIN" metarace "$IMG" 8 400 || fail "metarace"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after metarace"
ok "metarace + e2fsck clean"

# nestrace: the MUTATOR-side path walk (metarace only covers the validated reader walks). each
# thread makes a private subdir under one shared parent, writes/reads/unlinks a file in it and
# removes the subdir, so every write/unlink resolves a parent PATH through a directory the other
# threads are mkdir/rmdir-churning. catches the residual mutator-vs-mutator walk race. it also
# runs clean under the adversarial torn-write model; see EXT4HOST_TEAR below.
echo "== nestrace (8 threads: nested create/write/verify/unlink/rmdir, one shared parent)"
"$BIN" nestrace "$IMG" 8 300 || fail "nestrace"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after nestrace"
ok "nestrace + e2fsck clean"

# The whole namespace stress again with the metadata read caches bypassed (kurono.ext4.nobcache=1)
# and, optionally, the block layer tearing directory-block writes (EXT4HOST_TEAR=1). The small
# caches normally hand a reader the last consistent copy of a block, which hides read/write
# interleavings; with them off and writes torn, a walk that is not serialised against the
# directory's mutators would read a half-updated dirent. Both are test levers (default off), so
# this is opt-in via the environment and does not change the normal run.
if [ "${EXT4HOST_STRICT:-0}" = "1" ]; then
  echo "== nestrace strict (nobcache + torn dirent writes)"
  EXT4HOST_CMDLINE="kurono.ext4.nobcache=1" EXT4HOST_TEAR=1 \
    "$BIN" nestrace "$IMG" 8 150 || fail "nestrace (strict)"
  e2fsck -fn "$IMG" || fail "e2fsck is not clean after strict nestrace"
  ok "nestrace strict + e2fsck clean"
fi

# journal: the live jbd2 transaction layer (src/linux/ext4.cpp E4JbdTxGuard, DESIGN §6 step d). It
# runs real mutators with kurono.ext4.journal=1, so each outermost operation becomes one jbd2
# transaction: staged metadata, committed to the real journal, then checkpointed. It must leave a
# clean end state, and the journal sequence must advance.
echo "== journal (live jbd2 transaction layer: clean end state + log empty + seq advanced)"
JRN=$T/journal.img
truncate -s 64M "$JRN" || fail "truncate journal img"
mkfs.ext4 -q -F "$JRN" || fail "mkfs journal img"
SEQ0=$(dumpe2fs -h "$JRN" 2>/dev/null | sed -n 's/^Journal sequence: *0x0*//p'); SEQ0=${SEQ0:-0}
EXT4HOST_CMDLINE='kurono.ext4.journal=1' "$BIN" journal "$JRN" > "$T/journal.out" 2>&1 \
  || { cat "$T/journal.out"; fail "journal"; }
grep -qiE "Filesystem state: +clean$" <(dumpe2fs -h "$JRN" 2>/dev/null) || fail "journal: not clean"
dumpe2fs -h "$JRN" 2>/dev/null | grep -qi "Journal start: *0" || fail "journal: log not empty"
SEQ1=$(dumpe2fs -h "$JRN" 2>/dev/null | sed -n 's/^Journal sequence: *0x0*//p'); SEQ1=${SEQ1:-0}
[ "$SEQ1" != "$SEQ0" ] || fail "journal: sequence did not advance (the engine did not run)"
e2fsck -fn "$JRN" >/dev/null 2>&1 || fail "journal: e2fsck not clean"
ok "journal + clean end state + log empty + sequence $SEQ0->$SEQ1 + e2fsck clean"

# journalatom: the live write path crashes exactly at a commit boundary. kurono.ext4.jbdstop=1 makes
# the first live transaction commit without checkpointing, so after _exit the log holds it while the
# final blocks still hold their previous images (/ja absent).
echo "== journalatom (live txn committed-uncheckpointed, replayed by lwext4 + e2fsck journal_only)"
ATOM=$T/journalatom.img
truncate -s 64M "$ATOM" || fail "truncate atom img"
mkfs.ext4 -q -F "$ATOM" || fail "mkfs atom img"
EXT4HOST_CMDLINE='kurono.ext4.journal=1 kurono.ext4.jbdstop=1 kurono.ext4.jbdbatch=0' "$BIN" journalatom "$ATOM" \
  > "$T/atom.out" 2>&1 || { cat "$T/atom.out"; fail "journalatom"; }
# debugfs exits 0 even for a missing path; "Inode:" in `stat` output means it exists.
has_ja() { debugfs -R 'stat /ja' "$1" 2>/dev/null | grep -q "Inode:"; }
has_ja "$ATOM" && fail "journalatom: /ja landed before checkpoint"
dumpe2fs -h "$ATOM" 2>/dev/null | grep -qiE "Journal start: *0$" && fail "journalatom: no committed txn in the log"
for r in lw e2; do
  cp --sparse=always "$ATOM" "$T/atom.$r.img"
  if [ "$r" = lw ]; then
    "$LWBIN" recover "$T/atom.$r.img" >/dev/null 2>&1 || fail "journalatom: lwext4 recover failed"
  else
    e2fsck -E journal_only -fy "$T/atom.$r.img" >/dev/null 2>&1   # rc 1 = it replayed
  fi
  has_ja "$T/atom.$r.img" || fail "journalatom/$r: /ja NOT replayed"
  e2fsck -fn "$T/atom.$r.img" >/dev/null 2>&1 || fail "journalatom/$r: e2fsck not clean"
done
ok "journalatom + commit record is the commit point (lwext4 + e2fsck agree, live path)"

# several volumes at once: IMAGE A is the legacy facade volume, B goes through
# Ext4Vol::Mount on its own fd. Both images get the same uuid + hash seed so equal operations land
# on equal block numbers (volalias needs that to be able to bite).
mkvol() { rm -f "$1"; truncate -s 256M "$1" && mkfs.ext4 -q -F -U 11111111-2222-3333-4444-555555555555 \
          -E hash_seed=11111111-2222-3333-4444-555555555555 "$1"; }
VA=$T/vola.img; VB=$T/volb.img
echo "== volpair (8 threads on each of two volumes, no cross-talk, symlinks, StatFs, Fsync(slot))"
mkvol "$VA" && mkvol "$VB" || fail "mkfs vol images"
"$BIN" volpair "$VA" "$VB" 8 > "$T/volpair.out" 2>&1 || { grep FAIL "$T/volpair.out"; fail "volpair"; }
e2fsck -fn "$VA" >/dev/null 2>&1 || fail "volpair: e2fsck A"
e2fsck -fn "$VB" >/dev/null 2>&1 || fail "volpair: e2fsck B"
ok "volpair + e2fsck clean on both"
echo "== voldie (B mounted, refused busy unmount, forced unmount, 20 rounds, while A is hammered)"
mkvol "$VA" && mkvol "$VB" || fail "mkfs vol images"
"$BIN" voldie "$VA" "$VB" 20 > "$T/voldie.out" 2>&1 || { grep FAIL "$T/voldie.out"; fail "voldie"; }
e2fsck -fn "$VA" >/dev/null 2>&1 || fail "voldie: e2fsck A"
e2fsck -fn "$VB" >/dev/null 2>&1 || fail "voldie: e2fsck B"
ok "voldie + e2fsck clean on both"
echo "== volalias (same block numbers, different bytes; must FAIL with kurono.ext4.cachealias=1)"
mkvol "$VA" && mkvol "$VB" || fail "mkfs vol images"
"$BIN" volalias "$VA" "$VB" > "$T/volalias.out" 2>&1 || { grep FAIL "$T/volalias.out"; fail "volalias"; }
e2fsck -fn "$VA" >/dev/null 2>&1 || fail "volalias: e2fsck A"
e2fsck -fn "$VB" >/dev/null 2>&1 || fail "volalias: e2fsck B"
mkvol "$VA" && mkvol "$VB" || fail "mkfs vol images"
EXT4HOST_CMDLINE='kurono.ext4.cachealias=1' "$BIN" volalias "$VA" "$VB" > "$T/volalias2.out" 2>&1 \
  && fail "volalias PASSED with one cache shared by both volumes: the test cannot bite"
grep -q "no aliasing" "$T/volalias2.out" || fail "volalias with the lever failed for another reason"
ok "volalias clean, and it catches the shared cache (lever)"

echo "== jabort (R1/R3: a dead device under a journalled op aborts read-only; after fsck the next session writes)"
JA=$T/jabort.img
truncate -s 64M "$JA" && mkfs.ext4 -q -F "$JA" || fail "mkfs jabort img"
EXT4HOST_CMDLINE='kurono.ext4.journal=1 kurono.ext4.jbdbatch=0' "$BIN" jabort "$JA" > "$T/jabort.out" 2>&1 \
  || { grep FAIL "$T/jabort.out"; fail "jabort"; }
e2fsck -fn "$JA" >/dev/null 2>&1 || fail "jabort: e2fsck after the aborted session"
e2fsck -fy "$JA" >/dev/null 2>&1   # marks it clean (rc 1 = it did)
EXT4HOST_CMDLINE='kurono.ext4.journal=1 kurono.ext4.jbdbatch=0' "$BIN" meta "$JA" > "$T/jabort2.out" 2>&1 \
  || { grep FAIL "$T/jabort2.out"; fail "jabort: the next session after fsck does not write"; }
e2fsck -fn "$JA" >/dev/null 2>&1 || fail "jabort: e2fsck after the next session"
ok "jabort + e2fsck clean, the next session writes"

# renover (#26, datafs): Firefox rewrote prefs.js (write prefs-1.js, fsync, rename over) while its
# profile churned, and opened existing names with O_CREAT; the directory ended with two prefs.js.
# Each config checks every name once after every round, the final bytes, and e2fsck.
echo "== renover (#26: rename-over + O_CREAT of existing names; every name once, e2fsck clean)"
ROI=$T/ro.img; ROA=$T/ro.a.img
RON=0
for cfg in "legacy|" "legacy|kurono.ext4.journal=1" "pool|"; do
  kind=${cfg%%|*}; cl=${cfg#*|}
  for nf in 30 300; do
    for bs in 1024 4096; do
      rm -f "$ROI"; truncate -s 64M "$ROI" && mkfs.ext4 -q -F -b "$bs" "$ROI" || fail "mkfs renover"
      if [ "$kind" = legacy ]; then
        EXT4HOST_CMDLINE="$cl" "$BIN" renover "$ROI" 300 "$nf" > "$T/ro.out" 2>&1 \
          || { grep FAIL "$T/ro.out"; fail "renover $kind $cl nf=$nf bs=$bs"; }
      else
        rm -f "$ROA"; truncate -s 16M "$ROA" && mkfs.ext4 -q -F "$ROA" || fail "mkfs renover a"
        "$BIN" renoverv "$ROA" "$ROI" 300 "$nf" > "$T/ro.out" 2>&1 \
          || { grep FAIL "$T/ro.out"; fail "renover pool nf=$nf bs=$bs"; }
      fi
      e2fsck -fn "$ROI" > "$T/ro.fsck" 2>&1 || { head -20 "$T/ro.fsck"; fail "renover $kind $cl nf=$nf bs=$bs: e2fsck"; }
      RON=$((RON+1))
    done
  done
done
rm -f "$ROI" "$ROA"
ok "renover: $RON configs (journal off/on/pool, 30/300 entries, 1K/4K blocks) x 300 rounds, every name once, e2fsck clean"

echo "== orphan (an unlinked-open file is on the on-disk orphan list until it is reaped)"
OI=$T/orph.img; rm -f "$OI"; truncate -s 64M "$OI" && mkfs.ext4 -q -F "$OI" || fail "mkfs orphan"
EXT4HOST_CMDLINE='kurono.ext4.journal=1' "$BIN" orphan "$OI" > "$T/orph.out" 2>&1 || { grep FAIL "$T/orph.out"; fail "orphan"; }
e2fsck -fn "$OI" >/dev/null 2>&1 || fail "orphan: e2fsck"
rm -f "$OI"
ok "orphan: listed on disk while open, off the list after its close + commit, e2fsck clean"

# pcwork (#25, datafs): a power cut at ~60 points of a journaled write+fsync workload (legacy
# volume with batching, legacy with one commit per op, a pool volume with E4V_JOURNAL). The uncut
# run must not write any metadata outside the journal. Each cut image: with an empty log it must be
# e2fsck-clean as it lies (the superblock says clean), then the next session mounts READ-WRITE, finds
# every synced file, writes, and e2fsck is clean again.
echo "== pcwork (#25: power cut anywhere in a journaled write+fsync workload; the next mount writes)"
PCB=$T/pc.base.img; PCA=$T/pc.a.img; PCI=$T/pc.img
if [ ! -x "${LWBIN:-}" ]; then   # Kurono's replay is lwext4's: the same recoverer replays a live log here
  LWBIN=$T/lwtest
  gcc -O2 -std=gnu11 -I"$ROOT/src/third_party/lwext4/include" -DCONFIG_USE_DEFAULT_CFG=1 \
      "$ROOT/tools/lwext4/test/lwtest.c" "$ROOT"/src/third_party/lwext4/src/*.c -o "$LWBIN" \
      || fail "build lwtest (the lwext4 recoverer)"
fi
rm -f "$PCB" "$PCA.0"
truncate -s 64M "$PCB" && mkfs.ext4 -q -F "$PCB" || fail "mkfs pc base"
PCB4=$T/pc.base4.img; rm -f "$PCB4"   # the pool volume gets 4 KiB blocks (KURONO-DATA's size)
truncate -s 128M "$PCB4" && mkfs.ext4 -q -F -b 4096 "$PCB4" || fail "mkfs pc base 4k"
truncate -s 16M "$PCA.0" && mkfs.ext4 -q -F "$PCA.0" || fail "mkfs pc a"   # the idle legacy volume, fresh for every session
pc_run() {
  if [ "$1" = legacy ]; then EXT4HOST_CMDLINE="$2" "$BIN" pcwork "$PCI" "$3"
  else cp --sparse=always "$PCA.0" "$PCA"; EXT4HOST_CMDLINE="$2" "$BIN" pcworkv "$PCA" "$PCI" "$3"; fi
}
pc_ver() {
  if [ "$1" = legacy ]; then EXT4HOST_CMDLINE="$2" "$BIN" pcverify "$PCI"
  else cp --sparse=always "$PCA.0" "$PCA"; EXT4HOST_CMDLINE="$2" "$BIN" pcverifyv "$PCA" "$PCI"; fi
}
for cfg in "legacy|kurono.ext4.journal=1" "legacy|kurono.ext4.journal=1 kurono.ext4.jbdbatch=0" "pool|"; do
  kind=${cfg%%|*}; cl=${cfg#*|}
  PB=$PCB; [ "$kind" = pool ] && PB=$PCB4
  cp --sparse=always "$PB" "$PCI"
  pc_run "$kind" "$cl" 0 > "$T/pc0.out" 2>&1 || { grep -E "FAIL|pcwork" "$T/pc0.out"; fail "pcwork $kind: the uncut workload"; }
  if grep -q "outside the journal" "$T/pc0.out"; then
    grep "outside the journal" "$T/pc0.out"; fail "pcwork $kind: a metadata write bypassed the journal"
  fi
  W=$(sed -n 's/.*pcwork completed: \([0-9]*\) device writes.*/\1/p' "$T/pc0.out")
  [ -n "$W" ] && [ "$W" -ge 10 ] || fail "pcwork $kind: could not measure the write count"
  e2fsck -fn "$PCI" >/dev/null 2>&1 || fail "pcwork $kind: e2fsck after the uncut run"
  STEP=$(( W / 60 )); [ "$STEP" -ge 1 ] || STEP=1
  NC=0; NREP=0
  for n in $(seq 1 "$STEP" "$W"); do
    cp --sparse=always "$PB" "$PCI"
    pc_run "$kind" "$cl" "$n" > "$T/pc.out" 2>&1
    if dumpe2fs -h "$PCI" 2>/dev/null | grep -q needs_recovery; then
      NREP=$((NREP+1))   # a committed transaction is live: replay it as Kurono's mount does
      "$LWBIN" recover "$PCI" >/dev/null 2>&1 || fail "pcwork $kind n=$n: lwext4 recover failed"
      e2fsck -fn "$PCI" > "$T/pc.fsck" 2>&1 || { head -20 "$T/pc.fsck"; fail "pcwork $kind n=$n: e2fsck after the replay"; }
    else
      e2fsck -fn "$PCI" > "$T/pc.fsck" 2>&1 || { head -20 "$T/pc.fsck"; fail "pcwork $kind n=$n: the cut image (empty log) is not e2fsck-clean"; }
    fi
    pc_ver "$kind" "$cl" > "$T/pcv.out" 2>&1 || { grep -E "FAIL|info|ext4\]" "$T/pcv.out" | head -20; fail "pcwork $kind n=$n: the next session"; }
    e2fsck -fn "$PCI" > "$T/pc.fsck" 2>&1 || { head -20 "$T/pc.fsck"; fail "pcwork $kind n=$n: e2fsck after the next session"; }
    NC=$((NC+1))
  done
  ok "pcwork $kind${cl:+ ($cl)}: $W writes, $NC cuts, each mounts read-write with its synced data and writes, e2fsck clean ($NREP had a log to replay)"
done
rm -f "$PCB" "$PCB4" "$PCA" "$PCA.0" "$PCI" "$PCI.pc"

echo "== uninit (INODE_UNINIT groups, unzeroed inode tables: mkfs worker's repro + inode exhaustion)"
UI=$T/uninit.img
rm -f "$UI"; truncate -s 384M "$UI" && mkfs.ext4 -q -F -b 4096 -i 2500000 "$UI" || fail "mkfs uninit img"
dumpe2fs "$UI" 2>/dev/null | grep -q "^Group 1: .*INODE_UNINIT" || fail "uninit: mke2fs left group 1 initialised (test does not bite)"
"$BIN" fill "$UI" > "$T/uninit.out" 2>&1 || { grep FAIL "$T/uninit.out"; fail "uninit: fill"; }
e2fsck -fn "$UI" >/dev/null 2>&1 || { e2fsck -fn "$UI" | grep -i uninit | head -3; fail "uninit: e2fsck after fill"; }
dumpe2fs "$UI" 2>/dev/null | grep -q "^Group 1: .*INODE_UNINIT" && fail "uninit: group 1 used but still INODE_UNINIT"
ok "uninit fill (mkfs.ext4 -i 2500000) + e2fsck clean, group 1 initialised"
# every inode, on an image whose never-zeroed inode tables hold a fake in-inode xattr header at
# byte 160 of every record (a new inode must not inherit the record's old tail)
python3 -c "
import sys
rec = bytearray(b'\x5a' * 256); rec[160:164] = (0xEA020000).to_bytes(4, 'little')
blk = bytes(rec) * 4096
with open(sys.argv[1], 'wb') as f:
    for _ in range(384): f.write(blk)
" "$UI" || fail "uninit: garbage image"
mkfs.ext4 -q -F -b 4096 -i 2500000 -E lazy_itable_init=1,nodiscard "$UI" || fail "mkfs lazy img"
dumpe2fs "$UI" 2>/dev/null | grep "^Group 1:" | grep -q ITABLE_ZEROED && echo "  info: mke2fs zeroed group 1's table anyway"
"$BIN" inoexh "$UI" > "$T/inoexh.out" 2>&1 || { grep FAIL "$T/inoexh.out"; fail "uninit: inoexh"; }
e2fsck -fn "$UI" >/dev/null 2>&1 || { e2fsck -fn "$UI" | head -12; fail "uninit: e2fsck after inoexh (lazy itable)"; }
ok "uninit inoexh: every inode handed out, freed, reused; e2fsck clean on an unzeroed lazy image"
# the same on an image made by Kurono's own mkfs (Ext4Mkfs), when this tree has it
if [ -f "$SRC/fs/ext4_mkfs.cpp" ] && [ -f "$ROOT/tools/ext4mkfs/mkfs_host.cpp" ]; then
    g++ -std=c++17 -ffreestanding -O2 -fno-exceptions -I "$SRC" -c "$SRC/fs/ext4_mkfs.cpp" -o "$T/ext4_mkfs.o" \
      && g++ -std=c++17 -O2 -fno-exceptions -I "$SRC" -c "$ROOT/tools/ext4mkfs/mkfs_host.cpp" -o "$T/mkfs_host.o" \
      && g++ "$T/mkfs_host.o" "$T/ext4_mkfs.o" "$T/ext4.o" "$T/stubs.o" -o "$T/ext4mkfs" || fail "build ext4mkfs"
    python3 -c "
import sys
rec = bytearray(b'\x5a' * 256); rec[160:164] = (0xEA020000).to_bytes(4, 'little')
blk = bytes(rec) * 4096
with open(sys.argv[1], 'wb') as f:
    for _ in range(384): f.write(blk)
" "$UI" || fail "uninit: garbage image"
    "$T/ext4mkfs" format "$UI" --ratio 2500000 > "$T/kmkfs.out" 2>&1 || { cat "$T/kmkfs.out"; fail "Ext4Mkfs format"; }
    e2fsck -fn "$UI" >/dev/null 2>&1 || fail "uninit: e2fsck after Ext4Mkfs"
    "$BIN" inoexh "$UI" > "$T/inoexh2.out" 2>&1 || { grep FAIL "$T/inoexh2.out"; fail "uninit: inoexh on Ext4Mkfs"; }
    e2fsck -fn "$UI" >/dev/null 2>&1 || { e2fsck -fn "$UI" | head -12; fail "uninit: e2fsck after inoexh (Ext4Mkfs)"; }
    ok "uninit inoexh on an Ext4Mkfs image + e2fsck clean"
else
    echo "  info: no src/fs/ext4_mkfs.cpp in this tree; the Ext4Mkfs leg is skipped"
fi
rm -f "$UI"

stale_check() {   # IMG: free inode records must not keep links
python3 - "$1" <<'PYCHK'
import struct, sys
p = sys.argv[1]
with open(p, 'rb') as f:
    b = f.read(2048)
    sb = b[1024:2048]
    bs = 1024 << struct.unpack_from('<I', sb, 24)[0]
    first = struct.unpack_from('<I', sb, 20)[0]
    ic = struct.unpack_from('<I', sb, 0)[0]
    ipg = struct.unpack_from('<I', sb, 40)[0]
    isz = struct.unpack_from('<H', sb, 88)[0] or 128
    feat = struct.unpack_from('<I', sb, 96)[0]
    ds = 64 if (feat & 0x80) else 32
    if struct.unpack_from('<H', sb, 254)[0] >= 64: ds = 64
    gdt = (first + 1) * bs
    f.seek(gdt); gd = f.read(ds * ((ic + ipg - 1) // ipg))
    bad = 0
    for g in range(len(gd) // ds):
        d = gd[g * ds:(g + 1) * ds]
        ib = struct.unpack_from('<I', d, 4)[0]
        it = struct.unpack_from('<I', d, 8)[0]
        if ds >= 64:
            ib |= struct.unpack_from('<I', d, 36)[0] << 32
            it |= struct.unpack_from('<I', d, 40)[0] << 32
        f.seek(ib * bs); bm = f.read(bs)
        f.seek(it * bs); tab = f.read(bs * max(1, ipg * isz // bs))
        for i in range(ipg):
            ino = g * ipg + i + 1
            if ino > ic: break
            used = (bm[i // 8] >> (i % 8)) & 1
            rec = tab[i * isz:(i + 1) * isz]
            links = struct.unpack_from('<H', rec, 26)[0] if len(rec) >= 28 else 0
            if not used and links:
                print(f'  FAIL stale free inode {ino} links={links}')
                bad += 1
print(f'  stale_check: {bad} free inode(s) with links')
sys.exit(1 if bad else 0)
PYCHK
}
echo "== staleino (failing create leaves no stale inode record; clean unmount + cut at every write, replay)"
SI=$T/staleino.base.img
rm -f "$SI"; truncate -s 64M "$SI" && mkfs.ext4 -q -F -N 256 "$SI" || fail "mkfs staleino img"
SIC=$T/staleino.clean.img; cp --sparse=always "$SI" "$SIC"
SOUT=$T/staleino.out
EXT4HOST_CMDLINE='kurono.ext4.journal=1' "$BIN" staleino "$SIC" > "$SOUT" 2>&1 || { grep FAIL "$SOUT"; fail "staleino clean"; }
e2fsck -fn "$SIC" > /dev/null 2>&1 || { e2fsck -fn "$SIC" | head -16; fail "staleino clean: e2fsck"; }
stale_check "$SIC" || fail "staleino clean: stale free inode"
W=$(sed -n 's/.*stale completed: \([0-9]*\) device writes.*/\1/p' "$SOUT")
[ -n "$W" ] && [ "$W" -ge 1 ] || fail "staleino: could not measure write count"
SC=0
for n in $(seq 1 "$W"); do
    SCC=$T/staleino.cut.img; cp --sparse=always "$SI" "$SCC"
    EXT4HOST_CMDLINE='kurono.ext4.journal=1' "$BIN" stalecut "$SCC" "$n" > "$T/staleino.cut.out" 2>&1
    "$LWBIN" recover "$SCC" > /dev/null 2>&1 || fail "staleino cut n=$n: replay failed"
    e2fsck -fn "$SCC" > "$T/staleino.fsck" 2>&1 || { head -16 "$T/staleino.fsck"; fail "staleino cut n=$n: e2fsck"; }
    stale_check "$SCC" || fail "staleino cut n=$n: stale free inode"
    SC=$((SC+1))
done
rm -f "$SI" "$SIC" "$T"/staleino.cut.img
ok "staleino: clean unmount + $SC cut points with replay, e2fsck clean"

echo "== trunc (SetMeta, Truncate grow/shrink of a deep extent tree, FtruncateFd, O_TRUNC on a shared inode; journal off/on; a block-map file)"
TI=$T/trunc.img
for J in off on on4k; do
    MA=""; [ $J = on4k ] && MA="-b 4096"
    rm -f "$TI"; truncate -s 256M "$TI" && mkfs.ext4 -q -F $MA "$TI" || fail "mkfs trunc img"
    CL=""; [ $J != off ] && CL="kurono.ext4.journal=1"
    EXT4HOST_CMDLINE="$CL" "$BIN" trunc "$TI" > "$T/trunc_$J.out" 2>&1 || { grep FAIL "$T/trunc_$J.out"; fail "trunc journal $J"; }
    e2fsck -fn "$TI" >/dev/null 2>&1 || { e2fsck -fn "$TI" | head -12; fail "trunc journal $J: e2fsck"; }
    debugfs -R "stat /tm/f" "$TI" 2>/dev/null | grep -qE "User: +70000 +Group: +1001" || fail "trunc: debugfs does not show uid 70000 gid 1001"
    debugfs -R "stat /tm/f" "$TI" 2>/dev/null | grep -qE "Mode: +0600" || fail "trunc: debugfs does not show mode 0600"
    ok "trunc journal $J + e2fsck clean, debugfs sees the SetMeta owner and mode"
done
rm -f "$TI"; truncate -s 64M "$TI" && mkfs.ext4 -q -F -O ^extent,^64bit "$TI" || fail "mkfs block-map img"
"$BIN" truncmap "$TI" > "$T/truncmap.out" 2>&1 || { grep FAIL "$T/truncmap.out"; fail "truncmap"; }
e2fsck -fn "$TI" >/dev/null 2>&1 || { e2fsck -fn "$TI" | head -12; fail "truncmap: e2fsck"; }
ok "truncmap (direct, indirect, double indirect) + e2fsck clean"
rm -f "$TI"

echo "== volident (one mount per volume whichever path came first; ops on unmounted volumes answer, no #DE)"
VI=$T/volident.img
rm -f "$VI"; truncate -s 64M "$VI" && mkfs.ext4 -q -F "$VI" || fail "mkfs volident img"
"$BIN" volident "$VI" > "$T/volident.out" 2>&1 || { grep FAIL "$T/volident.out"; fail "volident"; }
e2fsck -fn "$VI" >/dev/null 2>&1 || fail "volident: e2fsck"
ok "volident + e2fsck clean"
rm -f "$VI"

echo "EXT4HOST: ALL PASS"

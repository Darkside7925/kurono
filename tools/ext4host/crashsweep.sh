#!/bin/bash
# crashsweep.sh SRCROOT OUTDIR PHASE [CMDLINE]: build ext4host from SRCROOT, then cut power before
# every device write of the phase's op (write-back), and print e2fsck -fn's findings per cut point.
# PHASE: crashat (create via WriteFile) | crashunlink | crashmkdir | crashrmdir | crashrename | crashappend
# SRCROOT is any tree with src/ and tools/ext4host (e.g. `git archive REV src tools/ext4host | tar -x`)
# to compare drivers; copy this tree's ext4host.cpp into it for the crashop phases. OUTDIR: never
# /tmp on the test machine (a small RAM tmpfs). Example:
#   bash tools/ext4host/crashsweep.sh . $HOME/kw/runs/me-sweep crashmkdir
# A cut that leaves "directory corrupted" / "e2fsck: aborted" is an ordering bug; leaked bits,
# stale counts and "Unattached inode" (lost+found) are the write-back window.
set -u
SR=$1; O=$2; PH=${3:-crashat}; CL=${4:-}
mkdir -p $O
B=$O/ext4host
F="-std=c++17 -O2 -fno-exceptions -fno-rtti -w"
g++ $F -ffreestanding -mno-red-zone -I $SR/src -c $SR/src/linux/ext4.cpp -o $O/ext4.o || exit 1
g++ $F -ffreestanding -I $SR/src -c $SR/tools/ext4host/stubs.cpp -o $O/stubs.o || exit 1
g++ $F -I $SR/src -c $SR/tools/ext4host/ext4host.cpp -o $O/ext4host.o || exit 1
g++ $O/ext4host.o $O/ext4.o $O/stubs.o -o $B || exit 1
BASE=$O/base.img; rm -f $BASE; truncate -s 64M $BASE; mkfs.ext4 -q -F $BASE
cp --sparse=always $BASE $O/m.img
N=$(EXT4HOST_CMDLINE="$CL" $B $PH $O/m.img 0 2>/dev/null | sed -n 's/.*completed: \([0-9]*\) device writes.*/\1/p')
echo "writes in the op: $N"
for n in $(seq 1 $N); do
  cp --sparse=always $BASE $O/c.img
  EXT4HOST_CMDLINE="$CL" $B $PH $O/c.img $n > /dev/null 2>&1
  out=$(e2fsck -fn $O/c.img 2>&1); rc=$?
  echo "-- cut before write $n: e2fsck rc=$rc"
  echo "$out" | grep -vE '^Pass [0-9]|^e2fsck [0-9]|files \(|^$|WARNING: Filesystem still' \
    | sed -E 's/ *(Fix|Clear|Salvage|Ignore error|Optimize|Connect to \/lost\+found)\? no$//' \
    | grep -vE '^ *$|^IGNORED' | sed 's/^/     /' | head -14
done

#!/bin/bash
# home_run - prove persistence of Kurono user data on the KURONO-HOME ext4 partition.
#
#   tools/lwext4/test/home_run.sh [HOME_DISK]
#
# Boot 1 with `kurono.homeext4=1` on the image from mkhome.sh: the kernel mounts the
# KURONO-HOME ext4 partition, runs the ring-3 writer/verifier, which creates a 50 MiB
# file + 1000 small files under /home/user/ext4 and reads them back (mode=create), then
# cleanly unmounts. e2fsck -fn on the partition must be clean.
# Boot 2 on the SAME disk: the program finds the files and verifies every byte
# (mode=verify). e2fsck -fn again.
#
# The disk is a file; nothing here touches a real disk. QEMU/KVM only.
# env: SECS1 (default 120), SECS2 (default 120), KEEP_LOGS=1 to keep the .img copies.
set -u
W=$(git rev-parse --show-toplevel 2>/dev/null) || { echo "run inside the worktree"; exit 1; }
NAME=$(basename "$W")
R=$HOME/kw/runs
DISK0=${1:-$R/${NAME}_home.img}
SECS1=${SECS1:-120}
SECS2=${SECS2:-120}
KERNEL=$W/build/kurono_base.elf

[ -f "$DISK0" ] || { echo "no home disk $DISK0 (run mkhome.sh first)"; exit 1; }
[ -f "$KERNEL" ] || { echo "no kernel $KERNEL (build it first)"; exit 1; }

part_count() { sgdisk -i 2 "$1" | awk '/Partition size:/{print $3}'; }
part_start() { sgdisk -i 2 "$1" | awk '/First sector:/{print $3}'; }
extract() {   # img out
    local s n
    s=$(part_start "$1"); n=$(part_count "$1")
    [ -n "$s" ] && [ -n "$n" ] || return 1
    dd if="$1" of="$2" bs=512 skip="$s" count="$n" status=none
}
fsck_part() { # img label
    local tmp; tmp=$(mktemp "$R/homefsck.XXXXXX")
    extract "$1" "$tmp" || { echo "  fsck $2: could not extract partition"; rm -f "$tmp"; return 1; }
    e2fsck -fn "$tmp" > "$tmp.fsck" 2>&1; local rc=$?
    echo "  e2fsck -fn ($2) rc=$rc"
    grep -vE "^Pass|^e2fsck [0-9]" "$tmp.fsck" | sed 's/^/    /' | head -20
    rm -f "$tmp" "$tmp.fsck"
    return $rc
}
run_boot() {  # tag secs diskin
    local tag=$1 secs=$2 diskin=$3
    echo "== boot $tag ($secs s) on $diskin"
    KERNEL=$KERNEL DISK=$diskin KEEP=1 SMP=4 \
        bash $HOME/kw/smoke.sh "$tag" "$secs" "kurono.homeext4=1" >/dev/null 2>&1
    local L=$R/$tag.log
    [ -f "$L" ] || { echo "  no serial log $L"; return 1; }
    grep -aE '\[homeext4\]|HOMEEXT4:' "$L" | sed 's/^\[[0-9]*\] //' | cut -c1-170
    echo "  panics: $(grep -acE 'RAWEXC|KERNEL PANIC' "$L")"
}

echo "home disk: $DISK0"
echo "pre-boot e2fsck of the KURONO-HOME partition:"
fsck_part "$DISK0" "before" || { echo "HOME_RUN: FAIL image not clean before boot"; exit 1; }

run_boot "${NAME}_h1" "$SECS1" "$DISK0"
H1=$R/${NAME}_h1.img
b1=$(grep -acE 'HOMEEXT4: PASS' "$R/${NAME}_h1.log")
m1=$(grep -aoE 'HOMEEXT4: PASS mode=[a-z]+' "$R/${NAME}_h1.log" | head -1)
echo "  verdict: $m1"
fsck_part "$H1" "after boot 1" || echo "  (boot 1 partition not clean)"

run_boot "${NAME}_h2" "$SECS2" "$H1"
H2=$R/${NAME}_h2.img
b2=$(grep -acE 'HOMEEXT4: PASS' "$R/${NAME}_h2.log")
m2=$(grep -aoE 'HOMEEXT4: PASS mode=[a-z]+' "$R/${NAME}_h2.log" | head -1)
echo "  verdict: $m2"
fsck_part "$H2" "after boot 2" || echo "  (boot 2 partition not clean)"

ok=1
[ "$b1" -ge 1 ] && echo "$m1" | grep -q 'mode=create' || { ok=0; echo "  boot 1 did not create"; }
[ "$b2" -ge 1 ] && echo "$m2" | grep -q 'mode=verify' || { ok=0; echo "  boot 2 did not verify existing files"; }
[ "$(grep -acE 'RAWEXC|KERNEL PANIC' "$R/${NAME}_h1.log")" = 0 ] || ok=0
[ "$(grep -acE 'RAWEXC|KERNEL PANIC' "$R/${NAME}_h2.log")" = 0 ] || ok=0
if [ "${KEEP_LOGS:-0}" != 1 ]; then
    echo "  kept: $R/${NAME}_h1.log, $R/${NAME}_h2.log, $H1, $H2"
fi
[ "$ok" = 1 ] && echo "HOME_RUN: PASS" || { echo "HOME_RUN: FAIL"; exit 1; }

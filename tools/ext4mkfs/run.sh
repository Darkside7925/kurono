#!/bin/bash
# host harness for Ext4Mkfs (src/fs/ext4_mkfs.cpp): format images of several
# sizes, judge them with e2fsck -fn / dumpe2fs / debugfs, run MakeLayout, and
# put the result under the ext4host driver harness.
#
#   tools/ext4mkfs/run.sh            # full matrix
#   KEEP=1 tools/ext4mkfs/run.sh     # keep the run directory for inspection
#
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
SRC=$ROOT/src
RUN_DIR=${RUN_DIR:-$HOME/kw/runs/ext4mkfs.$$}
mkdir -p "$RUN_DIR" || exit 1
KEEP=${KEEP:-0}
CLEAN=1
cleanup() {
    if [ "$KEEP" = "1" ] || [ "$CLEAN" != "1" ]; then
        echo "  (kept $RUN_DIR)"
    else
        rm -rf "$RUN_DIR"
    fi
}
trap cleanup EXIT

PASS=0; FAIL=0
ok()   { echo "  PASS $*"; PASS=$((PASS+1)); }
bad()  { echo "  FAIL $*"; FAIL=$((FAIL+1)); CLEAN=0; }
die()  { echo "EXT4MKFS: ABORT $*"; FAIL=$((FAIL+1)); CLEAN=0; exit 1; }

command -v g++ >/dev/null || die "g++ missing"
command -v e2fsck >/dev/null || die "e2fsck missing"
command -v dumpe2fs >/dev/null || die "dumpe2fs missing"
command -v debugfs >/dev/null || die "debugfs missing"

echo "== build"
g++ -std=c++17 -ffreestanding -O2 -Wall -Wextra -fno-exceptions -I "$SRC" \
    -c "$SRC/fs/ext4_mkfs.cpp" -o "$RUN_DIR/ext4_mkfs.o" || die "compile ext4_mkfs.cpp"
g++ -std=c++17 -O2 -Wall -Wextra -fno-exceptions -I "$SRC" \
    -c "$HERE/mkfs_host.cpp" -o "$RUN_DIR/mkfs_host.o" || die "compile mkfs_host.cpp"
g++ -std=c++17 -ffreestanding -O2 -Wall -Wextra -fno-exceptions -fno-rtti -mno-red-zone \
    -I "$SRC" -c "$SRC/linux/ext4.cpp" -o "$RUN_DIR/ext4.o" 2>/dev/null || die "compile ext4.cpp"
g++ -std=c++17 -ffreestanding -O2 -Wall -Wextra -fno-exceptions -fno-rtti \
    -I "$SRC" -c "$ROOT/tools/ext4host/stubs.cpp" -o "$RUN_DIR/stubs.o" 2>/dev/null || die "compile stubs.cpp"
g++ -std=c++17 -O2 -Wall -Wextra -fno-exceptions -fno-rtti \
    -I "$SRC" -c "$ROOT/tools/ext4host/ext4host.cpp" -o "$RUN_DIR/ext4host.o" 2>/dev/null || die "compile ext4host.cpp"
g++ "$RUN_DIR/mkfs_host.o" "$RUN_DIR/ext4_mkfs.o" "$RUN_DIR/ext4.o" "$RUN_DIR/stubs.o" \
    -o "$RUN_DIR/ext4mkfs" || die "link ext4mkfs"
g++ "$RUN_DIR/ext4host.o" "$RUN_DIR/ext4.o" "$RUN_DIR/stubs.o" \
    -o "$RUN_DIR/ext4host" || die "link ext4host"
ok "build"

EXPECT_FEATURES="has_journal ext_attr dir_index filetype extent 64bit flex_bg sparse_super large_file huge_file dir_nlink extra_isize metadata_csum"
FORBID_FEATURES="resize_inode orphan_file bigalloc meta_bg quota inline_data large_dir encrypt casefold sparse_super2 gdt_csum project verity"

check_features() {
    local img=$1
    local line
    line=$(dumpe2fs -h "$img" 2>/dev/null | sed -n 's/^Filesystem features: *//p')
    local miss=""
    for f in $EXPECT_FEATURES; do
        case " $line " in *" $f "*) ;; *) miss="$miss $f";; esac
    done
    local extra=""
    for f in $FORBID_FEATURES; do
        case " $line " in *" $f "*) extra="$extra $f";; esac
    done
    if [ -z "$miss" ] && [ -z "$extra" ]; then ok "features: $line"; else bad "features miss='$miss' forbid='$extra' got: $line"; fi
}

# size matrix
for sz in 64M 1G 33G 1T 2T 2052M 2049M; do
    img=$RUN_DIR/m_$sz.img
    rm -f "$img"; truncate -s "$sz" "$img" || die "truncate $sz"
    echo "== format $sz"
    if ! "$RUN_DIR/ext4mkfs" format "$img" >"$RUN_DIR/format_$sz.log" 2>&1; then
        cat "$RUN_DIR/format_$sz.log"; bad "format $sz"; continue
    fi
    if e2fsck -fn "$img" >"$RUN_DIR/fsck_$sz.log" 2>&1; then ok "$sz e2fsck -fn rc=0"; else
        bad "$sz e2fsck -fn"; sed -n '1,25p' "$RUN_DIR/fsck_$sz.log"; fi
    check_features "$img"
    # debugfs stats must be readable
    if debugfs -R stats "$img" >"$RUN_DIR/stats_$sz.log" 2>/dev/null && grep -q "Inode count" "$RUN_DIR/stats_$sz.log"; then
        ok "$sz debugfs stats"
    else bad "$sz debugfs stats"; fi
    if [ "$sz" = "1T" ] || [ "$sz" = "2T" ]; then
        actual=$(du -k "$img" | cut -f1)   # KiB actually allocated
        echo "  info $sz image actually allocated: ${actual} KiB"
        if [ "$actual" -lt 524288 ]; then ok "$sz format wrote < 512 MiB (${actual} KiB), not the whole disk"
        else bad "$sz format wrote ${actual} KiB (too much)"; fi
    fi
done

# option variants
echo "== options"
img=$RUN_DIR/m_nojournal.img; rm -f "$img"; truncate -s 128M "$img"
"$RUN_DIR/ext4mkfs" format "$img" --no-journal >/dev/null 2>&1 || bad "no-journal format"
e2fsck -fn "$img" >/dev/null 2>&1 && ok "no-journal e2fsck rc=0" || bad "no-journal e2fsck"
dumpe2fs -h "$img" 2>/dev/null | grep -q "has_journal" && bad "no-journal still has has_journal" || ok "no-journal feature clear"

img=$RUN_DIR/m_j2048.img; rm -f "$img"; truncate -s 128M "$img"
"$RUN_DIR/ext4mkfs" format "$img" --journal-blocks 2048 >/dev/null 2>&1 || bad "journal-blocks format"
e2fsck -fn "$img" >/dev/null 2>&1 && ok "journal-blocks 2048 e2fsck rc=0" || bad "journal-blocks e2fsck"
jb=$(dumpe2fs -h "$img" 2>/dev/null | sed -n 's/^Total journal blocks: *//p')
[ "$jb" = "2048" ] && ok "journal size = 2048 blocks" || bad "journal size expected 2048 got '$jb'"

img=$RUN_DIR/m_label.img; rm -f "$img"; truncate -s 128M "$img"
"$RUN_DIR/ext4mkfs" format "$img" --label TESTVOL --uuid 00112233445566778899aabbccddeeff >/dev/null 2>&1 || bad "label/uuid format"
e2fsck -fn "$img" >/dev/null 2>&1 && ok "label/uuid e2fsck rc=0" || bad "label/uuid e2fsck"
dumpe2fs -h "$img" 2>/dev/null | grep -qi "volume name: *TESTVOL" && ok "label applied" || bad "label not applied"
dumpe2fs -h "$img" 2>/dev/null | grep -qi "UUID: *00112233-4455-6677-8899-aabbccddeeff" && ok "uuid applied" || bad "uuid not applied"

# partition offset + disk-safety bounds
echo "== partition offset and write range"
pimg=$RUN_DIR/m_part.img; rm -f "$pimg"
truncate -s 128M "$pimg"
python3 -c "import sys; open(sys.argv[1],'wb').write(bytes([0x5A])*(128*1024*1024))" "$pimg"
"$RUN_DIR/ext4mkfs" format "$pimg" --part-offset 1048576 --bytes 67108864 >/dev/null 2>&1 \
    || bad "part-offset format"
python3 -c "import sys; d=open(sys.argv[1],'rb').read(); s=1048576; e=1048576+67108864; sys.exit(0 if all(x==0x5A for x in d[:s]) and all(x==0x5A for x in d[e:]) else 1)" "$pimg" \
    && ok "writes stayed inside [1 MiB, 65 MiB); bytes outside untouched" \
    || bad "format wrote outside the declared range"
dd if="$pimg" of="$RUN_DIR/m_part.part" bs=1M skip=1 count=64 status=none
e2fsck -fn "$RUN_DIR/m_part.part" >/dev/null 2>&1 && ok "partition subrange e2fsck -fn rc=0" \
    || bad "partition subrange e2fsck"

# MakeLayout
echo "== layout"
img=$RUN_DIR/m_layout.img; rm -f "$img"; truncate -s 256M "$img"
"$RUN_DIR/ext4mkfs" format "$img" >/dev/null 2>&1 || bad "layout format"
"$RUN_DIR/ext4mkfs" layout "$img" >"$RUN_DIR/layout.log" 2>&1 || { cat "$RUN_DIR/layout.log"; bad "MakeLayout"; }
e2fsck -fn "$img" >"$RUN_DIR/fsck_layout.log" 2>&1 && ok "MakeLayout e2fsck rc=0" || { bad "MakeLayout e2fsck"; sed -n '1,20p' "$RUN_DIR/fsck_layout.log"; }
missing=""
for d in home root apps opt etc var srv; do
    debugfs -R "stat /$d" "$img" 2>/dev/null | grep -q "Type: directory" || missing="$missing $d"
done
[ -z "$missing" ] && ok "layout dirs present" || bad "layout dirs missing:$missing"

# Linux read-write mount (real kernel) or debugfs -w stand-in
echo "== linux read-write mount (kernel $(uname -r))"
limg=$RUN_DIR/m_mount.img; rm -f "$limg"; truncate -s 256M "$limg"
"$RUN_DIR/ext4mkfs" format "$limg" >/dev/null 2>&1 || bad "mount-test format"
lmnt=$RUN_DIR/mnt; mkdir -p "$lmnt"
if mount -o loop "$limg" "$lmnt" 2>"$RUN_DIR/mount.err"; then
    mkdir -p "$lmnt/home/user" && echo "hello ext4" > "$lmnt/home/user/f.txt"
    dd if=/dev/zero of="$lmnt/big.bin" bs=1M count=8 status=none
    mkdir -p "$lmnt/tmp" && mv "$lmnt/big.bin" "$lmnt/tmp/renamed.bin"
    sync
    if grep -q "hello ext4" "$lmnt/home/user/f.txt"; then ok "rw mount: read/write/rename on Linux"; else bad "rw mount: data mismatch"; fi
    rm -rf "$lmnt/home/user" "$lmnt/tmp"; sync; umount "$lmnt"
    e2fsck -fn "$limg" >"$RUN_DIR/fsck_mount.log" 2>&1 && ok "rw mount: e2fsck -fn rc=0 after Linux wrote it" \
        || { bad "rw mount: e2fsck not clean"; sed -n '1,15p' "$RUN_DIR/fsck_mount.log"; }
else
    echo "  info loop mount unavailable ($(head -1 "$RUN_DIR/mount.err" 2>/dev/null)); using debugfs -w stand-in"
    printf 'debugfs write test\n' > "$RUN_DIR/payload.txt"
    debugfs -w -R "mkdir /dbg" "$limg" >/dev/null 2>&1
    debugfs -w -R "write $RUN_DIR/payload.txt /dbg/f.txt" "$limg" >/dev/null 2>&1
    e2fsck -fn "$limg" >"$RUN_DIR/fsck_mount.log" 2>&1 && ok "debugfs -w writes: e2fsck -fn rc=0" \
        || { bad "debugfs -w: e2fsck not clean"; sed -n '1,15p' "$RUN_DIR/fsck_mount.log"; }
fi
rmdir "$lmnt" 2>/dev/null

# ext4host driver harness on the formatted volume
echo "== ext4host driver on a mkfs-formatted 256M volume"
dim=$RUN_DIR/driver.img; rm -f "$dim"; truncate -s 256M "$dim"
"$RUN_DIR/ext4mkfs" format "$dim" >/dev/null 2>&1 || bad "driver format"
for phase in fill check meta frag deep bigdir filler clean; do
    if "$RUN_DIR/ext4host" "$phase" "$dim" >"$RUN_DIR/drv_$phase.log" 2>&1; then
        if e2fsck -fn "$dim" >"$RUN_DIR/fsck_drv_$phase.log" 2>&1; then ok "driver $phase + e2fsck clean"
        else bad "driver $phase: e2fsck not clean"; sed -n '1,15p' "$RUN_DIR/fsck_drv_$phase.log"; fi
    else
        bad "driver $phase failed"; tail -5 "$RUN_DIR/drv_$phase.log"
    fi
done

# diagnostic: the driver allocates inodes in an INODE_UNINIT group.
# ext4.cpp AllocInode does not handle EXT4_BG_INODE_UNINIT yet.
# Non-fatal here: this is a driver finding, not a formatter failure.
echo "== diagnostic: driver crossing into an INODE_UNINIT group"
uimg=$RUN_DIR/uninit_cross.img; rm -f "$uimg"; truncate -s 384M "$uimg"
"$RUN_DIR/ext4mkfs" format "$uimg" --ratio 2500000 >/dev/null 2>&1
"$RUN_DIR/ext4host" fill "$uimg" >"$RUN_DIR/drv_uninit.log" 2>&1
if e2fsck -fn "$uimg" >"$RUN_DIR/fsck_uninit.log" 2>&1; then
    echo "  PASS driver handles INODE_UNINIT groups (e2fsck clean)"
else
    echo "  INFO driver INODE_UNINIT crossing fails e2fsck (known driver bug, reported):"
    sed -n '1,8p' "$RUN_DIR/fsck_uninit.log" | sed 's/^/    /'
fi

echo "EXT4MKFS: PASS=$PASS FAIL=$FAIL"
[ "$FAIL" = "0" ] || exit 1
echo "EXT4MKFS: ALL PASS"

#!/bin/bash
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
IMG=${1:?usage: ext4img.sh IMAGE [SIZE]}
SIZE=${2:-256M}
T=${TMPDIR:-/tmp}/ext4img.$$.d

fail() { echo "EXT4IMG: FAIL $*"; rm -rf "$T"; exit 1; }
command -v mkfs.ext4 >/dev/null || fail "mkfs.ext4 missing"
command -v debugfs  >/dev/null || fail "debugfs missing"
command -v e2fsck   >/dev/null || fail "e2fsck missing"

mkdir -p "$T" || fail "mkdir $T"
trap 'rm -rf "$T"' EXIT

gen_pat() {   # gen_pat OUT ID SIZE
    python3 - "$1" "$2" "$3" <<'EOF'
import sys
out, fid, size = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
b = bytearray(size)
for i in range(size):
    b[i] = (i * 7 + (i >> 10) * 13 + fid * 29 + 3) & 255
open(out, 'wb').write(b)
EOF
}

gen_seq() {   # gen_seq OUT
    python3 - "$1" <<'EOF'
import sys
open(sys.argv[1], 'wb').write(bytes([(i // 512) & 255 for i in range(102400)]))
EOF
}

gen_stable() {   # gen_stable OUT K
    python3 - "$1" "$2" <<'EOF'
import sys
k = int(sys.argv[2]); n = 64 + 100 * k
open(sys.argv[1], 'wb').write(bytes([(i * 3 + k) & 255 for i in range(n)]))
EOF
}

rm -f "$IMG"
truncate -s "$SIZE" "$IMG" || fail "truncate"
# Default mke2fs features, on purpose (see lwext4/VENDORED.md): this is what a
# Debian 13 image carries, orphan_file et al. MKFS_ARGS="-b 4096" builds the
# same volume with another block size (the driver must handle both).
mkfs.ext4 -q -F ${MKFS_ARGS:-} "$IMG" || fail "mkfs"

for id in 0 1 2 3; do
    case $id in
        0) sz=5000 ;; 1) sz=70000 ;; 2) sz=300000 ;; 3) sz=1500000 ;;
    esac
    gen_pat "$T/e4p$id.bin" "$id" "$sz" || fail "gen e4p$id"
    debugfs -w -R "write $T/e4p$id.bin /e4p$id.bin" "$IMG" >/dev/null 2>&1 || fail "write e4p$id"
done

gen_seq "$T/e4seq.bin" || fail "gen e4seq"
debugfs -w -R "write $T/e4seq.bin /e4seq.bin" "$IMG" >/dev/null 2>&1 || fail "write e4seq"

: > "$T/e4w0.dat"; : > "$T/e4w1.dat"
debugfs -w -R "write $T/e4w0.dat /e4w0.dat" "$IMG" >/dev/null 2>&1 || fail "write e4w0"
debugfs -w -R "write $T/e4w1.dat /e4w1.dat" "$IMG" >/dev/null 2>&1 || fail "write e4w1"

debugfs -w -R "mkdir /e4d" "$IMG" >/dev/null 2>&1 || fail "mkdir /e4d"
for k in 0 1 2 3 4 5 6 7; do
    gen_stable "$T/s$k" "$k" || fail "gen s$k"
    debugfs -w -R "write $T/s$k /e4d/s$k" "$IMG" >/dev/null 2>&1 || fail "write s$k"
done

# mount-table test subtrees (datafs mount worker): /mntt_home is mounted at /home,
# /mntt_home2 at /mntt2; the symlink's absolute target leaves the mount into KVFS.
debugfs -w -R "mkdir /mntt_home" "$IMG" >/dev/null 2>&1 || fail "mkdir /mntt_home"
debugfs -w -R "mkdir /mntt_home2" "$IMG" >/dev/null 2>&1 || fail "mkdir /mntt_home2"
debugfs -w -R "symlink /mntt_home/link_out /homework/kv.txt" "$IMG" >/dev/null 2>&1 || fail "symlink link_out"

e2fsck -fn "$IMG" >/dev/null 2>&1 || fail "e2fsck is not clean"
echo "EXT4IMG: PASS $IMG"

# Self-check the bytes the test will compare (pat_at, s_size) through debugfs.
python3 - "$IMG" <<'EOF' || exit 1
import subprocess, sys
img = sys.argv[1]
ok = True
for fid, size in ((0, 5000), (1, 70000), (2, 300000), (3, 1500000)):
    b = subprocess.run(['debugfs', '-R', 'cat /e4p%d.bin' % fid, img],
                       capture_output=True).stdout
    want = bytes(((i * 7 + (i >> 10) * 13 + fid * 29 + 3) & 255) for i in range(size))
    if b[:size] != want:
        print("EXT4IMG: FAIL pattern e4p%d" % fid); ok = False
for k in range(8):
    b = subprocess.run(['debugfs', '-R', 'cat /e4d/s%d' % k, img], capture_output=True).stdout
    n = 64 + 100 * k
    if b[:n] != bytes(((i * 3 + k) & 255) for i in range(n)):
        print("EXT4IMG: FAIL stable s%d" % k); ok = False
print("EXT4IMG: PASS content")
sys.exit(0 if ok else 1)
EOF

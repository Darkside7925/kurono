#!/bin/bash
# badblock.sh WT [TAG] - datafs read_cb/write_cb reject a corrupt block number outside the
# KURONO-DATA partition; a rejected write forces the volume read-only and posts the disk-error
# notice. A file whose extent points beyond the partition is read and then written.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: badblock.sh WT [TAG]}; TAG=${2:-badblock}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "badblock: PASS $1"; else echo "badblock: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need sgdisk truncate dd debugfs python3
rm -rf "$P".*; mkdir -p "$P.serve"
PACK="$W/build/pack" DEVKIT=0 DATA_MB=200 KFS=0 bash "$HERE/mkdisk.sh" "$P.img" nvme datafs > "$P.mk" 2>&1 || die "mkdisk, see $P.mk"
extract_part "$P.img" KURONO-DATA "$P.vol"
printf 'hello' > "$P.hello"
debugfs -w -R "write $P.hello /home/user/bad" "$P.vol" > /dev/null 2>&1 || die "debugfs write"
IM=$(debugfs -R 'imap /home/user/bad' "$P.vol" 2>/dev/null)
BLK=$(printf '%s\n' "$IM" | sed -n 's/.*located at block \([0-9]*\), offset \(0x[0-9a-fA-F]*\).*/\1/p')
OFF=$(printf '%s\n' "$IM" | sed -n 's/.*located at block \([0-9]*\), offset \(0x[0-9a-fA-F]*\).*/\2/p')
[ -n "$BLK" ] && [ -n "$OFF" ]; check "found the test file inode (block $BLK offset $OFF)" $?
python3 - "$P.vol" "$BLK" "$OFF" <<'PY'
import sys, struct
p, blk, off = sys.argv[1], int(sys.argv[2]), int(sys.argv[3], 16)
with open(p, 'r+b') as f:
    f.seek(blk * 4096 + off); rec = bytearray(f.read(256))
    eh = rec[40:52]
    magic, entries, mx, depth = struct.unpack_from('<HHHH', eh, 0)
    if magic != 0xF30A or entries < 1 or depth != 0:
        print(f'bad extent header magic={magic:x} entries={entries} depth={depth}'); sys.exit(1)
    # first extent entry at i_block+12: ee_block, ee_len, ee_start_hi, ee_start_lo
    ee = 40 + 12
    struct.pack_into('<H', rec, ee + 6, 0)            # start_hi
    struct.pack_into('<I', rec, ee + 8, 0x00100000)   # start_lo, far outside the 200 MB volume
    f.seek(blk * 4096 + off); f.write(rec)
PY
[ $? = 0 ]; check "test file extent points outside KURONO-DATA" $?
read -r da db <<< "$(part_extent "$P.img" KURONO-DATA)"
dd if="$P.vol" of="$P.img" bs=1M seek=$((da / 2048)) conv=notrunc status=none
cat > "$P.serve/bad.sh" <<'EOS'
#!/busybox sh
B=busybox; say() { echo "[bb] $*" > /dev/kmsg; }
$B cat /home/user/bad > /tmp/got 2>/tmp/e1; say "read rc=$? $($B head -c 90 /tmp/e1)"
$B dd if=/dev/zero of=/home/user/bad bs=4096 count=1 conv=notrunc 2>/tmp/e2; say "write rc=$? $($B head -c 90 /tmp/e2)"
$B sync 2>/tmp/e3; say "sync rc=$? $($B head -c 90 /tmp/e3)"; say BADDONE; $B sleep 60
EOS
read -r SRVPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"; trap 'kill $SRVPID 2>/dev/null' EXIT
STOP_RX='\[bb\] BADDONE' STOP_GRACE=4 bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}" "$P.img" 150 "kurono.datafs.fakereal=1 kurono.boot.nodecide=1 kurono.apthreads=1 kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/bad.sh" > "$P.boot" 2>&1
L="$P.log"
grep -aE '\[datafs\]|\[bb\]|\[power\]|\[ext4\]' "$L" | cut -c1-170 | tail -25
grep -aq '\[datafs\] refused read outside the partition' "$L"; check "read_cb rejected the corrupt block number" $?
grep -aq '\[datafs\] refused write outside the partition' "$L"; check "write_cb rejected the corrupt block number" $?
grep -aq 'on screen: the disk failed, nothing can be saved any more' "$L"; check "a rejected write forced the volume read-only and posted the notice" $?
grep -aq '\[bb\] BADDONE' "$L"; check "the session still ran" $?
[ "$(panic_count "$L")" = 0 ]; check "no panic" $?
[ -n "${KEEP:-}" ] || rm -rf "$P.img" "$P.vol" "$P.hello" "$P.serve" "$P".*
[ $FAILS = 0 ] && echo "badblock: PASS all ($WT $TAG)" || echo "badblock: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]

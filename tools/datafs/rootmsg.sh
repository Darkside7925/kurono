#!/bin/bash
# rootmsg.sh WT [TAG] - an unreadable KURONO root (blkdebug read error on the FAT root sector) must
# say so on screen and block saves; an unreadable DATAFS.CFG while ext4 KURONO-DATA exists must not
# show an empty home (datafs rebuilds the record and serves the volume).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: rootmsg.sh WT [TAG]}; TAG=${2:-rootmsg}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "rootmsg: PASS $1"; else echo "rootmsg: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
rm -rf "$P".*; mkdir -p "$P.serve"
PACK="$W/build/pack" DEVKIT=0 DATA_MB=200 KFS=0 bash "$HERE/mkdisk.sh" "$P.img" nvme datafs > "$P.mk" 2>&1 || die "mkdisk, see $P.mk"
cat > "$P.serve/work.sh" <<'EOS'
#!/busybox sh
B=busybox; say() { echo "[rm] $*" > /dev/kmsg; }
echo marker > /home/user/rootmsg.txt && say "wrote /home/user/rootmsg.txt" || say "write refused"
$B sync; say WORKED; $B sleep 60
EOS
read -r SRVPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"; trap 'kill $SRVPID 2>/dev/null' EXIT
read -r ka kb <<< "$(part_extent "$P.img" KURONO)"
read -r ROOT_LBA CFG_LBA < <(python3 - "$P.img" "$ka" <<'PY'
import struct, sys
p, a = sys.argv[1], int(sys.argv[2])
with open(p, 'rb') as f:
    f.seek(a * 512); b = f.read(512)
rd16 = lambda o: b[o] | (b[o+1] << 8)
rd32 = lambda o: b[o] | (b[o+1] << 8) | (b[o+2] << 16) | (b[o+3] << 24)
bps = rd16(11); spc = b[13]; rsv = rd16(14); nf = b[16]; fsz = rd32(36); root = rd32(44)
data = a + rsv + nf * fsz
root_lba = data + (root - 2) * spc
cfg_cl = 0
with open(p, 'rb') as f:
    c = root
    for _ in range(64):
        if c < 2 or c >= 0x0FFFFFF8: break
        f.seek((data + (c - 2) * spc) * 512); cl = f.read(spc * bps)
        for o in range(0, len(cl), 32):
            if cl[o] == 0: break
            if cl[o] == 0xE5 or (cl[o+11] & 0x0F) == 0x0F or (cl[o+11] & 0x08): continue
            if cl[o:o+11] == b'DATAFS  CFG':
                cfg_cl = ((cl[o+20] | (cl[o+21] << 8)) << 16) | (cl[o+26] | (cl[o+27] << 8)); break
        if cfg_cl: break
        f.seek((a + rsv) * 512 + c * 4); fe = f.read(4)
        c = fe[0] | (fe[1] << 8) | (fe[2] << 16) | (fe[3] << 24)
cfg_lba = data + (cfg_cl - 2) * spc if cfg_cl >= 2 else -1
print(root_lba, cfg_lba)
PY
)
[ "${ROOT_LBA:-0}" -gt 0 ] && [ "${CFG_LBA:-0}" -gt 0 ]; check "root and DATAFS.CFG sectors found ($ROOT_LBA, $CFG_LBA)" $?
REAL="kurono.datafs.fakereal=1"; F="kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT"
echo "== root unreadable"
cp --sparse=always "$P.img" "$P.r.img"
RULE="inject-error.0.event=none,inject-error.0.immediately=true,inject-error.0.iotype=read,inject-error.0.errno=5,inject-error.0.sector=$ROOT_LBA"
BLKDBG="$RULE" STOP_RX='\[rm\] WORKED' STOP_GRACE=2 SNAP_AT_RX='\[power\] on screen: nothing is saved in this session' SNAP_DELAY=1 SNAP_OUT="$P.root.png" bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_root" "$P.r.img" 150 "$F/work.sh $REAL" > "$P.rb" 2>&1
L=${P}_root.log; grep -aE '\[datafs\]|\[power\]|\[persist\]|\[rm\]|\[nss' "$L" | cut -c1-165 | tail -20
grep -aq '\[datafs\] the KURONO root cannot be read' "$L"; check "root unreadable: datafs says so" $?
grep -aq '\[power\] on screen: nothing is saved in this session' "$L"; check "root unreadable: the screen notice is posted" $?
grep -aq '\[rm\] WORKED' "$L"; check "root unreadable: the session still runs" $?
[ "$(panic_count "$L")" = 0 ]; check "root unreadable: no panic" $?
extract_part "$P.r.img" KURONO-DATA "$P.vol"
debugfs -R 'stat /home/user/rootmsg.txt' "$P.vol" 2>/dev/null | grep -q 'Inode:'; r=$?
[ $r -ne 0 ]; check "root unreadable: the write was not saved to KURONO-DATA" $?
mdir -b -i "$P.r.img@@$((ka * 512))" :: 2>/dev/null | grep -qw KURONO.KFS; r=$?
[ $r -ne 0 ]; check "root unreadable: no KURONO.KFS was written" $?

echo "== DATAFS.CFG unreadable, ext4 volume present"
cp --sparse=always "$P.img" "$P.c.img"
RULE="inject-error.0.event=none,inject-error.0.immediately=true,inject-error.0.iotype=read,inject-error.0.errno=5,inject-error.0.sector=$CFG_LBA"
BLKDBG="$RULE" STOP_RX='\[rm\] WORKED' STOP_GRACE=2 bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_cfg" "$P.c.img" 150 "$F/work.sh $REAL" > "$P.cb" 2>&1
L=${P}_cfg.log; grep -aE '\[datafs\]|\[power\]|\[persist\]|\[rm\]' "$L" | cut -c1-165 | tail -20
grep -aq '\[datafs\] DATAFS.CFG was lost: the files are on KURONO-DATA' "$L"; check "DATAFS.CFG unreadable: the record was rebuilt and the session served" $?
grep -aq '\[datafs\] Active: the mount table serves the' "$L"; check "DATAFS.CFG unreadable: ext4 serves the home" $?
extract_part "$P.c.img" KURONO-DATA "$P.vol"
debugfs -R 'stat /home/user/rootmsg.txt' "$P.vol" 2>/dev/null | grep -q 'Inode:'; r=$?
[ $r -eq 0 ]; check "DATAFS.CFG unreadable: the write reached KURONO-DATA" $?
[ "$(panic_count "$L")" = 0 ]; check "DATAFS.CFG unreadable: no panic" $?
[ -n "${KEEP:-}" ] || rm -rf "$P.img" "$P.r.img" "$P.c.img" "$P.vol" "$P.serve" "$P".img.*
[ $FAILS = 0 ] && echo "rootmsg: PASS all ($WT $TAG)" || echo "rootmsg: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]

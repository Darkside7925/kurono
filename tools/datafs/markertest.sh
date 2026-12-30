#!/bin/bash
# markertest.sh WT [TAG] - the install marker decides "unfinished install" only when its magic,
# CRC32 and the KURONO partition's own unique GUID all match. A finished install with its root,
# first sector or FAT wiped is not an unfinished install either.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: markertest.sh WT [TAG]}; TAG=${2:-markertest}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "markertest: PASS $1"; else echo "markertest: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need sgdisk python3 mcopy mmd truncate dd
rm -rf "$P".*; mkdir -p "$P"
PACK="$W/build/pack" DEVKIT=0 DATA_MB=128 KFS=0 bash "$HERE/mkdisk.sh" "$P.base" nvme datafs > "$P.mk" 2>&1 || die "mkdisk, see $P.mk"
# setup stick
sz=$(stat -c%s "$W/build/kurono.elf"); kb=$(stat -c%s "$W/build/kurono_base.elf"); wb=0; [ -f "$W/build/boot/WALLS.PAK" ] && wb=$(stat -c%s "$W/build/boot/WALLS.PAK"); mb=$(( (sz + kb + wb) / 1048576 + 32 ))
truncate -s $((mb * 1048576)) "$P.spart"; mkfs.fat -F 32 -n KURONOSET "$P.spart" > /dev/null || die mkfs.fat
export MTOOLS_SKIP_CHECK=1
mmd -i "$P.spart" ::EFI ::EFI/BOOT ::boot
mcopy -i "$P.spart" "$W/build/boot/kurono_setup_file.efi" ::EFI/BOOT/BOOTX64.EFI
mcopy -i "$P.spart" "$W/build/kurono.elf" ::boot/kurono.elf
mcopy -i "$P.spart" "$W/build/kurono_base.elf" ::boot/kurono_base.elf
[ -f "$W/build/boot/WALLS.PAK" ] && mcopy -i "$P.spart" "$W/build/boot/WALLS.PAK" ::boot/WALLS.PAK
python3 "$HERE/../kboot/mkkboot.py" "$P.kb"
printf '%s\n' "kurono.datafs.fakereal=1 kurono.boot.nodecide=1 kurono.apthreads=1 kurono.installer=1 kurono.installer.auto=1 kurono.setup.linux=none kurono.setup.download=0 kurono.setup.hold=layout" > "$P.kf"
mcopy -i "$P.spart" "$P.kb" ::KBOOT.CFG; mcopy -i "$P.spart" "$P.kf" ::KFLAGS.TXT
truncate -s $(( (mb + 2) * 1048576 )) "$P.stick"
sgdisk -o -n 1:2048:+$((mb * 2048)) -t 1:ef00 -c 1:SETUP "$P.stick" > /dev/null
dd if="$P.spart" of="$P.stick" bs=1M seek=1 conv=notrunc status=none
rm -f "$P.spart"
read -r ka kb <<< "$(part_extent "$P.base" KURONO)"
K1=$(sgdisk -i 1 "$P.base" | awk -F': ' '/Partition unique GUID/ { print tolower($2) }' | tr -d ' ')
K2=$(sgdisk -i 2 "$P.base" | awk -F': ' '/Partition unique GUID/ { print tolower($2) }' | tr -d ' ')
[ -n "$K1" ] && [ -n "$K2" ]; check "KURONO and KURONO-DATA unique GUIDs read ($K1)" $?
marker() {   # IMG GUID MODE(normal|badcrc)
python3 - "$1" "$ka" "$2" "$3" <<'PY'
import sys, uuid, zlib, struct
p, ka, guid, mode = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4]
b = bytearray(512)
b[0:16] = b"KURONO-INSTALL-1"
b[16:32] = uuid.UUID(guid).bytes_le if guid.count('-') == 4 else bytes.fromhex(guid)
crc = zlib.crc32(b[:32]) & 0xffffffff
if mode == 'badcrc': crc ^= 0x12345678
struct.pack_into('<I', b, 32, crc)
with open(p, 'r+b') as f: f.seek((ka + 12) * 512); f.write(b)
PY
}
wipe_root() { python3 - "$1" "$ka" <<'PY'
import sys, struct
p, a = sys.argv[1], int(sys.argv[2])
with open(p, 'r+b') as f:
    f.seek(a * 512); b = f.read(512)
    rd16 = lambda o: b[o] | (b[o+1] << 8); rd32 = lambda o: b[o] | (b[o+1] << 8) | (b[o+2] << 16) | (b[o+3] << 24)
    bps, spc, rsv, nf, fsz, root = rd16(11), b[13], rd16(14), b[16], rd32(36), rd32(44)
    data = a + rsv + nf * fsz; root_lba = data + (root - 2) * spc
    f.seek(root_lba * 512); f.write(bytes(spc * bps))
PY
}
wipe_fat() { python3 - "$1" "$ka" <<'PY'
import sys
p, a = sys.argv[1], int(sys.argv[2])
with open(p, 'r+b') as f:
    f.seek(a * 512); b = f.read(512)
    rsv = b[14] | (b[15] << 8)
    f.seek((a + rsv) * 512); f.write(bytes(512))
PY
}
boot_case() {   # NAME EXPECTED_REGEX
    local st=$P.$1.img
    MTOOLS_SKIP_CHECK=1 mcopy -o -i "$P.stick@@1048576" "$P.kb" ::KBOOT.CFG || die "reset KBOOT.CFG"
    STOP_RX='\[installer\] KURONO partition' STOP_GRACE=0.3 EFI=1 STICK="$P.stick" bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_$1" "$st" 120 "" > "$P.$1.boot" 2>&1
    local L=${P}_$1.log
    grep -aE '\[installer\] KURONO partition|\[setup\] page' "$L" | cut -c1-160 | tail -4
    grep -aqE "$2" "$L"; local r=$?
    check "$1: $3" $r
}
# non-working base: wipe first 8 sectors, optional marker
mknon() { cp --sparse=always "$P.base" "$P.$1.img"; python3 - "$P.$1.img" "$ka" <<'PY'
import sys
p, a = sys.argv[1], int(sys.argv[2])
with open(p, 'r+b') as f: f.seek(a * 512); f.write(bytes(4096))
PY
}
mknon good; marker "$P.good.img" "$K1" normal
boot_case good 'unfinished install \(marker matches\)' 'marker matches: called unfinished'
mknon badguid; marker "$P.badguid.img" "11111111-2222-3333-4444-555555555555" normal
boot_case badguid 'no valid marker \(real reinstall only\)' 'wrong guid: not unfinished'
mknon badcrc; marker "$P.badcrc.img" "$K1" badcrc
boot_case badcrc 'no valid marker \(real reinstall only\)' 'wrong CRC: not unfinished'
mknon otherguid; marker "$P.otherguid.img" "$K2" normal
boot_case otherguid 'no valid marker \(real reinstall only\)' 'another partition marker: not unfinished'
# finished install wiped in various ways: marker is the cleared zeros the install leaves
cp --sparse=always "$P.base" "$P.rootzero.img"; wipe_root "$P.rootzero.img"
boot_case rootzero 'no valid marker \(real reinstall only\)' 'root cluster zeroed: not unfinished'
cp --sparse=always "$P.base" "$P.firstzero.img"; python3 - "$P.firstzero.img" "$ka" <<'PY'
import sys
p,a=sys.argv[1],int(sys.argv[2]); f=open(p,'r+b'); f.seek(a*512); f.write(bytes(512)); f.close()
PY
boot_case firstzero 'no valid marker \(real reinstall only\)' 'first sector zeroed: not unfinished'
cp --sparse=always "$P.base" "$P.fatzero.img"; wipe_fat "$P.fatzero.img"
boot_case fatzero 'no valid marker \(real reinstall only\)' 'FAT zeroed: not unfinished'
[ -n "${KEEP:-}" ] || rm -rf "$P.base" "$P".img "$P".img.* "$P".good.img "$P".badguid.img "$P".badcrc.img "$P".otherguid.img "$P".rootzero.img "$P".firstzero.img "$P".fatzero.img "$P.stick" "$P.kb" "$P.kf" "$P".*
[ $FAILS = 0 ] && echo "markertest: PASS all ($WT $TAG)" || echo "markertest: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]

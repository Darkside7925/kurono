#!/bin/bash
# install4k.sh WT [TAG] - a whole install, first boot, e2fsck and fsck.fat on a 4096-byte-sector
# nvme (logical_block_size=4096,physical_block_size=4096), or a clear refusal before any write if
# the rest of the installer/EFI loader cannot use it.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: install4k.sh WT [TAG]}; TAG=${2:-install4k}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "install4k: PASS $1"; else echo "install4k: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need sgdisk e2fsck fsck.fat losetup mcopy mdir truncate dd qemu-system-x86_64
rm -rf "$P".*; mkdir -p "$P"
# 2 GiB 4K-sector disk, empty GPT; GPT LBAs are in 4K sectors (created on a 4K loop device)
truncate -s 2G "$P.img"
LO=$(losetup -b 4096 --find --show "$P.img") || die "losetup -b 4096"
sgdisk -o "$LO" > /dev/null || { losetup -d "$LO"; die "sgdisk -o 4k"; }
losetup -d "$LO"
part4k() {   # IMG NAME -> "start last" 4K gpt LBAs
python3 - "$1" "$2" <<'PY'
import os, sys, struct
p, name = sys.argv[1], sys.argv[2]
SS = 4096
fd = os.open(p, os.O_RDONLY)
h = os.pread(fd, 92, SS)
if h[:8] != b'EFI PART': sys.exit(1)
el, ne, es = struct.unpack_from('<QII', h, 72)
raw = os.pread(fd, ne * es, el * SS)
os.close(fd)
for i in range(ne):
    e = raw[i * es:(i + 1) * es]
    if e[:16] == b'\0' * 16: continue
    n = e[56:128].decode('utf-16le', 'replace').split('\0')[0]
    if n == name:
        st, la = struct.unpack_from('<QQ', e, 32)
        print(st, la); sys.exit(0)
sys.exit(1)
PY
}
hash_img() { python3 - "$1" <<'PY'
import os, sys, hashlib, struct
p = sys.argv[1]; fd = os.open(p, os.O_RDONLY); size = os.fstat(fd).st_size; h = hashlib.sha256()
pos = 0
while pos < size:
    try: d = os.lseek(fd, pos, os.SEEK_DATA)
    except OSError: break
    if d >= size: break
    try: e = os.lseek(fd, d, os.SEEK_HOLE)
    except OSError: e = size
    e = min(e, size)
    while d < e:
        n = min(1 << 20, e - d); b = os.pread(fd, n, d)
        h.update(struct.pack('<Q', d)); h.update(struct.pack('<Q', len(b))); h.update(b); d += len(b)
    pos = e
os.close(fd)
print(h.hexdigest())
PY
}
hash_img "$P.img" > "$P.before"
# setup stick, as a user would make it
sz=$(stat -c%s "$W/build/kurono.elf"); kb=$(stat -c%s "$W/build/kurono_base.elf"); wb=0; [ -f "$W/build/boot/WALLS.PAK" ] && wb=$(stat -c%s "$W/build/boot/WALLS.PAK"); mb=$(( (sz + kb + wb) / 1048576 + 32 ))
truncate -s $((mb * 1048576)) "$P.spart"; mkfs.fat -F 32 -n KURONOSET "$P.spart" > /dev/null || die mkfs.fat
export MTOOLS_SKIP_CHECK=1
mmd -i "$P.spart" ::EFI ::EFI/BOOT ::boot
mcopy -i "$P.spart" "$W/build/boot/kurono_setup_file.efi" ::EFI/BOOT/BOOTX64.EFI || die loader
mcopy -i "$P.spart" "$W/build/kurono.elf" ::boot/kurono.elf || die kernel
mcopy -i "$P.spart" "$W/build/kurono_base.elf" ::boot/kurono_base.elf || die base
[ -f "$W/build/boot/WALLS.PAK" ] && mcopy -i "$P.spart" "$W/build/boot/WALLS.PAK" ::boot/WALLS.PAK
python3 "$HERE/../kboot/mkkboot.py" "$P.kb" || die mkkboot
printf '%s\n' "kurono.datafs.fakereal=1 kurono.boot.nodecide=1 kurono.apthreads=1 kurono.installer=1 kurono.installer.auto=1 kurono.setup.linux=none kurono.setup.download=0 kurono.setup.firstboot=test" > "$P.kf"
mcopy -i "$P.spart" "$P.kb" ::KBOOT.CFG; mcopy -i "$P.spart" "$P.kf" ::KFLAGS.TXT
truncate -s $(( (mb + 2) * 1048576 )) "$P.stick"
sgdisk -o -n 1:2048:+$((mb * 2048)) -t 1:ef00 -c 1:SETUP "$P.stick" > /dev/null
dd if="$P.spart" of="$P.stick" bs=1M seek=1 conv=notrunc status=none
rm -f "$P.spart"
NVME_BS=4096 STOP_RX='\[setup\] (install done|page error)|\[installer\] plan refused' STOP_GRACE=8 EFI=1 STICK="$P.stick" bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_setup" "$P.img" 240 "" > "$P.sb" 2>&1
L=${P}_setup.log; grep -aE '\[installer\]|\[datafs\]|\[setup\]' "$L" | cut -c1-170 | tail -25
if grep -aq '\[setup\] install done' "$L"; then
    check "4K install finished" 0
    check "4K: no panic" "$(panic_count "$L")"
    e=$(part4k "$P.img" KURONO); [ -n "$e" ] || { check "4K: KURONO present" 1; e="1 1"; }
    l=$(losetup --find --show --sector-size 4096 --offset $((${e% *} * 4096)) --sizelimit $(((${e#* } - ${e% *} + 1) * 4096)) -r "$P.img")
    fsck.fat -n "$l" > "$P.fat" 2>&1; r=$?; losetup -d "$l"; [ $r = 0 ] || tail -8 "$P.fat"
    check "4K: fsck.fat -n KURONO rc=$r" $r
    # first boot through the installed EFI loader on the 4K disk
    printf '%s\n' "kurono.datafs.fakereal=1 kurono.boot.nodecide=1 kurono.apthreads=1 kurono.ken.enforce=0 kurono.setup.download=0 kurono.gui.run=settings kurono.power.test=shutdown kurono.power.test.delay=12000" > "$P.kf2"
    l=$(losetup --find --show --sector-size 4096 --offset $((${e% *} * 4096)) --sizelimit $(((${e#* } - ${e% *} + 1) * 4096)) "$P.img")
    MTOOLS_SKIP_CHECK=1 mcopy -o -i "$l" "$P.kf2" ::KFLAGS.TXT || check "4K: KFLAGS.TXT written" 1
    losetup -d "$l"
    NVME_BS=4096 EFI=1 bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_boot" "$P.img" 180 "" > "$P.bb" 2>&1
    L2=${P}_boot.log; grep -aE '\[datafs\]|\[power\]|\[setup\]|ERR:' "$L2" | cut -c1-170 | tail -15
    grep -aq '\[datafs\] Active: the mount table serves the' "$L2"; check "4K first boot: the data volume is served" $?
    grep -aq '\[power\] powering the machine off' "$L2"; check "4K first boot: powered off" $?
    e2=$(part4k "$P.img" KURONO-DATA); [ -n "$e2" ] || { check "4K: KURONO-DATA present" 1; e2="1 1"; }
    l=$(losetup --find --show --sector-size 4096 --offset $((${e2% *} * 4096)) --sizelimit $(((${e2#* } - ${e2% *} + 1) * 4096)) -r "$P.img")
    e2fsck -fn "$l" > "$P.fsck" 2>&1; r=$?; losetup -d "$l"; [ $r = 0 ] || tail -8 "$P.fsck"
    check "4K: e2fsck -fn KURONO-DATA rc=$r" $r
else
    grep -aq '\[installer\] plan refused' "$L"; check "4K: the setup refused the disk" $?
    grep -aqiE 'plan refused.*(4K|4096|sector|EFI|loader)|(4K|4096|sector|EFI|loader).*plan refused' "$L"; check "4K: refusal names the 4K/EFI reason" $?
    [ "$(hash_img "$P.img")" = "$(cat "$P.before")" ]; check "4K: refused disk is byte-identical" $?
fi
[ -n "${KEEP:-}" ] || rm -rf "$P.img" "$P.stick" "$P.kb" "$P.kf" "$P.kf2" "$P".img.* "$P".*
[ $FAILS = 0 ] && echo "install4k: PASS all ($WT $TAG)" || echo "install4k: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]

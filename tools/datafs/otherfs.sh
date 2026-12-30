#!/bin/bash
# otherfs.sh WT [TAG] - XFS, LUKS and btrfs magic on a KURONO-named partition is another
# filesystem; the setup refuses it and leaves the image byte-identical. A blank partition is
# still offered as not a working install.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: otherfs.sh WT [TAG]}; TAG=${2:-otherfs}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "otherfs: PASS $1"; else echo "otherfs: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need sgdisk mkfs.fat mcopy mmd truncate dd python3 cmp
rm -rf "$P".*; mkdir -p "$P"
PACK="$W/build/pack" DEVKIT=0 PARTSZ_MB=512 DATA_MB=200 KFS=0 bash "$HERE/mkdisk.sh" "$P.base" nvme datafs > "$P.mk" 2>&1 || die "mkdisk, see $P.mk"
sgdisk -t 1:0700 "$P.base" > /dev/null || die "KURONO type 0700"
# setup stick
sz=$(stat -c%s "$W/build/kurono.elf"); kb=$(stat -c%s "$W/build/kurono_base.elf"); wb=0; [ -f "$W/build/boot/WALLS.PAK" ] && wb=$(stat -c%s "$W/build/boot/WALLS.PAK"); mb=$(( (sz + kb + wb) / 1048576 + 32 ))
truncate -s $((mb * 1048576)) "$P.spart"; mkfs.fat -F 32 -n KURONOSET "$P.spart" > /dev/null || die mkfs.fat
export MTOOLS_SKIP_CHECK=1
mmd -i "$P.spart" ::EFI ::EFI/BOOT ::boot
mcopy -i "$P.spart" "$W/build/boot/kurono_setup_file.efi" ::EFI/BOOT/BOOTX64.EFI || die loader
mcopy -i "$P.spart" "$W/build/kurono.elf" ::boot/kurono.elf || die kernel
mcopy -i "$P.spart" "$W/build/kurono_base.elf" ::boot/kurono_base.elf || die base
[ -f "$W/build/boot/WALLS.PAK" ] && mcopy -i "$P.spart" "$W/build/boot/WALLS.PAK" ::boot/WALLS.PAK
python3 "$HERE/../kboot/mkkboot.py" "$P.kb" || die mkkboot
truncate -s $(( (mb + 2) * 1048576 )) "$P.stick"
sgdisk -o -n 1:2048:+$((mb * 2048)) -t 1:ef00 -c 1:SETUP "$P.stick" > /dev/null
dd if="$P.spart" of="$P.stick" bs=1M seek=1 conv=notrunc status=none; rm -f "$P.spart"
read -r KF KL <<< "$(part_extent "$P.base" KURONO)"
KSZ=$(( (KL - KF + 1) * 512 )); KOFF=$(( KF * 512 ))
fill_part() { # IMG MODE
  if [ "$2" = zero ]; then
    dd if=/dev/zero of="$1" bs=1M iflag=count_bytes seek=$KOFF oflag=seek_bytes count=$KSZ conv=notrunc status=none
  else
    dd if=/dev/urandom of="$1" bs=1M seek=$((KOFF / 1048576)) count=$((KSZ / 1048576)) conv=notrunc status=none
  fi
}
magic() { python3 - "$1" "$KOFF" "$3" "$2" <<'PY'
import sys
p, base, off, hx = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
b = bytes.fromhex(hx)
with open(p, 'r+b') as f: f.seek(base + off); f.write(b)
PY
}
case_run() { # NAME MODE MAGIC_HEX MAGIC_OFF KIND
  local name=$1 mode=$2 magic_hex=$3 moff=$4 kind=$5 img=$P.$1.img log
  cp --sparse=always "$P.base" "$img"
  fill_part "$img" "$mode"
  if [ -n "$magic_hex" ]; then magic "$img" "$magic_hex" "$moff" || die "$name: magic not written"; fi
  cp --sparse=always "$img" "$P.$1.before"
  python3 "$HERE/../kboot/mkkboot.py" "$P.kb"
  printf '%s\n' "kurono.datafs.fakereal=1 kurono.boot.nodecide=1 kurono.apthreads=1 kurono.installer=1 kurono.installer.auto=1 kurono.setup.linux=none kurono.setup.download=0 kurono.setup.hold=layout" > "$P.kf"
  mcopy -o -i "$P.stick@@1048576" "$P.kb" ::KBOOT.CFG; mcopy -o -i "$P.stick@@1048576" "$P.kf" ::KFLAGS.TXT
  STOP_RX='\[installer\] KURONO partition' STOP_GRACE=0.4 EFI=1 STICK="$P.stick" \
    bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_$name" "$img" 120 "" > "$P.$name.boot" 2>&1
  log="$R/${WT}_${TAG}_$name.log"
  grep -aE '\[installer\] KURONO partition|\[installer\] plan refused' "$log" | tr -d '\0' | tail -6
  if [ "$kind" = other ]; then
    grep -aq 'KURONO partition holds another filesystem; refused' "$log"; check "$name: called another filesystem and refused" $?
    grep -aq '\[installer\] plan refused' "$log"; check "$name: plan refused" $?
  else
    grep -aq 'KURONO partition is not a working install; no valid marker' "$log"; check "$name: blank still offered as unfinished" $?
    ! grep -aq 'holds another filesystem; refused' "$log"; check "$name: blank not called another filesystem" $?
  fi
  [ "$(panic_count "$log")" = 0 ]; check "$name: no panic" $?
  cmp -s "$img" "$P.$1.before"; check "$name: whole image byte-identical" $?
  rm -f "$img" "$P.$1.before"
}
case_run xfs_zero zero 58465342 0 other
case_run luks_zero zero 4c554b53babe 0 other
case_run btrfs_zero zero 5f42485266535f4d 65600 other
case_run xfs_random random 58465342 0 other
case_run blank zero "" 0 blank
[ -n "${KEEP:-}" ] || rm -rf "$P.base" "$P.stick" "$P.kb" "$P.kf" "$P".img "$P".*
[ $FAILS = 0 ] && echo "otherfs: PASS all ($WT $TAG)" || echo "otherfs: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]

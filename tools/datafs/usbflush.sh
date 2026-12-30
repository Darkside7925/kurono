#!/bin/bash
# usbflush.sh WT [TAG] - R8: a usb disk whose SYNCHRONIZE CACHE fails still installs (the flush is
# logged once and accepted); fsck.fat and e2fsck are clean.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: usbflush.sh WT [TAG]}; TAG=${2:-usbflush}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "usbflush: PASS $1"; else echo "usbflush: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need qemu-system-x86_64 grub-mkrescue truncate dd sgdisk e2fsck fsck.fat
rm -rf "$P".*; mkdir -p "$P"
truncate -s 2G "$P.img"; l=$(losetup --find --show "$P.img"); sgdisk -o "$l" > /dev/null; losetup -d "$l"
RULE='inject-error.0.event=none,inject-error.0.immediately=true,inject-error.0.iotype=flush,inject-error.0.errno=5'
KERNEL="$W/build/kurono.elf" BUS=usb BLKDBG="$RULE" STOP_RX='\[setup\] install done' STOP_GRACE=6 \
  bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_inst" "$P.img" 180 \
  "kurono.installer=1 kurono.installer.auto=1 kurono.setup.linux=none kurono.setup.download=0" > "$P.boot" 2>&1
L="$R/${WT}_${TAG}_inst.log"
grep -aE '\[installer\]|\[setup\]|usb' "$L" | tr -d '\0' | tail -30
grep -aq '\[setup\] install done in' "$L"; check "usb install finished" $?
[ "$(panic_count "$L")" = 0 ]; check "no panic" $?
n=$(grep -ac 'this usb disk refused the flush; continuing' "$L"); [ "$n" -eq 1 ]; check "usb flush refusal logged once ($n)" $?
! grep -aq 'flushing the .* failed\|the disk did not confirm' "$L"; check "the usb flush refusal was accepted" $?
sgdisk -p "$P.img" 2>/dev/null | grep -q 'KURONO'; check "KURONO partition created" $?
sgdisk -p "$P.img" 2>/dev/null | grep -q 'KURONO-DATA'; check "KURONO-DATA partition created" $?
e=$(part_extent "$P.img" KURONO-DATA); [ -n "$e" ] || e="1 1"; read -r da db <<< "$e"
l=$(losetup --find --show --offset $((da * 512)) --sizelimit $(((db - da + 1) * 512)) -r "$P.img")
e2fsck -fn "$l" > "$P.data.fsck" 2>&1; r=$?; losetup -d "$l"; [ $r -eq 0 ] || tail -6 "$P.data.fsck"
check "e2fsck -fn KURONO-DATA rc=$r" $r
e=$(part_extent "$P.img" KURONO); read -r ka kb <<< "$e"
l=$(losetup --find --show --offset $((ka * 512)) --sizelimit $(((kb - ka + 1) * 512)) -r "$P.img")
fsck.fat -n "$l" > "$P.fat.fsck" 2>&1; r=$?; losetup -d "$l"; [ $r -eq 0 ] || tail -6 "$P.fat.fsck"
check "fsck.fat -n KURONO rc=$r" $r
[ -n "${KEEP:-}" ] || rm -rf "$P.img" "$P".img.* "$P".*
[ $FAILS = 0 ] && echo "usbflush: PASS all ($WT $TAG)" || echo "usbflush: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]

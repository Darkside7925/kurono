#!/bin/bash
# uses tools/qemu-test/realhw/mkdisk_local.sh when the backup blob is readable, otherwise the same
# partition numbers from its README/fresh.sh
set -e
img=${1:?usage: mkowner.sh IMG}
HERE=$(cd "$(dirname "$0")" && pwd)
src=$HOME/kw/kurono-backup-20261125/nvme0n1-gpt-before-delete.bin
if [ -r "$src" ]; then
    W=$(mktemp -d $HOME/kw/runs/gpmk.XXXXXX)
    trap 'rm -rf "$W"' EXIT
    W=$W bash "$HERE/../qemu-test/realhw/mkdisk_local.sh" "$img" >/dev/null
    exit 0
fi
rm -f "$img"; truncate -s 2048408248320 "$img"
sgdisk -a 1 \
  -n 1:2048:534527 -t 1:ef00 -c "1:EFI system partition" \
  -n 2:534528:567295 -t 2:0c01 -c "2:Microsoft reserved partition" \
  -n 3:567296:34121727 -t 3:0700 -c 3:WININSTALL \
  -n 4:34121728:3429306367 -t 4:0700 -c "4:Basic data partition" \
  -n 6:3484700672:3486701567 -t 6:ef00 -c 6:ESPLINUX \
  -n 7:3486701568:3970291711 -t 7:8300 -c 7:debian \
  -n 8:3970291712:3996700671 -t 8:8200 -c 8:swap \
  -n 9:3996700672:4000796671 -t 9:2700 -c 9:WinRE "$img" >/dev/null
LOOP=""
cleanup() { for l in $LOOP; do losetup -d "$l" 2>/dev/null || true; done; }
trap cleanup EXIT
mk() {
    local s=$1 c=$2; shift 2
    local l
    l=$(losetup --find --show --offset $((s * 512)) --sizelimit $((c * 512)) "$img")
    LOOP="$LOOP $l"
    "$@" "$l" >/dev/null 2>&1
}
mk 2048 532480 mkfs.vfat -F 32 -n SYSTEM
mk 567296 33554432 mkfs.vfat -F 32 -n WININSTALL
mk 34121728 3395184640 mkntfs -F -Q -L Windows
mk 3484700672 2000896 mkfs.vfat -F 32 -n ESPLINUX
mk 3486701568 483590144 mkfs.ext4 -q -F -E lazy_itable_init=1,lazy_journal_init=1,nodiscard -L debian
mk 3970291712 26408960 mkswap
mk 3996700672 4096000 mkntfs -F -Q -L WinRE
printf MZ > "$img.mz"
mmd -i "$img@@$((2048 * 512))" ::EFI ::EFI/Microsoft ::EFI/Microsoft/Boot
mcopy -i "$img@@$((2048 * 512))" "$img.mz" ::EFI/Microsoft/Boot/bootmgfw.efi
mmd -i "$img@@$((3484700672 * 512))" ::EFI ::EFI/debian
mcopy -i "$img@@$((3484700672 * 512))" "$img.mz" ::EFI/debian/grubx64.efi
rm -f "$img.mz"

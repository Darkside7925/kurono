#!/bin/bash
# install.sh WT [nvme|sata] [TAG]
#
# Fresh install with the auto driver on a compact "realhw-style" disk (no real
# disk, no loop devices: every filesystem is made in a file and dd'd into its
# partition):
#   p1 SYSTEM     EF00 FAT32  (Windows EFI bootmgr)
#   p2 WININSTALL 0700 FAT32
#   p3 Windows    0700 NTFS
#   p4 ESPLINUX   EF00 FAT32  (debian grubx64)
#   p5 debian     8300 ext4
#   p6 SWAP       8200 swap
#   p7 WinRE      2700 NTFS
#   + 6 GiB free gap
# Steps:
#   install boot  WT's installer kernel (build/kurono.elf, carries the EFI
#                 payloads and the pack) with kurono.installer=1
#                 kurono.installer.auto=1 kurono.setup.linux=none, waits for
#                 "[setup] install done".
#   checks        KURONO (FAT32) and KURONO-DATA (ext4) exist; fsck.fat -n clean;
#                 e2fsck -fn KURONO-DATA rc 0; DATAFS.CFG state=ready with the
#                 KURONO-DATA PARTUUID; KURONO has EFI/BOOT/BOOTX64.EFI; the
#                 seven pre-existing partitions are byte-identical (sha256 of
#                 every byte + GPT entry metadata).
#   first boot    WT's desktop kernel (build/kurono_base.elf) on the installed
#                 disk with a gui.script check: layout dirs exist, writes
#                 /home/user/install_rig.txt + /apps/install_rig.txt, clean
#                 power-off; then e2fsck -fn KURONO-DATA rc 0, debugfs sees the
#                 marker, other partitions still byte-identical.
#
# Env: GAP_MB=6144, OFFDELAY=15000, SECS=200, KEEP=1 keeps the disk image,
#      INSTALL_LAYOUT=datafs|kfs (default datafs: checks KURONO-DATA + DATAFS.CFG
#      and the marker on KURONO-DATA; kfs: checks the old KURONO.KFS layout and
#      no KURONO-DATA/DATAFS.CFG), EXTRA_FLAGS="..." appended to both boots.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"

WT=${1:?usage: install.sh WT [nvme|sata] [TAG]}
BUS=${2:-nvme}
TAG=${3:-install}
case "$BUS" in nvme|sata) ;; *) die "bus must be nvme or sata" ;; esac
LAYOUT=${INSTALL_LAYOUT:-datafs}
case "$LAYOUT" in datafs|kfs) ;; *) die "INSTALL_LAYOUT must be datafs or kfs" ;; esac
W=$(wt_dir "$WT")
KERNEL_BASE=$W/build/kurono_base.elf
KERNEL_INST=${KERNEL_INST:-$W/build/kurono.elf}
[ -f "$KERNEL_BASE" ] || die "kernel not found: $KERNEL_BASE (build $WT first)"
[ -f "$KERNEL_INST" ] || die "installer kernel not found: $KERNEL_INST (build $WT first)"
GAP_MB=${GAP_MB:-6144}
OFFDELAY=${OFFDELAY:-15000}
SECS=${SECS:-200}
EXTRA_FLAGS=${EXTRA_FLAGS:-}
IMG=$R/datafs_${WT}_${TAG}_${BUS}.img
need sgdisk mkfs.fat mkntfs mkswap mkfs.ext4 e2fsck fsck.fat dd truncate mmd mcopy mdir mtype python3 sha256sum

FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "install: PASS $1"; else echo "install: FAIL $1"; FAILS=$((FAILS + 1)); fi; }

T=$(mktemp -d "$R/install.XXXXXX") || die "mktemp"
cleanup() { rm -rf "$T"; }
trap cleanup EXIT

# compact realhw-style disk
echo "install: building realhw-style disk $IMG"
NAMES=(SYSTEM WININSTALL Windows ESPLINUX debian SWAP WinRE)
TYPES=(EF00 0700 0700 EF00 8300 8200 2700)
SIZES_MB=(64 64 128 64 128 32 64)
CUR=2048
GPTARGS=()
for i in "${!NAMES[@]}"; do
    SECT=$(( ${SIZES_MB[$i]} * 2048 ))
    GPTARGS+=(-n "$((i + 1)):$CUR:+$SECT" -t "$((i + 1)):${TYPES[$i]}" -c "$((i + 1)):${NAMES[$i]}")
    CUR=$((CUR + SECT))
done
GAP=$((GAP_MB * 2048))
TOTAL=$((CUR + GAP + 2048))
rm -f "$IMG"
truncate -s $((TOTAL * 512)) "$IMG" || die "truncate disk"
sgdisk -o "${GPTARGS[@]}" "$IMG" >/dev/null || die "sgdisk create"

mkfs_fat_img() {  # mkfs_fat_img MB LABEL OUT
    truncate -s $(( $1 * 1048576 )) "$3"
    mkfs.fat -F 32 -n "$2" "$3" >/dev/null
}
mkfs_fat_img 64 SYSTEM "$T/p1.img"
export MTOOLS_SKIP_CHECK=1
mmd -i "$T/p1.img" ::EFI ::EFI/Microsoft ::EFI/Microsoft/Boot
printf 'MZ' > "$T/mz"
mcopy -i "$T/p1.img" "$T/mz" ::EFI/Microsoft/Boot/bootmgfw.efi
mkfs_fat_img 64 WININSTALL "$T/p2.img"
mcopy -i "$T/p2.img" "$T/mz" ::setup.exe
truncate -s $((128 * 1048576)) "$T/p3.img"
mkntfs -F -f -Q -L Windows "$T/p3.img" >/dev/null 2>&1 || die "mkntfs Windows"
mkfs_fat_img 64 ESPLINUX "$T/p4.img"
mmd -i "$T/p4.img" ::EFI ::EFI/debian
mcopy -i "$T/p4.img" "$T/mz" ::EFI/debian/grubx64.efi
mkdir -p "$T/debseed/etc" "$T/debseed/boot"
printf 'ID=debian\n' > "$T/debseed/etc/os-release"
printf 'debian kernel\n' > "$T/debseed/boot/vmlinuz"
truncate -s $((128 * 1048576)) "$T/p5.img"
mkfs.ext4 -q -F -L debian -d "$T/debseed" "$T/p5.img" || die "mkfs.ext4 debian"
( fallocate -l $((32 * 1048576)) "$T/p6.img" 2>/dev/null || truncate -s $((32 * 1048576)) "$T/p6.img" )
chmod 600 "$T/p6.img"
mkswap -L SWAP "$T/p6.img" >/dev/null || die "mkswap"
truncate -s $((64 * 1048576)) "$T/p7.img"
mkntfs -F -f -Q -L WinRE "$T/p7.img" >/dev/null 2>&1 || die "mkntfs WinRE"
for i in "${!NAMES[@]}"; do
    ext=$(part_extent "$IMG" "${NAMES[$i]}")
    read -r fs _ <<< "$ext"
    dd if="$T/p$((i + 1)).img" of="$IMG" bs=512 seek="$fs" conv=notrunc status=none || die "dd ${NAMES[$i]}"
done
rm -f "$T"/p*.img

BEFORE=$R/${WT}_${TAG}_${BUS}_before.txt
AFTER=$R/${WT}_${TAG}_${BUS}_after.txt
python3 "$HERE/hashparts.py" "$IMG" 1 2 3 4 5 6 7 > "$BEFORE" || die "hashparts before"

SERVE=$R/${WT}_${TAG}.serve
rm -rf "$SERVE"; mkdir -p "$SERVE"
cp "$HERE/workloads/install_rig_check.sh" "$SERVE/"
SRVPID=""
trap 'cleanup; [ -n "$SRVPID" ] && kill "$SRVPID" 2>/dev/null; true' EXIT
read -r SRVPID PORT <<< "$(serve_start "$SERVE" "$R/.srv.$$.port")"

echo "== install boot (kurono.installer.auto=1) =="
IFLAGS="kurono.installer=1 kurono.installer.auto=1 kurono.setup.linux=none kurono.setup.download=0 $EXTRA_FLAGS"
STOP_RX='\[setup\] install done' STOP_GRACE=10 BUS="$BUS" \
    KERNEL="$KERNEL_INST" bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_inst" "$IMG" "$SECS" "$IFLAGS" \
    > "$R/${WT}_${TAG}_inst.boot" 2>&1
cat "$R/${WT}_${TAG}_inst.boot"
LI=$R/${WT}_${TAG}_inst.log
grep -aE '\[setup\]|\[installer\]|\[inst\]|DATAFS|KURONO-DATA|\[datafs\]' "$LI" | cut -c1-170 | tail -25
grep -aq '\[setup\] install done in' "$LI"; check "install boot finished (install done)" $?
P=$(panic_count "$LI"); [ "$P" -eq 0 ]; check "install boot no panics ($P)" $?

# post-install checks
KN=$(sgdisk -p "$IMG" | awk '$NF == "KURONO" { print $1; exit }')
DN=$(sgdisk -p "$IMG" | awk '$NF == "KURONO-DATA" { print $1; exit }')
if [ -n "$KN" ]; then
    echo "install: KURONO partition index $KN"
    ext=$(part_extent "$IMG" KURONO); read -r KF KL <<< "$ext"
    KOFF=$((KF * 512))
    extract_part "$IMG" KURONO "$T/fat.img"
    fsck.fat -n "$T/fat.img" > "$T/fat.fsck" 2>&1
    FRC=$?
    tail -6 "$T/fat.fsck" | sed 's/^/  /'
    [ $FRC -eq 0 ]; check "fsck.fat -n KURONO clean" $?
    mdir -i "$IMG@@$KOFF" ::EFI/BOOT 2>/dev/null | grep -qi 'BOOTX64'
    check "KURONO has EFI/BOOT/BOOTX64.EFI" $?
else
    check "KURONO partition created" 1
fi

if [ "$LAYOUT" = kfs ]; then
    if [ -z "$DN" ]; then
        check "KFS layout: no KURONO-DATA partition" 0
    else
        check "KFS layout: no KURONO-DATA partition" 1
    fi
    if [ -n "$KN" ]; then
        mdir -i "$IMG@@$KOFF" :: 2>/dev/null | grep -qE '^KURONO +KFS'
        check "KFS layout: KURONO.KFS present on KURONO" $?
        ! (mdir -i "$IMG@@$KOFF" :: 2>/dev/null | grep -qE '^DATAFS')
        check "KFS layout: no DATAFS.CFG on KURONO" $?
    fi
elif [ -n "$DN" ]; then
    echo "install: KURONO-DATA partition index $DN"
    extract_part "$IMG" KURONO-DATA "$T/data.img"
    e2fsck -fn "$T/data.img" > "$T/data.fsck" 2>&1
    DRC=$?
    [ $DRC -ne 0 ] && { grep -vE '^Pass [0-9]|^e2fsck [0-9]|^$' "$T/data.fsck" | head -8 | sed 's/^/  /'; }
    [ $DRC -eq 0 ]; check "e2fsck -fn KURONO-DATA rc=0" $?
    if [ -n "$KN" ]; then
        CFG=$(mtype -i "$IMG@@$KOFF" ::DATAFS.CFG 2>/dev/null | tr -d '\r')
        echo "install: DATAFS.CFG: $(echo "$CFG" | tr '\n' ' ')"
        echo "$CFG" | grep -q '^fs=ext4$' && echo "$CFG" | grep -q '^state=ready$' && echo "$CFG" | grep -q '^journal=1$'
        check "DATAFS.CFG fs=ext4 state=ready journal=1" $?
        DGUID=$(sgdisk -i "$DN" "$IMG" 2>/dev/null | awk -F': ' '/Partition unique GUID/ { print tolower($2) }' | tr -d ' ')
        echo "$CFG" | grep -q "part=$DGUID"; check "DATAFS.CFG part=$DGUID matches KURONO-DATA" $?
    fi
else
    check "KURONO-DATA partition created" 1
fi

# compare the pre-existing partitions by unique GUID (new KURONO/KURONO-DATA
# entries are expected to differ; partition indices may shift)
awk '{ for (i = 1; i <= NF; i++) if ($i ~ /^guid=/) print $i }' "$BEFORE" | sort -u > "$T/guids.txt"
sed -E 's/^p[0-9]+ //' "$BEFORE" | sort > "$T/before_norm.txt"
GUIDS=$(cat "$T/guids.txt")
python3 "$HERE/hashparts.py" "$IMG" $GUIDS > "$AFTER" || die "hashparts after"
grep -F -f "$T/guids.txt" "$AFTER" | sed -E 's/^p[0-9]+ //' | sort > "$T/after_old.txt"
diff -u "$T/before_norm.txt" "$T/after_old.txt" > "$T/diff.txt" 2>&1
[ $? -eq 0 ]; check "other 7 partitions byte-identical + GPT entries unchanged (by guid)" $?
[ -s "$T/diff.txt" ] && head -12 "$T/diff.txt" | sed 's/^/  /'

# first boot of the installed system
echo "== first boot (installed system) =="
FFLAGS="kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/install_rig_check.sh kurono.power.test=shutdown kurono.power.test.delay=$OFFDELAY $EXTRA_FLAGS"
BUS="$BUS" bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_first" "$IMG" "$SECS" "$FFLAGS" > "$R/${WT}_${TAG}_first.boot" 2>&1
cat "$R/${WT}_${TAG}_first.boot"
LF=$R/${WT}_${TAG}_first.log
grep -aE '\[datafs-rig\]|\[datafs\]|\[mount\]|\[power\]' "$LF" | grep -av 'bg t=' | cut -c1-170 | tail -20
grep -aq '\[datafs-rig\] INSTALL CHECK PASS' "$LF"; check "first boot: guest check PASS" $?
grep -aq '\[power\] powering the machine off' "$LF"; check "first boot clean shutdown" $?
P=$(panic_count "$LF"); [ "$P" -eq 0 ]; check "first boot no panics ($P)" $?

if [ "$LAYOUT" = kfs ]; then
    grep -aq '\[datafs\] mode=kfs' "$LF"; check "first boot: log says kfs mode" $?
    if [ -n "$KN" ]; then
        mtype -i "$IMG@@$KOFF" ::KURONO.KFS 2>/dev/null | head -c 4 | od -An -tx1 | tr -d ' \n' > "$T/kfsmagic"
        [ "$(cat "$T/kfsmagic")" = "3253464b" ]; check "first boot: KURONO.KFS formatted/written (KFS2 magic)" $?
        extract_part "$IMG" KURONO "$T/fat.img"
        fsck.fat -n "$T/fat.img" > "$T/fat2.fsck" 2>&1
        FRC2=$?
        [ $FRC2 -eq 0 ]; check "first boot: fsck.fat -n KURONO clean" $?
        DN2=$(sgdisk -p "$IMG" | awk '$NF == "KURONO-DATA" { print $1; exit }')
        [ -z "$DN2" ]; check "first boot: still no KURONO-DATA partition (KFS layout)" $?
    fi
elif [ -n "$DN" ]; then
    extract_part "$IMG" KURONO-DATA "$T/data.img"
    e2fsck -fn "$T/data.img" > "$T/data.fsck" 2>&1
    DRC=$?
    [ $DRC -ne 0 ] && { grep -vE '^Pass [0-9]|^e2fsck [0-9]|^$' "$T/data.fsck" | head -8 | sed 's/^/  /'; }
    [ $DRC -eq 0 ]; check "first boot e2fsck -fn KURONO-DATA rc=0" $?
    debugfs -R "cat /home/user/install_rig.txt" "$T/data.img" 2>/dev/null | grep -q 'installed by the installer rig'
    check "first boot marker file on KURONO-DATA" $?
fi
python3 "$HERE/hashparts.py" "$IMG" $GUIDS > "$AFTER" || die "hashparts after first boot"
grep -F -f "$T/guids.txt" "$AFTER" | sed -E 's/^p[0-9]+ //' | sort > "$T/after_old.txt"
diff -u "$T/before_norm.txt" "$T/after_old.txt" > "$T/diff.txt" 2>&1
[ $? -eq 0 ]; check "after first boot other 7 partitions still identical (by guid)" $?
[ -s "$T/diff.txt" ] && head -12 "$T/diff.txt" | sed 's/^/  /'

kill "$SRVPID" 2>/dev/null; SRVPID=""
rm -rf "$SERVE"
[ -n "${KEEP:-}" ] || rm -f "$IMG" "$IMG".*
if [ "$FAILS" -eq 0 ]; then
    echo "install: PASS all ($WT $BUS $LAYOUT on realhw-style disk)"
    exit 0
fi
echo "install: FAIL $FAILS check(s) ($WT $BUS $LAYOUT)"
exit 1

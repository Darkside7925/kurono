#!/bin/bash
# mkdisk.sh OUT [nvme|sata] [old|datafs]
#
# Build a QEMU test disk with a GPT:
#   KURONO       FAT32, built from a worktree's build/pack exactly like
#                $HOME/kw/mktestdisk.sh (KURONO.LOG, KBOOT.CFG,
#                KURONO.INST, pack files, RTOOLS.TAR, DEVKIT.TAR)
#   KURONO-LINUX optional ext4 volume for the ext4test/bench runner (LINUX=1,
#                prepared with tools/lwext4/test/ext4img.sh unless LINUX_IMG=)
#   KURONO-DATA  ext4 volume in datafs mode: host mkfs.ext4 with the driver's
#                feature set (INTERFACES.md 3: extents, 64bit, flex_bg,
#                metadata_csum, csum_seed, dir_index, filetype, sparse_super,
#                large_file, huge_file, dir_nlink, extra_isize, has_journal),
#                4K blocks, 64 MiB journal, skeleton dirs home root apps opt etc
#                var srv (/home/user/... too), plus DATAFS.CFG in the KURONO
#                FAT32 root (fs=ext4 part=<PARTUUID> state=ready journal=1).
#   old          today's layout: KURONO.KFS (64 MB zeroed, like mktestdisk) on
#                the KURONO partition and no KURONO-DATA / DATAFS.CFG.
#
# KURONO.KFS is omitted in datafs mode unless KFS=1 (gates.sh uses KFS=1 so
# the same disk also boots with kurono.datafs=kfs).
#
# Env: PACK=<dir> (default: the worktree this script lives in), WT=<name> (a
#      worktree under $HOME/kw/wt), DEVKIT=1|0 (default 1, like
#      mktestdisk), PARTSZ_MB=512, DATA_MB=1024, LINUX=1|0 (default 0),
#      LINUX_MB=1024, KFS=1|0.
#
# Writes sidecars next to OUT:
#   OUT.bus     nvme|sata
#   OUT.layout  old|datafs
#   OUT.parts   "<NAME> <first_lba> <sectors> 512" per GPT partition
#
# Image files only, under $HOME/kw/runs. Never touches a real disk.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"

OUT=${1:?usage: mkdisk.sh OUT [nvme|sata] [old|datafs]}
BUS=${2:-nvme}
LAYOUT=${3:-datafs}
case "$BUS" in nvme|sata) ;; *) die "bus must be nvme or sata" ;; esac
case "$LAYOUT" in old|datafs) ;; *) die "layout must be old or datafs" ;; esac
case "$OUT" in
    "$R"/*) ;;
    *) die "OUT must be under $R (images never go in /tmp or the tree): $OUT" ;;
esac

WTR=$(cd "$HERE/../.." && pwd)
if [ -z "${PACK:-}" ]; then
    if [ -n "${WT:-}" ]; then PACK="$WTROOT/$WT/build/pack"; else PACK="$WTR/build/pack"; fi
fi
[ -d "$PACK" ] || die "pack dir not found: $PACK (build the worktree or set PACK=/WT/build/pack)"
[ -n "$(ls -A "$PACK" 2>/dev/null)" ] || die "pack dir is empty: $PACK"
need sgdisk mkfs.fat mmd mcopy truncate python3 mkfs.ext4 e2fsck dd

if [ -z "${PARTSZ_MB:-}" ]; then
    PARTSZ_MB=512
    [ "${DEVKIT:-1}" = 0 ] && PARTSZ_MB=384   # the pack alone is near 200 MB
fi
DATA_MB=${DATA_MB:-1024}
LINUX=${LINUX:-0}
LINUX_MB=${LINUX_MB:-1024}
KFS=${KFS:-0}
[ "$LAYOUT" = old ] && KFS=1
KBOOTGEN=${KBOOTGEN:-$HOME/kw/base/tools/kboot/mkkboot.py}
[ -f "$KBOOTGEN" ] || die "missing $KBOOTGEN"

T=$(mktemp -d "$R/mkdisk.XXXXXX") || die "mktemp under $R"
SRV=""
cleanup() {
    [ -n "$SRV" ] && [ -f "$SRV" ] && kill "$(cat "$SRV" 2>/dev/null)" 2>/dev/null
    rm -rf "$T"
}
trap cleanup EXIT

P=$T/part.img
echo "mkdisk: pack=$PACK out=$OUT layout=$LAYOUT bus=$BUS"

# KURONO FAT32 partition (same recipe as mktestdisk.sh)
truncate -s $((PARTSZ_MB * 1048576)) "$P"
mkfs.fat -F 32 -n KURONO "$P" >/dev/null || die "mkfs.fat failed"
export MTOOLS_SKIP_CHECK=1
mmd -i "$P" ::EFI ::EFI/BOOT ::EFI/KURONO

# zero files first-class so they are contiguous cluster runs (the kernel reads
# KURONO.LOG and KURONO.KFS as flat lba extents)
truncate -s $((16 * 1048576)) "$T/KURONO.LOG"
ZERO="$T/KURONO.LOG"
if [ "$KFS" = 1 ]; then
    truncate -s $((64 * 1048576)) "$T/KURONO.KFS"
    ZERO="$ZERO $T/KURONO.KFS"
fi
python3 "$KBOOTGEN" "$T/KBOOT.CFG" || die "mkkboot failed"
printf 'name=Kurono OS\r\npartition=KURONO\r\nfilesystem=fat32\r\nloader=EFI/BOOT/BOOTX64.EFI\r\nlog=KURONO.LOG\r\nstore=KURONO.KFS\r\n' > "$T/KURONO.INST"
mcopy -i "$P" $ZERO "$T/KBOOT.CFG" "$T/KURONO.INST" ::/ || die "mcopy zero files"

for f in "$PACK"/*; do
    [ -e "$f" ] || continue
    mcopy -i "$P" "$f" ::/ || die "mcopy pack file $(basename "$f")"
done

RT=""
[ -f "$PACK/RTOOLS.TAR" ] && RT="$PACK/RTOOLS.TAR"
[ -z "$RT" ] && [ -f $HOME/kurono/build/pack/RTOOLS.TAR ] && RT=$HOME/kurono/build/pack/RTOOLS.TAR
if [ -n "$RT" ]; then
    mcopy -o -i "$P" "$RT" ::RTOOLS.TAR || die "mcopy RTOOLS.TAR"
else
    echo "mkdisk: warning: no RTOOLS.TAR found, devtest will not have busybox" >&2
fi
if [ "${DEVKIT:-1}" = 1 ]; then
    DK=$HOME/kurono/build/pack/DEVKIT.TAR
    if [ -f "$DK" ]; then
        mcopy -o -i "$P" "$DK" ::DEVKIT.TAR || die "mcopy DEVKIT.TAR"
    else
        echo "mkdisk: warning: DEVKIT=1 but $DK missing" >&2
    fi
fi
if [ -n "${FIREFOX_TAR:-}" ]; then
    [ -f "$FIREFOX_TAR" ] || die "FIREFOX_TAR not found: $FIREFOX_TAR"
    mcopy -o -i "$P" "$FIREFOX_TAR" ::FIREFOX.TAR || die "mcopy FIREFOX.TAR (partition too small? raise PARTSZ_MB)"
    echo "mkdisk: placed FIREFOX.TAR on KURONO ($(du -h "$FIREFOX_TAR" | cut -f1))"
fi

# optional KURONO-LINUX ext4 volume (for the ext4test / bench runner)
LINUX_SECT=0
if [ "$LINUX" = 1 ]; then
    if [ -n "${LINUX_IMG:-}" ]; then
        [ -f "$LINUX_IMG" ] || die "LINUX_IMG not found: $LINUX_IMG"
        cp --sparse=always "$LINUX_IMG" "$T/linux.ext4" || die "copy LINUX_IMG"
    else
        TMPDIR="$R" bash "$WTR/tools/lwext4/test/ext4img.sh" "$T/linux.ext4" "${LINUX_MB}M" \
            > "$T/linux.mk.log" 2>&1 || { tail -5 "$T/linux.mk.log" >&2; die "ext4img.sh failed"; }
    fi
    LSZ=$(stat -c %s "$T/linux.ext4")
    [ $((LSZ % 512)) -eq 0 ] || die "KURONO-LINUX image not sector aligned"
    LINUX_SECT=$((LSZ / 512))
fi

# KURONO-DATA ext4 volume (datafs layout)
DATA_SECT=0
if [ "$LAYOUT" = datafs ]; then
    mkdir -p "$T/seed/home/user/Documents" "$T/seed/home/user/Downloads" \
             "$T/seed/home/user/Desktop" "$T/seed/home/user/Pictures" \
             "$T/seed/home/user/Music" "$T/seed/home/user/Videos" \
             "$T/seed/root" "$T/seed/apps" "$T/seed/opt" "$T/seed/etc" \
             "$T/seed/var" "$T/seed/srv" || die "seed dirs"
    # DATA_SEED=<dir>: extra files for the data volume (the gpu rig's alpine tree)
    if [ -n "${DATA_SEED:-}" ]; then cp -a "$DATA_SEED/." "$T/seed/" || die "copy DATA_SEED"; fi
    mkfs_data_volume "$T/data.ext4" "$DATA_MB" "$T/seed" || die "mkfs.ext4 KURONO-DATA failed"
    e2fsck -fn "$T/data.ext4" > "$T/data.fsck" 2>&1 || { cat "$T/data.fsck" >&2; die "KURONO-DATA not clean after mkfs"; }
    echo "mkdisk: PASS data ext4 mkfs e2fsck -fn rc=0 ($(stat -c %s "$T/data.ext4") bytes, $(dumpe2fs -h "$T/data.ext4" 2>/dev/null | awk -F: '/Filesystem features/{print $2}' | xargs))"
    DSZ=$(stat -c %s "$T/data.ext4")
    [ $((DSZ % 512)) -eq 0 ] || die "KURONO-DATA image not sector aligned"
    DATA_SECT=$((DSZ / 512))
fi

# GPT: lay the partitions out 1 MiB aligned
KUR_SECT=$((PARTSZ_MB * 2048))
FIRST_KUR=2048
LAST_KUR=$((FIRST_KUR + KUR_SECT - 1))
TOTAL=$((LAST_KUR + 1))
PIDX=1
GPTARGS=(-n "1:$FIRST_KUR:+$KUR_SECT" -t 1:EF00 -c 1:KURONO)

if [ "$LINUX_SECT" -gt 0 ]; then
    PIDX=$((PIDX + 1))
    FIRST_LX=$((LAST_KUR + 1))
    [ $((FIRST_LX % 2048)) -eq 0 ] || die "internal: KURONO-LINUX not 1 MiB aligned"
    LAST_LX=$((FIRST_LX + LINUX_SECT - 1))
    GPTARGS+=(-n "$PIDX:$FIRST_LX:+$LINUX_SECT" -t "$PIDX:8300" -c "$PIDX:KURONO-LINUX")
    TOTAL=$((LAST_LX + 1))
fi
if [ "$DATA_SECT" -gt 0 ]; then
    PIDX=$((PIDX + 1))
    FIRST_D=$TOTAL
    [ $((FIRST_D % 2048)) -eq 0 ] || die "internal: KURONO-DATA not 1 MiB aligned"
    LAST_D=$((FIRST_D + DATA_SECT - 1))
    GPTARGS+=(-n "$PIDX:$FIRST_D:+$DATA_SECT" -t "$PIDX:8300" -c "$PIDX:KURONO-DATA")
    TOTAL=$((LAST_D + 1))
fi
TOTAL=$((TOTAL + 2048))   # 1 MiB tail for the backup GPT

rm -f "$OUT"
truncate -s $((TOTAL * 512)) "$OUT" || die "truncate $OUT"
sgdisk -o "${GPTARGS[@]}" "$OUT" >/dev/null || die "sgdisk create failed"

# datafs mode: DATAFS.CFG in the KURONO root (needs the KURONO-DATA PARTUUID)
if [ "$LAYOUT" = datafs ]; then
    DIDX=$(sgdisk -p "$OUT" | awk '$NF == "KURONO-DATA" { print $1; exit }')
    [ -n "$DIDX" ] || die "KURONO-DATA entry missing from GPT"
    GUID=$(sgdisk -i "$DIDX" "$OUT" | awk -F': ' '/Partition unique GUID/ { print tolower($2) }' | tr -d ' ')
    [ -n "$GUID" ] || die "cannot read KURONO-DATA unique GUID"
    printf 'fs=ext4\npart=%s\nstate=ready\njournal=1\n' "$GUID" > "$T/DATAFS.CFG"
    mcopy -o -i "$P" "$T/DATAFS.CFG" ::DATAFS.CFG || die "mcopy DATAFS.CFG"
    GOT=$(mtype -i "$P" ::DATAFS.CFG 2>/dev/null | tr -d '\r')
    echo "$GOT" | grep -q "part=$GUID" || die "DATAFS.CFG did not round-trip through FAT"
    echo "mkdisk: PASS DATAFS.CFG in KURONO root: $(echo "$GOT" | tr '\n' ' ')"
fi

# write the filesystems into the disk image
dd if="$P" of="$OUT" bs=1M seek=1 conv=notrunc status=none || die "dd KURONO"
if [ "$LINUX_SECT" -gt 0 ]; then
    dd if="$T/linux.ext4" of="$OUT" bs=512 seek="$FIRST_LX" conv=notrunc status=none || die "dd KURONO-LINUX"
fi
if [ "$DATA_SECT" -gt 0 ]; then
    dd if="$T/data.ext4" of="$OUT" bs=512 seek="$FIRST_D" conv=notrunc status=none || die "dd KURONO-DATA"
fi

# sidecars + summary
echo "$BUS" > "$OUT.bus"
echo "$LAYOUT" > "$OUT.layout"
: > "$OUT.parts"
for nm in KURONO KURONO-LINUX KURONO-DATA; do
    ext=$(part_extent "$OUT" "$nm")
    [ -n "$ext" ] || continue
    read -r f l <<< "$ext"
    echo "$nm $f $((l - f + 1)) 512" >> "$OUT.parts"
    echo "mkdisk: partition $nm first_lba=$f sectors=$((l - f + 1)) ($(( (l - f + 1) / 2048 )) MiB)"
done

# quick fsck of the whole data partition as it sits in the image
if [ "$LAYOUT" = datafs ]; then
    fsck_part "$OUT" KURONO-DATA > "$T/final.fsck" 2>&1 || { cat "$T/final.fsck" >&2; die "embedded KURONO-DATA e2fsck not clean"; }
    grep -q 'e2fsck -fn KURONO-DATA rc=0' "$T/final.fsck" || { cat "$T/final.fsck" >&2; die "embedded KURONO-DATA e2fsck failed"; }
    echo "mkdisk: PASS embedded KURONO-DATA e2fsck -fn rc=0"
else
    echo "mkdisk: PASS old layout with KURONO.KFS (no KURONO-DATA/DATAFS.CFG)"
fi
echo "mkdisk: PASS $OUT layout=$LAYOUT bus=$BUS size=$(du -h "$OUT" | cut -f1)"

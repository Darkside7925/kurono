#!/bin/bash
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"

WT=${1:?usage: realdisk.sh WT [TAG]}
TAG=${2:-realdisk}
W=$(wt_dir "$WT")
KERNEL=$W/build/kurono_base.elf
[ -f "$KERNEL" ] || die "kernel not found: $KERNEL (build $WT first)"
PACKDIR=$W/build/pack
[ -d "$PACKDIR" ] || die "pack dir not found: $PACKDIR"
OFFDELAY=${OFFDELAY:-12000}
SECS=${SECS:-60}
DATA_MB=${DATA_MB:-256}
need sgdisk mkfs.fat mkfs.ext4 e2fsck fsck.fat dd truncate mdir mtype mren python3 sha256sum debugfs

P=$R/${WT}_${TAG}
FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "realdisk: PASS $1"; else echo "realdisk: FAIL $1"; FAILS=$((FAILS + 1)); fi; }

cleanup_imgs() {
    [ -n "${KEEP:-}" ] && return 0
    rm -f "$R/realdisk_${WT}_${TAG}"_*.img "$R/realdisk_${WT}_${TAG}"_*.img.*
}
trap cleanup_imgs EXIT

part_names() { sgdisk -p "$1" 2>/dev/null | awk '$1 ~ /^[0-9]+$/ { print $NF }'; }
fat_offset() {
    local ext; ext=$(part_extent "$1" KURONO) || return 1
    [ -n "$ext" ] || return 1
    local f l; read -r f l <<< "$ext"
    echo $((f * 512))
}
fat_snapshot() {  # IMG OUT: sorted "::/path sha256 size" per file
    local img=$1 out=$2 off
    off=$(fat_offset "$img") || die "no KURONO partition in $img"
    python3 "$HERE/fathash.py" "$img@@$off" | sort > "$out"
}
fat_has() { grep -q "^$2 " "$1"; }
fat_line() { grep "^$2 " "$1"; }
part_sha256() {
    local img=$1 name=$2 ext f l
    ext=$(part_extent "$img" "$name"); read -r f l <<< "$ext"
    dd if="$img" bs=512 skip="$f" count=$((l - f + 1)) status=none | sha256sum | awk '{print $1}'
}
parts_snapshot() {  # IMG OUT: "NAME sha256" for every partition except KURONO
    local img=$1 out=$2 n
    : > "$out"
    for n in $(part_names "$img"); do
        [ "$n" = KURONO ] && continue
        printf '%s %s\n' "$n" "$(part_sha256 "$img" "$n")" >> "$out"
    done
}
fat_changes() {  # BEFORE AFTER OUT
    local b=$1 a=$2 out=$3
    : > "$out"
    join -j 1 <(awk '{print $1" "$2}' "$b" | sort) \
             <(awk '{print $1" "$2}' "$a" | sort) \
        | awk '$2 != $3 { print "changed " $1 }' >> "$out"
    comm -13 <(awk '{print $1}' "$b" | sort) <(awk '{print $1}' "$a" | sort) \
        | sed 's/^/added /' >> "$out"
    comm -23 <(awk '{print $1}' "$b" | sort) <(awk '{print $1}' "$a" | sort) \
        | sed 's/^/removed /' >> "$out"
    sort -o "$out" "$out"
}
fat_changes_allowed() {  # CHANGES ALLOWED_REGEX
    local f=$1 allowed=$2 line path bad=0
    while IFS= read -r line; do
        [ -n "$line" ] || continue
        path=${line#* }
        if ! echo "$path" | grep -Eq "$allowed"; then
            echo "  unexpected FAT change: $line"
            bad=1
        fi
    done < "$f"
    return $bad
}

build_ready_disk() {  # IMG KFS(0|1) BUS
    local img=$1 kfs=$2 bus=${3:-nvme}
    PACK="$PACKDIR" DEVKIT=0 DATA_MB="$DATA_MB" KFS="$kfs" \
        bash "$HERE/mkdisk.sh" "$img" "$bus" datafs \
        > "$R/${WT}_${TAG}_mkdisk_$(basename "$img").log" 2>&1 \
        || die "mkdisk failed for $img (see runs/${WT}_${TAG}_mkdisk_*.log)"
}
add_empty_data_part() {  # IMG MB: empty ext4 KURONO-DATA, root has only lost+found
    local img=$1 mb=$2 ext kf kl start sectors total idx tmp
    ext=$(part_extent "$img" KURONO); read -r kf kl <<< "$ext"
    start=$((kl + 1)); start=$(((start + 2047) / 2048 * 2048))
    sectors=$((mb * 2048))
    total=$((start + sectors + 2048))
    truncate -s $((total * 512)) "$img"
    sgdisk -e "$img" >/dev/null
    idx=$(sgdisk -p "$img" | awk '$1 ~ /^[0-9]+$/ { n = $1 } END { print n + 1 }')
    sgdisk -n "$idx:$start:$((start + sectors - 1))" -t "$idx:8300" -c "$idx:KURONO-DATA" "$img" >/dev/null
    tmp=$R/.rd_data.$$.img
    rm -f "$tmp"
    mkfs_data_volume "$tmp" "$mb"
    dd if="$tmp" of="$img" bs=512 seek="$start" conv=notrunc status=none
    rm -f "$tmp"
}

boot_one() {  # FULLTAG IMG FLAGS [BUS] [QX]
    local tag=$1 img=$2 flags=$3 bus=${4:-} qx=${5:-}
    BUS="$bus" QX="$qx" bash "$HERE/boot.sh" "$WT" "$tag" "$img" "$SECS" "$flags" \
        > "$R/$tag.boot" 2>&1
}
boot_ok() {  # FULLTAG PREFIX
    local tag=$1 p=$2 L=$R/$1.log B=$R/$1.boot P
    grep -aq '\[power\] powering the machine off' "$L"; check "$p clean shutdown" $?
    grep -aq 'VM exited on its own' "$B"; check "$p VM exited at power-off" $?
    P=$(panic_count "$L"); [ "$P" -eq 0 ]; check "$p no panics ($P)" $?
}

KFS_FLAGS="kurono.datafs.fakereal=1 kurono.kpanic=0 kurono.power.test=shutdown kurono.power.test.delay=$OFFDELAY"

# (a) ready datafs disk, no flag: served
echo "== (a) fakereal + no flag on a ready datafs disk =="
IA=$R/realdisk_${WT}_${TAG}_a.img
rm -f "$IA" "$IA".*
build_ready_disk "$IA" 1 nvme
fat_snapshot "$IA" "$P"a_before.fat
parts_snapshot "$IA" "$P"a_before.parts
TA=${WT}_${TAG}_a
boot_one "$TA" "$IA" "$KFS_FLAGS" nvme ""
boot_ok "$TA" "(a)"
L=$R/$TA.log
grep -aE '\[datafs\]|\[mount\]' "$L" | cut -c1-170 | tail -12
grep -aq '\[datafs\] Active: the mount table serves' "$L"; check "(a) the volume is served without a flag" $?
fat_snapshot "$IA" "$P"a_after.fat
parts_snapshot "$IA" "$P"a_after.parts
cat "$P"a_before.parts | sed 's/^/realdisk: partition before: /'
cat "$P"a_after.parts | sed 's/^/realdisk: partition after:  /'
diff <(grep -v "^KURONO-DATA " "$P"a_before.parts) <(grep -v "^KURONO-DATA " "$P"a_after.parts) > "$P"a_parts.diff 2>&1; check "(a) every other partition unchanged" $?
fsck_part "$IA" KURONO-DATA; check "(a) e2fsck -fn KURONO-DATA clean" $?
fat_changes "$P"a_before.fat "$P"a_after.fat "$P"a_changes.txt
cat "$P"a_changes.txt | sed 's/^/realdisk: KURONO change: /'
fat_changes_allowed "$P"a_changes.txt '^::/(KURONO\.(LOG|KFS|OLD)|HWTRIAL\.CFG)$'
check "(a) only KURONO.LOG, HWTRIAL.CFG and the old store's name changed on KURONO" $?
[ "$(fat_line "$P"a_before.fat '::/KURONO.KFS' | cut -d" " -f2-)" = "$(fat_line "$P"a_after.fat '::/KURONO.OLD' | cut -d" " -f2-)" ]; check "(a) the old store is kept as KURONO.OLD, same bytes" $?
[ -n "$(fat_line "$P"a_before.fat '::/DATAFS.CFG')" ] || die "(a) DATAFS.CFG missing before boot"
[ "$(fat_line "$P"a_before.fat '::/DATAFS.CFG')" = "$(fat_line "$P"a_after.fat '::/DATAFS.CFG')" ]
check "(a) DATAFS.CFG unchanged" $?

# (b) upgrade disk (KFS + empty ext4 DATA, no CFG), fakereal, no flag
echo "== (b) fakereal + no flag on an upgrade disk (KURONO.KFS + empty ext4, no CFG) =="
IB=$R/realdisk_${WT}_${TAG}_b.img
rm -f "$IB" "$IB".*
PACK="$PACKDIR" DEVKIT=0 KFS=1 bash "$HERE/mkdisk.sh" "$IB" nvme old \
    > "$R/${WT}_${TAG}_mkdisk_$(basename "$IB").log" 2>&1 || die "(b) mkdisk old failed"
add_empty_data_part "$IB" "$DATA_MB"
fat_snapshot "$IB" "$P"b_before.fat
parts_snapshot "$IB" "$P"b_before.parts
TB=${WT}_${TAG}_b
boot_one "$TB" "$IB" "$KFS_FLAGS" nvme ""
boot_ok "$TB" "(b)"
L=$R/$TB.log
grep -aE '\[datafs\]|\[mount\]' "$L" | cut -c1-170 | tail -12
grep -aq '\[datafs\] mode=kfs' "$L"; check "(b) log says kfs mode" $?
! grep -aqE '\[datafs\].*(migrat|upgrade|formatted|MakeData|going back)' "$L"
check "(b) no migration/format/going-back logged" $?
fat_snapshot "$IB" "$P"b_after.fat
parts_snapshot "$IB" "$P"b_after.parts
diff -u "$P"b_before.parts "$P"b_after.parts > "$P"b_parts.diff 2>&1
[ $? -eq 0 ]; check "(b) every non-KURONO partition hash unchanged (KURONO-DATA identical)" $?
[ -s "$P"b_parts.diff ] && head -8 "$P"b_parts.diff | sed 's/^/  /'
fat_changes "$P"b_before.fat "$P"b_after.fat "$P"b_changes.txt
cat "$P"b_changes.txt | sed 's/^/realdisk: KURONO change: /'
fat_changes_allowed "$P"b_changes.txt '^::/(KURONO\.(LOG|KFS)|HWTRIAL\.CFG)$'
check "(b) only KURONO.LOG, HWTRIAL.CFG and KURONO.KFS changed on KURONO" $?
fat_has "$P"b_after.fat '::/KURONO.KFS'; check "(b) KURONO.KFS still present" $?
! fat_has "$P"b_after.fat '::/KURONO.OLD'; check "(b) KURONO.KFS not renamed to KURONO.OLD" $?
! fat_has "$P"b_after.fat '::/DATAFS.CFG'; check "(b) no DATAFS.CFG written" $?

# (c) ready disk with KURONO.OLD and no KURONO.KFS, kurono.datafs=kfs given
echo "== (c) fakereal + kurono.datafs=kfs, KURONO.OLD present and no KURONO.KFS =="
IC=$R/realdisk_${WT}_${TAG}_c.img
rm -f "$IC" "$IC".*
build_ready_disk "$IC" 1 nvme
KOFF=$(fat_offset "$IC")
mren -i "$IC@@$KOFF" ::/KURONO.KFS ::/KURONO.OLD || die "(c) mren KURONO.KFS -> KURONO.OLD failed"
fat_snapshot "$IC" "$P"c_before.fat
parts_snapshot "$IC" "$P"c_before.parts
fat_has "$P"c_before.fat '::/KURONO.OLD' || die "(c) KURONO.OLD missing before boot"
TC=${WT}_${TAG}_c
boot_one "$TC" "$IC" "$KFS_FLAGS kurono.datafs=kfs" nvme ""
boot_ok "$TC" "(c)"
L=$R/$TC.log
grep -aE '\[datafs\]|\[mount\]' "$L" | cut -c1-170 | tail -12
grep -aq 'kurono.datafs=kfs ignored' "$L"; check "(c) the flag is ignored, the log says so" $?
grep -aq '\[datafs\] Active: the mount table serves' "$L"; check "(c) the volume is served" $?
! grep -aq 'going back: renamed' "$L"; check "(c) no going-back rename logged" $?
fat_snapshot "$IC" "$P"c_after.fat
parts_snapshot "$IC" "$P"c_after.parts
fsck_part "$IC" KURONO-DATA; check "(c) e2fsck -fn KURONO-DATA clean" $?
fat_changes "$P"c_before.fat "$P"c_after.fat "$P"c_changes.txt
cat "$P"c_changes.txt | sed 's/^/realdisk: KURONO change: /'
fat_changes_allowed "$P"c_changes.txt '^::/(KURONO\.LOG|HWTRIAL\.CFG)$'
check "(c) only KURONO.LOG and HWTRIAL.CFG changed on KURONO (KURONO.OLD untouched)" $?
fat_has "$P"c_after.fat '::/KURONO.OLD'; check "(c) KURONO.OLD still present after boot" $?
! fat_has "$P"c_after.fat '::/KURONO.KFS'; check "(c) KURONO.OLD was not renamed to KURONO.KFS" $?
[ -n "$(fat_line "$P"c_before.fat '::/DATAFS.CFG')" ] || die "(c) DATAFS.CFG missing before boot"
[ "$(fat_line "$P"c_before.fat '::/DATAFS.CFG')" = "$(fat_line "$P"c_after.fat '::/DATAFS.CFG')" ]
check "(c) DATAFS.CFG unchanged" $?

echo "== (d) fakereal, no datafs flag: served, persist write/read =="
TD=${TAG}_d
OUTD=$R/${WT}_${TAG}_d.out
EXTRA_FLAGS="kurono.datafs.fakereal=1" \
    bash "$HERE/persist.sh" "$WT" "$TD" > "$OUTD" 2>&1
RC=$?
tail -4 "$OUTD" | sed 's/^/  /'
[ $RC -eq 0 ]; check "(d) persist write/read PASS with fakereal=1, no datafs flag" $?
L1=$R/${WT}_${TAG}_d_b1.log
grep -aq '\[datafs\] mounted KURONO-DATA read-write' "$L1"; check "(d) datafs served the volume (mounted read-write)" $?
! grep -aq '\[datafs\] mode=kfs' "$L1"; check "(d) log does not say kfs mode" $?

# (e) no fakereal, second QEMU disk with another ext4 KURONO-DATA (no KURONO)
echo "== (e) second QEMU disk with another ext4 KURONO-DATA (no KURONO) is ignored =="
IE=$R/realdisk_${WT}_${TAG}_e.img
IE2=$R/realdisk_${WT}_${TAG}_e2.img
rm -f "$IE" "$IE".* "$IE2"
build_ready_disk "$IE" 0 nvme
DIDX=$(sgdisk -p "$IE" | awk '$NF == "KURONO-DATA" { print $1; exit }')
MAIN_GUID=$(sgdisk -i "$DIDX" "$IE" | awk -F': ' '/Partition unique GUID/ { print tolower($2) }' | tr -d ' ')
MAIN_GUID_UP=$(echo "$MAIN_GUID" | tr 'a-z' 'A-Z')
echo "realdisk: real KURONO-DATA part guid=$MAIN_GUID"
build_second_disk() {  # IMG GUID
    local img=$1 guid=$2 mb=64 total seed tmp
    total=$((2048 + mb * 2048 + 2048))
    truncate -s $((total * 512)) "$img"
    sgdisk -o -n 1:2048:+$((mb * 2048)) -t 1:8300 -c 1:KURONO-DATA "$img" >/dev/null
    sgdisk --partition-guid="1:$guid" "$img" >/dev/null
    seed=$R/.rdseed.$$; rm -rf "$seed"; mkdir -p "$seed"
    printf 'not the real volume\n' > "$seed/OTHER.TXT"
    tmp=$R/.rd2.$$.img; rm -f "$tmp"
    mkfs_data_volume "$tmp" "$mb" "$seed"
    dd if="$tmp" of="$img" bs=512 seek=2048 conv=notrunc status=none
    rm -rf "$seed" "$tmp"
}
build_second_disk "$IE2" "$MAIN_GUID_UP"
SG2=$(sgdisk -i 1 "$IE2" | awk -F': ' '/Partition unique GUID/ { print tolower($2) }' | tr -d ' ')
[ "$SG2" = "$MAIN_GUID" ]; check "(e) second disk carries the same KURONO-DATA guid (candidate)" $?
SECOND_BEFORE=$(sha256sum "$IE2" | awk '{print $1}')
echo "realdisk: second disk before sha256=$SECOND_BEFORE"
SERVE=$P.serve
rm -rf "$SERVE"; mkdir -p "$SERVE"
cp "$HERE/workloads/realdisk_e.sh" "$SERVE/"
SRVPID=""
trap 'cleanup_imgs; [ -n "$SRVPID" ] && kill "$SRVPID" 2>/dev/null; true' EXIT
read -r SRVPID PORT <<< "$(serve_start "$SERVE" "$R/.srv.$$.port")"
QX="-drive file=$IE2,if=none,id=s0,format=raw,cache=writeback -device ahci,id=ah -device ide-hd,drive=s0,bus=ah.0"
FLAGS="kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/realdisk_e.sh kurono.power.test=shutdown kurono.power.test.delay=$OFFDELAY kurono.kpanic=0"
TE=${WT}_${TAG}_e
boot_one "$TE" "$IE" "$FLAGS" nvme "$QX"
boot_ok "$TE" "(e)"
L=$R/$TE.log
grep -aE '\[datafs\]|\[realdisk\]|\[kmsg\].*realdisk|\[blockdev\]|\[mount\]' "$L" | cut -c1-170 | tail -30
grep -aq '\[kmsg\].*\[realdisk\] E PASS' "$L"; check "(e) guest wrote/read back the real volume" $?
grep -aq '\[datafs\] mounted KURONO-DATA read-write' "$L"; check "(e) datafs mounted the real volume read-write" $?
! grep -aq '\[datafs\] mode=kfs' "$L"; check "(e) log does not say kfs mode" $?
grep -aqE 'ignoring KURONO-DATA|ignore KURONO-DATA|ignored KURONO-DATA|not a KURONO disk|no KURONO partition' "$L"
check "(e) log line says the second KURONO-DATA was ignored" $?
SECOND_AFTER=$(sha256sum "$IE2" | awk '{print $1}')
echo "realdisk: second disk after  sha256=$SECOND_AFTER"
[ "$SECOND_BEFORE" = "$SECOND_AFTER" ]; check "(e) second disk byte-identical" $?
extract_part "$IE" KURONO-DATA "$R/.rd_e.$$.img"
debugfs -R "cat /home/user/realdisk_e.txt" "$R/.rd_e.$$.img" 2>/dev/null | grep -q 'real disk e'
check "(e) file landed on the real KURONO-DATA" $?
rm -f "$R/.rd_e.$$.img"
kill "$SRVPID" 2>/dev/null; SRVPID=""
rm -rf "$SERVE"

# (f) install.sh: no flag -> datafs; kurono.datafs=kfs -> KFS layout
echo "== (f) install.sh layouts under fakereal =="
OUTFK=$R/${WT}_${TAG}_fk.out
OUTFD=$R/${WT}_${TAG}_fd.out
EXTRA_FLAGS="kurono.datafs.fakereal=1 kurono.datafs=kfs" INSTALL_LAYOUT=kfs \
    bash "$HERE/install.sh" "$WT" nvme "${TAG}_fk" > "$OUTFK" 2>&1
RC1=$?
grep -aE '^install: (PASS|FAIL)|layout' "$OUTFK" | tail -12 | sed 's/^/  /'
[ $RC1 -eq 0 ]; check "(f) install.sh with kurono.datafs=kfs: KFS layout PASS" $?
EXTRA_FLAGS="kurono.datafs.fakereal=1" INSTALL_LAYOUT=datafs \
    bash "$HERE/install.sh" "$WT" nvme "${TAG}_fd" > "$OUTFD" 2>&1
RC2=$?
grep -aE '^install: (PASS|FAIL)|layout' "$OUTFD" | tail -12 | sed 's/^/  /'
[ $RC2 -eq 0 ]; check "(f) install.sh with fakereal and no flag: datafs layout PASS" $?

if [ "$FAILS" -eq 0 ]; then
    echo "realdisk: PASS all ($WT $TAG)"
    exit 0
fi
echo "realdisk: FAIL $FAILS check(s) ($WT $TAG)"
exit 1

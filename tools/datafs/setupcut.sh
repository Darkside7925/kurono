#!/bin/bash
# setupcut.sh WT [TAG] - power cuts during the setup install: a fresh install into the gap of a
# compact copy of a real table, a reinstall over an ext4 install, and the split of an old KURONO.KFS
# install. Each cut is a state the recorded writes leave at a chosen moment.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: setupcut.sh WT [TAG]}; TAG=${2:-setupcut}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
N=${N:-20}; [ "$N" -ge 20 ] || [ -n "${QUICK:-}" ] || N=20; SEED=${SEED:-1}; REAL="kurono.datafs.fakereal=1"; TABLE_CUTS=0
check() { if [ "$2" -eq 0 ]; then echo "setupcut: PASS $1"; else echo "setupcut: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need sgdisk e2fsck fsck.fat mkfs.vfat mkntfs mkfs.ext4 mkswap mcopy mtype mdir losetup python3 debugfs md5sum awk truncate dd
rm -rf "$P".*; mkdir -p "$P"

mkcompact() {   # IMG: 3 GiB, the owner's eight other partitions (indices 1,2,3,4,6,7,8,9), gap between p4 and p6
    local img=$1 T=$P.mk; rm -rf "$T"; mkdir -p "$T"
    rm -f "$img"; truncate -s 3G "$img"
    sgdisk -o \
      -n 1:2048:+81920 -t 1:ef00 -c "1:EFI system partition" \
      -n 2:86016:+4096 -t 2:0c01 -c "2:Microsoft reserved partition" \
      -n 3:90112:+81920 -t 3:0700 -c 3:WININSTALL \
      -n 4:172032:+98304 -t 4:0700 -c "4:Basic data partition" \
      -n 6:5961728:+81920 -t 6:ef00 -c 6:ESPLINUX \
      -n 7:6043648:+131072 -t 7:8300 -c 7:debian \
      -n 8:6174720:+32768 -t 8:8200 -c 8:swap \
      -n 9:6207488:+81920 -t 9:2700 -c 9:WinRE "$img" > /dev/null || die "sgdisk compact"
    export MTOOLS_SKIP_CHECK=1
    truncate -s 40M "$T/p1"; mkfs.vfat -F 32 -n SYSTEM "$T/p1" > /dev/null
    mmd -i "$T/p1" ::EFI ::EFI/Microsoft ::EFI/Microsoft/Boot
    printf MZ > "$T/mz"; mcopy -i "$T/p1" "$T/mz" ::EFI/Microsoft/Boot/bootmgfw.efi
    truncate -s 2M "$T/p2"; printf MSR > "$T/p2"
    truncate -s 40M "$T/p3"; mkfs.vfat -F 32 -n WININSTALL "$T/p3" > /dev/null
    truncate -s 48M "$T/p4"; mkntfs -F -Q -L Windows "$T/p4" > /dev/null 2>&1 || die "mkntfs Windows"
    truncate -s 40M "$T/p6"; mkfs.vfat -F 32 -n ESPLINUX "$T/p6" > /dev/null
    mmd -i "$T/p6" ::EFI ::EFI/debian; mcopy -i "$T/p6" "$T/mz" ::EFI/debian/grubx64.efi
    truncate -s 64M "$T/p7"; mkfs.ext4 -q -F -L debian "$T/p7"
    truncate -s 16M "$T/p8"; mkswap -L SWAP "$T/p8" > /dev/null
    truncate -s 40M "$T/p9"; mkntfs -F -Q -L WinRE "$T/p9" > /dev/null 2>&1 || die "mkntfs WinRE"
    dd if="$T/p1" of="$img" bs=512 seek=2048 conv=notrunc status=none
    dd if="$T/p2" of="$img" bs=512 seek=86016 conv=notrunc status=none
    dd if="$T/p3" of="$img" bs=512 seek=90112 conv=notrunc status=none
    dd if="$T/p4" of="$img" bs=512 seek=172032 conv=notrunc status=none
    dd if="$T/p6" of="$img" bs=512 seek=5961728 conv=notrunc status=none
    dd if="$T/p7" of="$img" bs=512 seek=6043648 conv=notrunc status=none
    dd if="$T/p8" of="$img" bs=512 seek=6174720 conv=notrunc status=none
    dd if="$T/p9" of="$img" bs=512 seek=6207488 conv=notrunc status=none
    rm -rf "$T"; }

others() {   # IMG OUT: foreign partitions' bytes and GPT entries (indices 1,2,3,4,6,7,8,9)
    python3 "$HERE/setupcut.py" others "$1" > "$2" || die "others $1"; }

mkstick() {
    local sz mb part=$P.spart
    sz=$(stat -c%s "$W/build/kurono.elf"); kb=$(stat -c%s "$W/build/kurono_base.elf"); wb=0; [ -f "$W/build/boot/WALLS.PAK" ] && wb=$(stat -c%s "$W/build/boot/WALLS.PAK"); mb=$(( (sz + kb + wb) / 1048576 + 32 ))
    rm -f "$P.stick" "$part"
    truncate -s $((mb * 1048576)) "$part"; mkfs.fat -F 32 -n KURONOSET "$part" > /dev/null || die "mkfs.fat stick"
    export MTOOLS_SKIP_CHECK=1
    mmd -i "$part" ::EFI ::EFI/BOOT ::boot
    mcopy -i "$part" "$W/build/boot/kurono_setup_file.efi" ::EFI/BOOT/BOOTX64.EFI || die "stick loader"
    mcopy -i "$part" "$W/build/kurono.elf" ::boot/kurono.elf || die "stick kurono.elf"
    mcopy -i "$part" "$W/build/kurono_base.elf" ::boot/kurono_base.elf || die "stick kurono_base.elf"
    [ -f "$W/build/boot/WALLS.PAK" ] && mcopy -i "$part" "$W/build/boot/WALLS.PAK" ::boot/WALLS.PAK
    truncate -s $(( (mb + 2) * 1048576 )) "$P.stick"
    sgdisk -o -n 1:2048:+$((mb * 2048)) -t 1:ef00 -c 1:SETUP "$P.stick" > /dev/null || die "sgdisk stick"
    dd if="$part" of="$P.stick" bs=1M seek=1 conv=notrunc status=none
    rm -f "$part"; }

stick_flags() {   # FLAGS
    python3 "$HERE/../kboot/mkkboot.py" "$P.kb" || die mkkboot
    printf '%s\n' "$REAL kurono.boot.nodecide=1 kurono.apthreads=1 kurono.installer=1 kurono.installer.auto=1 kurono.setup.linux=none kurono.setup.download=0 $1" > "$P.kf"
    export MTOOLS_SKIP_CHECK=1
    mcopy -o -i "$P.stick@@1048576" "$P.kb" ::KBOOT.CFG || die "stick KBOOT.CFG"
    mcopy -o -i "$P.stick@@1048576" "$P.kf" ::KFLAGS.TXT || die "stick KFLAGS.TXT"; }

setup_boot() {   # IMG TAG FLAGS [WLOG]
    local wl=${4:-} r
    stick_flags "$3"
    if [ -n "$wl" ]; then
        BLKLOG="$wl" STOP_RX='\[setup\] install done' STOP_GRACE=${GRACE:-2} EFI=1 STICK="$P.stick" \
            bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_$2" "$1" 200 "" > "$P.$2.boot" 2>&1
    else
        STOP_RX='\[setup\] install done' STOP_GRACE=${GRACE:-2} EFI=1 STICK="$P.stick" \
            bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_$2" "$1" 200 "" > "$P.$2.boot" 2>&1
    fi
    L=${P}_$2.log
    grep -aq '\[setup\] install done in' "$L" && [ "$(panic_count "$L")" = 0 ]; r=$?
    check "$2: the setup finished, no panic" $r; }

boot_installed() {   # IMG TAG
    local e o r l
    e=$(part_extent "$1" KURONO); [ -n "$e" ] || { check "$2: KURONO partition present" 1; return; }
    read -r a b <<< "$(part_extent "$1" KURONO)"; o=$((a * 512))
    printf '%s\n' "$REAL kurono.boot.nodecide=1 kurono.apthreads=1 kurono.ken.enforce=0 kurono.gui.run=settings kurono.power.test=shutdown kurono.power.test.delay=9000" > "$P.kf2"
    MTOOLS_SKIP_CHECK=1 mcopy -o -i "$1@@$o" "$P.kf2" ::KFLAGS.TXT || { check "$2: KFLAGS.TXT on KURONO" 1; return; }
    DOWN_RX='\[power\] powering the machine off' EFI=1 bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_$2" "$1" 150 "" > "$P.$2.boot" 2>&1
    L=${P}_$2.log
    grep -aq '\[power\] powering the machine off' "$L" && [ "$(panic_count "$L")" = 0 ]; r=$?
    check "$2: installed system booted and powered off, no panic" $r
    grep -aq '\[datafs\] Active: the mount table serves the' "$L"; r=$?
    check "$2: the data volume is served" $r
    e2fsck_img "$1" "$2 e2fsck"
    fatcheck_img "$1" "$2 fsck.fat"; }

e2fsck_img() {   # IMG LABEL
    local e l r
    e=$(part_extent "$1" KURONO-DATA); [ -n "$e" ] || { check "$2: KURONO-DATA present" 1; return; }
    l=$(loop "$1" ${e% *} ${e#* } -r)
    e2fsck -fn "$l" > "$P.fsck" 2>&1; r=$?
    losetup -d "$l"; [ $r = 0 ] || grep -v 'could be shorter\|^$' "$P.fsck" | head -8
    check "$2 (e2fsck -fn rc=$r)" $r; }
fatcheck_img() {   # IMG LABEL
    local e l r
    e=$(part_extent "$1" KURONO); [ -n "$e" ] || { check "$2: KURONO present" 1; return; }
    l=$(loop "$1" ${e% *} ${e#* } -r)
    fsck.fat -n "$l" > "$P.fat" 2>&1; r=$?
    losetup -d "$l"; [ $r = 0 ] || tail -6 "$P.fat"
    check "$2 (fsck.fat -n rc=$r)" $r; }

loop() { losetup --find --show --offset $(($2 * 512)) --sizelimit $((($3 - $2 + 1) * 512)) ${4:-} "$1"; }

user_file() {   # IMG [new] - the sha256 of a file on KURONO-DATA; new: write it first
    local e l
    e=$(part_extent "$1" KURONO-DATA); [ -n "$e" ] || { echo none; return; }
    l=$(loop "$1" ${e% *} ${e#* } $([ -n "${2:-}" ] || echo -r))
    if [ -n "${2:-}" ]; then
        mkdir -p "$P.um"; mount "$l" "$P.um" && { mkdir -p "$P.um/home/user/keep"; head -c 3000000 /dev/urandom > "$P.um/home/user/keep/mine.bin"; umount "$P.um"; }; rmdir "$P.um"
    fi
    debugfs -R 'cat /home/user/keep/mine.bin' "$l" 2>/dev/null | sha256sum | cut -c1-64; losetup -d "$l"; }

recording() {   # BASE TAG WLOG FLAGS
    local base=$1 tag=$2 wl=$3 flags=$4 r
    rm -f "$wl"; truncate -s 2G "$wl"
    cp --sparse=always "$base" "$P.$tag.img"
    setup_boot "$P.$tag.img" "$tag" "$flags" "$wl"
    setup_boot_done=$?; }

cuts_case() {   # NAME BASE WLOG SNAPBEFORE FLAGS
    local name=$1 base=$2 wl=$3 snap=$4 flags=$5 idx k=0 n r
    local idxs="$P.$name.idx"
    python3 "$HERE/setupcut.py" pickflush "$wl" "$base" "$N" "$SEED" > "$idxs" 2> "$P.$name.pick" || { check "$name: cut points picked" 1; return; }
    cat "$P.$name.pick" | sed 's/^/  /'
    while read -r idx; do
        [ -n "$idx" ] || continue; k=$((k + 1)); local st=$P.cut.img
        rm -f "$st"
        python3 "$HERE/setupcut.py" apply "$base" "$wl" "$idx" "$st" > "$P.ap" 2>&1 || { check "$name cut $k (entry $idx): state built" 1; continue; }
        python3 "$HERE/setupcut.py" gptcheck "$st" > "$P.gc"; r=$?
        cat "$P.gc" | sed 's/^/  /'; check "$name cut $k (entry $idx): at least one GPT copy is valid" $r
        local onebad=0
        grep -q 'primary=bad backup=ok' "$P.gc" && onebad=1
        grep -q 'primary=ok backup=bad' "$P.gc" && onebad=1
        others "$st" "$P.now"; cmp -s "$P.now" "$snap"; r=$?
        [ $r = 0 ] || diff "$P.now" "$snap" | head -6
        check "$name cut $k (entry $idx): other partitions and entries unchanged" $r
        sgdisk -p "$st" > /dev/null 2>&1; r=$?
        check "$name cut $k (entry $idx): sgdisk reads every partition" $r
        if [ "$onebad" = 1 ]; then
            TABLE_CUTS=$((TABLE_CUTS + 1))
            echo "setupcut: cut $k (entry $idx) left one GPT copy damaged: the setup's Repair first"
        fi
        setup_boot "$st" "${name}${k}set" "$flags kurono.setup.reinstall=1 kurono.setup.gptfix=1"
        grep -aE 'gptrepair\] (repaired|refused)|install that was cut off' "$L" | cut -c1-140
        boot_installed "$st" "${name}${k}boot"
        python3 "$HERE/setupcut.py" gptcheck "$st" > "$P.gc"; grep -q 'primary=ok backup=ok' "$P.gc" && sgdisk -v "$st" 2>&1 | grep -q 'No problems found'
        check "$name cut $k (entry $idx): both copies are the same at the end" $?
        others "$st" "$P.now"; cmp -s "$P.now" "$snap"; check "$name cut $k (entry $idx): other partitions unchanged at the end" $?
        [ -z "${USERSUM:-}" ] || { [ "$(user_file "$st")" = "$USERSUM" ]; check "$name cut $k (entry $idx): the user's file is still there" $?; }
        [ -n "${KEEP:-}" ] || rm -f "$st" "$P.now" "$P.now.hp"
    done < "$idxs"
    echo "setupcut: $k cuts in $name"; }

echo "== compact disk (3 GiB, the owner's layout)"
mkcompact "$P.compact"; others "$P.compact" "$P.before"; [ "$(wc -l < "$P.before")" = 8 ]; check "8 other partitions on the compact disk" $?
mkstick

if [ "${ONLY:-fresh}" = fresh ]; then
echo "== fresh install into the gap: record one install"
cp --sparse=always "$P.compact" "$P.fbase"
recording "$P.fbase" frec "$P.f.wlog" "kurono.setup.firstboot=test"
cuts_case fresh "$P.fbase" "$P.f.wlog" "$P.before" "kurono.setup.firstboot=test"
rm -rf "$P.f.wlog"
fi

if [ "${ONLY:-rein}" = rein ]; then
echo "== reinstall over a full ext4 install: record one reinstall"
cp --sparse=always "$P.compact" "$P.rbase"
setup_boot "$P.rbase" rmk "" || true
USERSUM=$(user_file "$P.rbase" new); [ "$USERSUM" != "$(printf '' | sha256sum | cut -c1-64)" ] && [ "$USERSUM" != none ]; check "a file of the user on KURONO-DATA" $?
recording "$P.rbase" rrec "$P.r.wlog" "kurono.setup.reinstall=1 kurono.setup.firstboot=test"
cuts_case rein "$P.rbase" "$P.r.wlog" "$P.before" "kurono.setup.reinstall=1 kurono.setup.firstboot=test"
rm -rf "$P.r.wlog"
fi

if [ "${ONLY:-split}" = split ]; then
USERSUM=""
echo "== split of an old KURONO.KFS install: record one split reinstall"
cp --sparse=always "$P.compact" "$P.sbase"
setup_boot "$P.sbase" smk "kurono.datafs=kfs" || true
recording "$P.sbase" srec "$P.s.wlog" "kurono.setup.reinstall=1 kurono.setup.firstboot=test"
cuts_case split "$P.sbase" "$P.s.wlog" "$P.before" "kurono.setup.reinstall=1 kurono.setup.firstboot=test"
rm -rf "$P.s.wlog"

[ -n "${KEEP:-}" ] && echo "setupcut: kept $P.*" || rm -rf "$P".*
fi

[ $FAILS = 0 ] && echo "setupcut: PASS all ($WT $TAG, table-copy cuts=$TABLE_CUTS)" || echo "setupcut: FAIL $FAILS check(s) ($WT $TAG, table-copy cuts=$TABLE_CUTS)"
[ $FAILS = 0 ]

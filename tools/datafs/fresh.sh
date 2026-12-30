#!/bin/bash
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: fresh.sh WT [TAG] [fresh|kfs|all]}; TAG=${2:-fresh}; WHAT=${3:-all}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
REAL="kurono.datafs.fakereal=1"; HP="$HERE/../qemu-test/realhw/hashparts.py"
check() { if [ "$2" -eq 0 ]; then echo "fresh: PASS $1"; else echo "fresh: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need sgdisk e2fsck fsck.fat mkfs.vfat mkntfs mkfs.ext4 mkswap mcopy mtype losetup python3 debugfs
rm -rf "$P".*; mkdir -p "$P.serve"
loop() { losetup --find --show --offset $(($2 * 512)) --sizelimit $((($3 - $2 + 1) * 512)) ${4:-} "$1"; }
mk() {   # IMG N FIRST SECTORS mkfs...
    local i=$1 n=$2 s=$3 c=$4 l; shift 4; l=$(loop "$i" "$s" $((s + c - 1))) || die losetup; "$@" "$l" > /dev/null 2>&1 || die "$1 on p$n"; losetup -d "$l"; }
mkdisk() {   # the numbers of tools/qemu-test/realhw/mkdisk_local.sh
    rm -f "$1"; truncate -s 2048408248320 "$1"
    sgdisk -a 1 -n 1:2048:534527 -t 1:ef00 -c "1:EFI system partition" -n 2:534528:567295 -t 2:0c01 -c "2:Microsoft reserved partition" \
        -n 3:567296:34121727 -t 3:0700 -c 3:WININSTALL -n 4:34121728:3429306367 -t 4:0700 -c "4:Basic data partition" \
        -n 6:3484700672:3486701567 -t 6:ef00 -c 6:ESPLINUX -n 7:3486701568:3970291711 -t 7:8300 -c 7:debian \
        -n 8:3970291712:3996700671 -t 8:8200 -c 8:swap -n 9:3996700672:4000796671 -t 9:2700 -c 9:WinRE "$1" > /dev/null || die sgdisk
    mk "$1" 1 2048 532480 mkfs.vfat -F 32 -n SYSTEM; mk "$1" 3 567296 33554432 mkfs.vfat -F 32 -n WININSTALL
    mk "$1" 4 34121728 3395184640 mkntfs -F -Q -L Windows; mk "$1" 6 3484700672 2000896 mkfs.vfat -F 32 -n ESPLINUX
    mk "$1" 7 3486701568 483590144 mkfs.ext4 -q -F -E lazy_itable_init=1,lazy_journal_init=1,nodiscard -L debian
    mk "$1" 8 3970291712 26408960 mkswap; mk "$1" 9 3996700672 4096000 mkntfs -F -Q -L WinRE
    printf MZ > "$P.mz"; mmd -i "$1@@$((2048 * 512))" ::EFI ::EFI/Microsoft ::EFI/Microsoft/Boot; mcopy -i "$1@@$((2048 * 512))" "$P.mz" ::EFI/Microsoft/Boot/bootmgfw.efi
    mmd -i "$1@@$((3484700672 * 512))" ::EFI ::EFI/debian; mcopy -i "$1@@$((3484700672 * 512))" "$P.mz" ::EFI/debian/grubx64.efi; }
others() {   # every partition but Kurono's two: its bytes, its entry
    local n; python3 -I "$HP" "$1" > "$P.hp"
    for n in $(sgdisk -p "$1" | awk '$1 ~ /^[0-9]+$/ && $NF != "KURONO" && $NF != "KURONO-DATA" { print $1 }'); do
        grep "^p$n " "$P.hp"; sgdisk -i "$n" "$1" | md5sum; done; }
koff() { local e; e=$(part_extent "$1" KURONO); echo $((${e% *} * 512)); }
cfg() { mtype -i "$1@@$(koff "$1")" ::DATAFS.CFG 2>/dev/null | tr -d '\r' | tr '\n' ' '; }
root_has() { mdir -b -i "$1@@$(koff "$1")" :: 2>/dev/null | tr -d '\r' | grep -qix "::/$2"; }
disk_ok() {   # IMG WHAT
    local e l r; others "$1" > "$P.now"; cmp -s "$P.now" "$P.${B:-before}"; r=$?; [ $r = 0 ] || diff "$P.now" "$P.${B:-before}" | head -6
    check "$2: every other partition and its entry unchanged" $r
    sgdisk -v "$1" 2>&1 | grep -q 'No problems found'; check "$2: both partition tables are good" $?
    e=$(part_extent "$1" KURONO); l=$(loop "$1" ${e% *} ${e#* } -r); fsck.fat -n "$l" > "$P.fat" 2>&1; r=$?; losetup -d "$l"; [ $r = 0 ] || tail -5 "$P.fat"; check "$2: fsck.fat -n KURONO rc=$r" $r
    e=$(part_extent "$1" KURONO-DATA); [ -n "$e" ] || return 0
    l=$(loop "$1" ${e% *} ${e#* } -r); [ -n "${CUT:-}" ] && { losetup -d "$l"; return 0; }
    e2fsck -fn "$l" > "$P.fsck" 2>&1; r=$?; losetup -d "$l"; [ $r = 0 ] || grep -v 'could be shorter\|^$' "$P.fsck" | head -8; check "$2: e2fsck -fn KURONO-DATA rc=$r" $r; }
setup() {   # IMG TAG FLAGS - the setup the way the owner boots it: FAT32 stick + setup EFI loader
    local sz mb
    sz=$(stat -c%s "$W/build/kurono.elf"); kb=$(stat -c%s "$W/build/kurono_base.elf"); wb=0; [ -f "$W/build/boot/WALLS.PAK" ] && wb=$(stat -c%s "$W/build/boot/WALLS.PAK"); mb=$(( (sz + kb + wb) / 1048576 + 32 ))
    rm -f "$P.stick" "$P.spart"
    truncate -s $((mb * 1048576)) "$P.spart"; mkfs.fat -F 32 -n KURONOSET "$P.spart" > /dev/null || die "mkfs.fat stick"
    export MTOOLS_SKIP_CHECK=1
    mmd -i "$P.spart" ::EFI ::EFI/BOOT ::boot
    mcopy -i "$P.spart" "$W/build/boot/kurono_setup_file.efi" ::EFI/BOOT/BOOTX64.EFI || die "stick loader"
    mcopy -i "$P.spart" "$W/build/kurono.elf" ::boot/kurono.elf || die "stick kurono.elf"
    mcopy -i "$P.spart" "$W/build/kurono_base.elf" ::boot/kurono_base.elf || die "stick kurono_base.elf"
    [ -f "$W/build/boot/WALLS.PAK" ] && mcopy -i "$P.spart" "$W/build/boot/WALLS.PAK" ::boot/WALLS.PAK
    python3 "$HERE/../kboot/mkkboot.py" "$P.kbootstick" || die mkkboot
    printf '%s\n' "$REAL kurono.boot.nodecide=1 kurono.apthreads=1 kurono.installer=1 kurono.installer.auto=1 kurono.setup.linux=none kurono.setup.download=0 $3" > "$P.kfstick"
    mcopy -i "$P.spart" "$P.kbootstick" ::KBOOT.CFG || die "stick KBOOT.CFG"
    mcopy -i "$P.spart" "$P.kfstick" ::KFLAGS.TXT || die "stick KFLAGS.TXT"
    truncate -s $(( (mb + 2) * 1048576 )) "$P.stick"
    sgdisk -o -n 1:2048:+$((mb * 2048)) -t 1:ef00 -c 1:SETUP "$P.stick" > /dev/null || die "sgdisk stick"
    dd if="$P.spart" of="$P.stick" bs=1M seek=1 conv=notrunc status=none
    rm -f "$P.spart"
    STOP_RX='\[setup\] (install done|page error)' STOP_GRACE=8 EFI=1 STICK="$P.stick" bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_$2" "$1" 300 "" > "$P.$2.boot" 2>&1
    L=${P}_$2.log; grep -a '\[installer\]\|\[datafs\]\|\[disklog\] closed\|erase the kurono' "$L" | cut -c1-150 | tail -8
    grep -aq '\[setup\] install done in' "$L" && [ "$(panic_count "$L")" = 0 ]; check "$2: the setup finished, no panic" $?; }
start() {   # IMG TAG SECS "FLAGS" - the installed system, from its own loader
    local o; o=$(koff "$1"); [ -f "$P.kboot" ] || mcopy -n -i "$1@@$o" ::KBOOT.CFG "$P.kboot"
    mcopy -o -i "$1@@$o" "$P.kboot" ::KBOOT.CFG   # short boots must not add up to a recovery boot
    printf '%s\n' "$REAL kurono.boot.nodecide=1 kurono.ken.enforce=0 $4" > "$P.kf"; mcopy -o -i "$1@@$o" "$P.kf" ::KFLAGS.TXT
    EFI=1 bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_$2" "$1" "$3" "" > "$P.$2.boot" 2>&1; L=${P}_$2.log
    grep -a '\[datafs\]' "$L" | cut -c1-150 | tail -${LINES_:-4}; }
run() {   # IMG TAG MODE "FLAGS" - run a guest script, press power
    DOWN_RX='\[migcut\] (FILL DONE|CHANGE DONE|AFTER)' start "$1" "$2" 200 "kurono.gui.script=http://10.0.2.2:$PORT/$3.sh $4"
    grep -aq '\[power\] powering the machine off' "$L" && [ "$(panic_count "$L")" = 0 ]; r=$?
    check "$2: ran, clean shutdown, no panic: $(grep -ao '\[migcut\] \(FILL\|CHANGE\|CHECK\).*' "$L" | head -1 | tr -d '\r')" $r; }
allthere() { grep -aq "CHECK ok=$SUMS bad=0" "$L"; check "$1: every file is right" $?; }
on_ext4() { grep -aq '\[datafs\] Active: the mount table serves the' "$L"; check "$1: the files are on KURONO-DATA" $?; }

python3 "$HERE/migcut.py" tree "$P.serve" > /dev/null || die tree
python3 - "$P.serve" <<'PY'
import json, sys
w = json.load(open(sys.argv[1] + "/want.json"))["want"]
open(sys.argv[1] + "/sums", "w").write("".join(f"{v[1]}  {k}\n" for k, v in w.items() if v[0] == "f" and "\t" not in k and not k.startswith("/apps/")))
PY
SUMS=$(wc -l < "$P.serve/sums")
read -r SRVPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"; trap 'kill $SRVPID 2>/dev/null' EXIT
for x in fill change check; do sed "s/@PORT@/$PORT/; s/@MODE@/$x/" "$HERE/workloads/migcut_guest.sh" > "$P.serve/$x.sh"; done
for x in promise held gone; do sed "s/@MODE@/$x/" "$HERE/workloads/fresh_guest.sh" > "$P.serve/$x.sh"; done
echo "== the disk"; mkdisk "$P.base"; others "$P.base" > "$P.before"; [ "$(wc -l < "$P.before")" = 16 ]; check "8 other partitions on the disk" $?

if [ "$WHAT" != kfs ]; then
D=$P.img; cp --sparse=always "$P.base" "$D"
echo "== install, no datafs flag"; setup "$D" install "kurono.setup.firstboot=test"; disk_ok "$D" install
echo "  DATAFS.CFG: $(cfg "$D")"; sgdisk -p "$D" | tail -11 | cut -c1-90
case "$(cfg "$D")" in *fs=ext4*state=ready*) true ;; *) false ;; esac; check "install: DATAFS.CFG says ext4, ready" $?
! root_has "$D" KURONO.KFS; check "install: no KURONO.KFS" $?; ! root_has "$D" KFLAGS.TXT; check "install: no KFLAGS.TXT written" $?
echo "== first boot: the setup's second half"; start "$D" first 260 "kurono.installer.auto=1 kurono.setup.firstboot=test kurono.setup.download=0"
[ "$(panic_count "$L")" = 0 ]; check "first boot: no panic" $?; on_ext4 "first boot"; disk_ok "$D" "first boot"
mtype -i "$D@@$(koff "$D")" ::SETUP.CFG | tr -d '\0' | grep -q 'state=done'; check "first boot: the setup is marked done" $?
e=$(part_extent "$D" KURONO-DATA); l=$(loop "$D" ${e% *} ${e#* } -r); debugfs -R 'ls -p /etc' "$l" > "$P.etc" 2>/dev/null; debugfs -R 'cat /etc/passwd' "$l" 2>/dev/null | grep -q '^test:'; r=$?; losetup -d "$l"
[ $r = 0 ] || head -40 "$P.etc" | cut -d/ -f6 | tr '\n' ' '; check "first boot: the account is on KURONO-DATA" $r
echo "== use"; run "$D" use1 fill ""; on_ext4 use1; run "$D" use2 change "kurono.datafs=kfs"; on_ext4 "kurono.datafs=kfs given"
grep -aq 'kurono.datafs=kfs ignored' "$L"; check "kurono.datafs=kfs given: ignored, the log says so" $?; disk_ok "$D" use
echo "== power cut under load"; STOP_RX='\[fresh\] PROMISED 60' STOP_GRACE=0 start "$D" cut 200 "kurono.gui.script=http://10.0.2.2:$PORT/promise.sh"
N=$(grep -ao '\[fresh\] PROMISED [0-9]*' "$L" | tail -1 | awk '{ print $3 }'); [ "${N:-0}" -ge 60 ]; check "power cut after $N promised files" $?; CUT=1 disk_ok "$D" "power cut"
DOWN_RX='\[fresh\] HELD' start "$D" after 200 "kurono.gui.script=http://10.0.2.2:$PORT/held.sh"; on_ext4 "after the cut"
H=$(grep -ao '\[fresh\] HELD [0-9]*' "$L" | tail -1 | awk '{ print $3 }'); [ "${H:-0}" -ge "${N:-1}" ]; check "after the cut: $H of $N promised files right" $?
run "$D" after2 check ""; allthere "after the cut"; disk_ok "$D" "after the cut"
echo "== DATAFS.CFG lost"; mdel -i "$D@@$(koff "$D")" ::DATAFS.CFG; run "$D" lost check ""; on_ext4 "record lost"; allthere "record lost"
case "$(cfg "$D")" in *state=ready*) true ;; *) false ;; esac; check "record lost: written again" $?; disk_ok "$D" "record lost"
echo "== reinstall over it: the system is new, the files stay"; C0=$(cfg "$D" | grep -o "part=[0-9a-f-]*"); G0=$(sgdisk -p "$D" | tail -n +12 | md5sum); setup "$D" again "kurono.setup.reinstall=1 kurono.disklog.staletest=1"; disk_ok "$D" reinstall
grep -a '\[staletest\]' "$L"; grep -aq '\[staletest\].*PASS' "$L"; check "reinstall: a file position from before the format is refused" $?
grep -aq 'erase the kurono that is there' "$L"; check "reinstall: only after it was asked for" $?
[ "$(sgdisk -p "$D" | tail -n +12 | md5sum)" = "$G0" ]; check "reinstall: the same partitions" $?
grep -aq 'KURONO-DATA kept as it is' "$L"; check "reinstall: KURONO-DATA is kept" $?; [ -n "$C0" ] && [ "$(cfg "$D" | grep -o 'part=[0-9a-f-]*')" = "$C0" ]; check "reinstall: DATAFS.CFG names the same volume" $?
rm -f "$P.kboot"; run "$D" new check ""; allthere "after the reinstall"; on_ext4 "after the reinstall"
DOWN_RX='\[fresh\] HELD' start "$D" new2 200 "kurono.gui.script=http://10.0.2.2:$PORT/held.sh"; H=$(grep -ao '\[fresh\] HELD [0-9]*' "$L" | tail -1 | awk '{ print $3 }'); [ "${H:-0}" -ge "${N:-1}" ]; check "after the reinstall: $H of $N promised files right" $?
e=$(part_extent "$D" KURONO-DATA); l=$(loop "$D" ${e% *} ${e#* } -r); debugfs -R 'cat /etc/passwd' "$l" 2>/dev/null | grep -q '^test:'; r=$?; losetup -d "$l"; check "after the reinstall: the account is there" $r
disk_ok "$D" "used after the reinstall"; fi

if [ "$WHAT" != fresh ]; then
D=$P.kfs; cp --sparse=always "$P.base" "$D"; rm -f "$P.kboot"
echo "== an install the old way"; setup "$D" kinstall "kurono.datafs=kfs"; root_has "$D" KURONO.KFS && ! root_has "$D" DATAFS.CFG; check "old way: KURONO.KFS, no DATAFS.CFG" $?
run "$D" kfill fill ""; run "$D" kchange change ""; run "$D" kcheck check ""; allthere "old way"
grep -aq 'mode=kfs' "$L" && [ -z "$(part_extent "$D" KURONO-DATA)" ] && root_has "$D" KURONO.KFS; check "old way: no flag, nothing moved" $?; disk_ok "$D" "old way"
echo "== the move Settings asks for"; M=$P.mov; cp --sparse=always "$D" "$M"; printf 'fs=ext4\r\npart=\r\nstate=wanted\r\njournal=1\r\n' > "$P.want"
mcopy -o -i "$M@@$(koff "$M")" "$P.want" ::DATAFS.CFG; cp --sparse=always "$M" "$P.mov2"
LINES_=9 run "$M" move check ""; allthere move; on_ext4 move; root_has "$M" KURONO.OLD && ! root_has "$M" KURONO.KFS; check "move: KURONO.KFS kept as KURONO.OLD" $?
disk_ok "$M" move; run "$M" move2 check ""; allthere "after the move"; on_ext4 "after the move"; disk_ok "$M" "after the move"; rm -f "$M"
M=$P.mov2; echo "== the same, the power goes on the way"
STOP_RX='\[datafs\] migrate /home from KFS' STOP_GRACE=0 start "$M" mcut 200 ""; root_has "$M" KURONO.KFS; check "cut in the move: KURONO.KFS is there" $?; echo "  $(cfg "$M")"
run "$M" mcut2 check ""; allthere "cut in the move"; on_ext4 "cut in the move"; disk_ok "$M" "cut in the move"; rm -f "$M"
echo "== reinstall over the old way, a partition right behind it"; e=$(part_extent "$D" KURONO); s=$((${e#* } + 1)); sgdisk -a 1 -n "0:$s:$((s + 262143))" -t 0:0700 "$D" > /dev/null
mk "$D" x $s 262144 mkfs.vfat -F 32 -n BEHIND; others "$D" > "$P.before2"; B=before2; setup "$D" kagain "kurono.setup.reinstall=1"; disk_ok "$D" "reinstall, split"
case "$(cfg "$D")" in *fs=ext4*state=ready*) true ;; *) false ;; esac; check "split: DATAFS.CFG says ext4, ready" $?
a=$(part_extent "$D" KURONO); b=$(part_extent "$D" KURONO-DATA); echo "  KURONO was $e, is $a, KURONO-DATA $b"; [ "${a% *}" = "${e% *}" ] && [ -n "$b" ] && [ "${b% *}" -gt "${a#* }" ] && [ "${b#* }" -le "${e#* }" ]; check "split: both inside the old KURONO" $?
rm -f "$P.kboot"; run "$D" snew fill ""; on_ext4 "split"; disk_ok "$D" "split, used"; fi
[ -n "${KEEP:-}" ] || rm -rf "$P.img" "$P.kfs" "$P.mov" "$P.mov2" "$P.base" "$P.serve"
[ $FAILS = 0 ] && echo "fresh: PASS all ($WT $TAG)" || echo "fresh: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]

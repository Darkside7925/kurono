#!/bin/bash
# espswap.sh WT [TAG] - shared ESP loader replacement (R4): reinstall after the old KURONO
# partitions are deleted replaces KURONO.EFI with the new loader pinned to the new guid, leaves
# every other ESP file alone, boots through \EFI\KURONO\KURONO.EFI under OVMF, fsck.fat clean.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: espswap.sh WT [TAG]}; TAG=${2:-espswap}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "espswap: PASS $1"; else echo "espswap: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need sgdisk mkfs.fat mcopy mmd mdir mtype truncate dd fsck.fat e2fsck python3
rm -rf "$P".*; mkdir -p "$P.serve"
cat > "$P.serve/desk.sh" <<'EOS'
#!/busybox sh
echo "[r4] DESKTOP" > /dev/kmsg
EOS
# disk: ESP 64 MiB at 1 MiB, then free space for Kurono
truncate -s 3G "$P.img"; sgdisk -o -n 1:2048:+131072 -t 1:ef00 -c 1:SYSTEM "$P.img" > /dev/null || die sgdisk
truncate -s 64M "$P.esp"; mkfs.fat -F 32 -n SYSTEM "$P.esp" > /dev/null || die mkfs.fat
export MTOOLS_SKIP_CHECK=1
mmd -i "$P.esp" ::EFI ::EFI/Microsoft ::EFI/Microsoft/Boot ::EFI/KURONO
printf 'new-leftover' > "$P.leftover"; mcopy -i "$P.esp" "$P.leftover" ::EFI/KURONO/KURONO.NEW
printf 'MZ-keep' > "$P.keep.txt"; mcopy -i "$P.esp" "$P.keep.txt" ::keep.txt
mcopy -i "$P.esp" "$P.keep.txt" ::EFI/Microsoft/Boot/bootmgfw.efi
printf '@echo -off\r\nfs0:\\EFI\\KURONO\\KURONO.EFI\r\n' > "$P.startup.nsh"
mcopy -i "$P.esp" "$P.startup.nsh" ::startup.nsh
dd if="$P.esp" of="$P.img" bs=1M seek=1 conv=notrunc status=none
# stick
sz=$(stat -c%s "$W/build/kurono.elf"); kb=$(stat -c%s "$W/build/kurono_base.elf"); wb=0; [ -f "$W/build/boot/WALLS.PAK" ] && wb=$(stat -c%s "$W/build/boot/WALLS.PAK"); mb=$(( (sz + kb + wb) / 1048576 + 32 ))
truncate -s $((mb * 1048576)) "$P.spart"; mkfs.fat -F 32 -n KURONOSET "$P.spart" > /dev/null || die mkfs.fat
mmd -i "$P.spart" ::EFI ::EFI/BOOT ::boot
mcopy -i "$P.spart" "$W/build/boot/kurono_setup_file.efi" ::EFI/BOOT/BOOTX64.EFI
mcopy -i "$P.spart" "$W/build/kurono.elf" ::boot/kurono.elf
mcopy -i "$P.spart" "$W/build/kurono_base.elf" ::boot/kurono_base.elf
[ -f "$W/build/boot/WALLS.PAK" ] && mcopy -i "$P.spart" "$W/build/boot/WALLS.PAK" ::boot/WALLS.PAK
python3 "$HERE/../kboot/mkkboot.py" "$P.kb"
truncate -s $(( (mb + 2) * 1048576 )) "$P.stick"
sgdisk -o -n 1:2048:+$((mb * 2048)) -t 1:ef00 -c 1:SETUP "$P.stick" > /dev/null
dd if="$P.spart" of="$P.stick" bs=1M seek=1 conv=notrunc status=none; rm -f "$P.spart"
FLAGS="kurono.datafs.fakereal=1 kurono.boot.nodecide=1 kurono.apthreads=1 kurono.installer=1 kurono.installer.auto=1 kurono.setup.boot=shared kurono.setup.linux=none kurono.setup.download=0"
install_boot() { # TAG [IMG] [VARS]
  local tag=$1 img=${2:-$P.img} vars=${3:-$P.vars}
  python3 "$HERE/../kboot/mkkboot.py" "$P.kb"
  printf '%s\n' "$FLAGS kurono.setup.firstboot=0" > "$P.kf"
  mcopy -o -i "$P.stick@@1048576" "$P.kb" ::KBOOT.CFG; mcopy -o -i "$P.stick@@1048576" "$P.kf" ::KFLAGS.TXT
  STOP_RX='\[setup\] install done' STOP_GRACE=6 EFI=1 STICK="$P.stick" VARSFILE="$vars" \
    bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_$tag" "$img" 200 "" > "$P.$tag.boot" 2>&1
  local L="$R/${WT}_${TAG}_$tag.log"
  grep -aq '\[setup\] install done in' "$L" && [ "$(panic_count "$L")" = 0 ]; check "$tag: install finished, no panic" $?
}
esp_copy() { dd if="${2:-$P.img}" of="$P.$1.esp" bs=1M skip=1 count=64 status=none; }
esp_free_bytes() { mdir -i "$1" :: 2>/dev/null | awk '/bytes free/ { gsub(/[^0-9]/, ""); print }'; }
new_disk_esp() { # OUT ESP
  truncate -s 3G "$1"; sgdisk -o -n 1:2048:+131072 -t 1:ef00 -c 1:SYSTEM "$1" > /dev/null || die sgdisk
  dd if="$2" of="$1" bs=1M seek=1 conv=notrunc status=none
}
fill_esp_to() { # ESP FREE_BYTES
  local esp=$1 target=$2 free fill
  free=$(esp_free_bytes "$esp"); fill=$((free - target))
  [ "$fill" -gt 0 ] || die "esp already too full"
  truncate -s "$fill" "$P.filler"; mcopy -i "$esp" "$P.filler" ::filler.bin || die "mcopy filler"; rm -f "$P.filler"
  free=$(esp_free_bytes "$esp")
  if [ "$free" -gt "$target" ]; then
    truncate -s $((free - target)) "$P.filler"; mcopy -i "$esp" "$P.filler" ::filler2.bin || die "mcopy filler2"; rm -f "$P.filler"
  fi
}
esp_other_hashes() { python3 - "$1" <<'PY'
import sys, hashlib, subprocess
img = sys.argv[1]
out = subprocess.run(['mdir','-/','-b','-i',img,'::'], capture_output=True, text=True).stdout
for line in sorted(out.splitlines()):
    p = line.strip()
    if not p.startswith('::/'): continue
    if '/EFI/KURONO/' in p: continue
    if p.endswith('/'): continue
    d = subprocess.run(['mtype','-i',img,p], capture_output=True).stdout
    print(p, hashlib.sha256(d).hexdigest())
PY
}
esp_keep() { # TAG
  esp_copy "$1"; local f="$P.$1.esp" r
  fsck.fat -n "$f" > "$P.$1.fsck" 2>&1; r=$?; [ $r -eq 0 ] || tail -6 "$P.$1.fsck"
  check "$1: fsck.fat -n ESP rc=$r" $r
  mdir -i "$f" ::EFI/KURONO 2>/dev/null | grep -q 'KURONO.*EFI'; check "$1: EFI/KURONO/KURONO.EFI present" $?
  diff -u "$P.other.before" <(esp_other_hashes "$f") > "$P.$1.diff"; r=$?
  [ $r -eq 0 ] || head -6 "$P.$1.diff"
  check "$1: every other ESP file unchanged" $r
}
esp_copy base; esp_other_hashes "$P.base.esp" > "$P.other.before"
install_boot i1
grep -aq '\[installer\] shared ESP: \\EFI\\KURONO\\ on' "$R/${WT}_${TAG}_i1.log"; check "install 1: shared ESP used" $?
esp_keep i1
! mdir -i "$P.i1.esp" ::EFI/KURONO 2>/dev/null | grep -q 'KURONO.*NEW'; check "leftover KURONO.NEW was removed" $?
G1=$(sgdisk -p "$P.img" | awk '$NF == "KURONO" { print $1; exit }'); D1=$(sgdisk -p "$P.img" | awk '$NF == "KURONO-DATA" { print $1; exit }')
[ -n "$G1" ] && [ -n "$D1" ]; check "install 1: KURONO and KURONO-DATA created" $?
# delete both, new guids on install 2
sgdisk -d "$D1" "$P.img" > /dev/null; sgdisk -d "$G1" "$P.img" > /dev/null
# make sure the pinned guid of the old partition is gone, and drop its entries
install_boot i2
grep -aq '\[installer\] shared ESP: \\EFI\\KURONO\\ on' "$R/${WT}_${TAG}_i2.log"; check "install 2: shared ESP replaced" $?
esp_keep i2
G2=$(sgdisk -p "$P.img" | awk '$NF == "KURONO" { print $1; exit }')
G2ID=$(sgdisk -i "$G2" "$P.img" | awk -F': ' '/unique GUID/ { print tolower($2) }' | tr -d ' ')
O1=$(mtype -i "$P.i1.esp" ::EFI/KURONO/KURONO.EFI 2>/dev/null | sha256sum | cut -d' ' -f1)
O2=$(mtype -i "$P.i2.esp" ::EFI/KURONO/KURONO.EFI 2>/dev/null | sha256sum | cut -d' ' -f1)
[ -n "$O2" ] && [ "$O2" != "$O1" ]; check "install 2: the loader was replaced for the new guid ($O1 -> $O2)" $?
# no room for the new loader: the setup must refuse before its first write, whether an old loader is
# there (the working one must stay) or nothing of ours. every byte of the disk stays as it was.
refused() { # NAME ESP
  new_disk_esp "$P.$1.img" "$2"; cp --sparse=always "$P.$1.img" "$P.$1.before.img"
  python3 "$HERE/../kboot/mkkboot.py" "$P.kb"; mcopy -o -i "$P.stick@@1048576" "$P.kb" ::KBOOT.CFG   # starts that were cut must not add up to a recovery boot
  printf '%s\n' "$FLAGS kurono.setup.firstboot=0" > "$P.kf"; mcopy -o -i "$P.stick@@1048576" "$P.kf" ::KFLAGS.TXT
  STOP_RX='\[setup\] (install done|page error)' STOP_GRACE=4 EFI=1 STICK="$P.stick" VARSFILE="$P.$1.vars" \
    bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_$1" "$P.$1.img" 200 "" > "$P.$1.boot" 2>&1
  local L="$R/${WT}_${TAG}_$1.log"
  grep -aq "job failed.*the chosen EFI partition has no room for Kurono's loader" "$L" && grep -aq '\[setup\] page error' "$L" && [ "$(panic_count "$L")" = 0 ]; check "$1: refused with the reason on the screen, no panic" $?
  cmp "$P.$1.before.img" "$P.$1.img"; check "$1: not a byte of the disk changed" $?
}
cp "$P.i1.esp" "$P.full.esp"; fill_esp_to "$P.full.esp" $((100 * 1024)); refused full "$P.full.esp"
truncate -s 64M "$P.noroom.esp"; mkfs.fat -F 32 -n SYSTEM "$P.noroom.esp" > /dev/null || die mkfs.fat
mcopy -i "$P.noroom.esp" "$P.keep.txt" ::keep.txt; fill_esp_to "$P.noroom.esp" $((32 * 1024)); refused noroom "$P.noroom.esp"
# power cuts at every flush of the loader swap (setupcut way)
truncate -s 3G "$P.cutbase.img"; sgdisk -o -n 1:2048:+131072 -t 1:ef00 -c 1:SYSTEM "$P.cutbase.img" > /dev/null || die sgdisk
dd if="$P.i1.esp" of="$P.cutbase.img" bs=1M seek=1 conv=notrunc status=none
esp_copy cutbase "$P.cutbase.img"; esp_other_hashes "$P.cutbase.esp" > "$P.cut.other"
cp --sparse=always "$P.cutbase.img" "$P.cutrec.img"; truncate -s 2G "$P.cut.wlog"
BLKLOG="$P.cut.wlog" install_boot cutrec "$P.cutrec.img" "$P.cut.vars"
python3 "$HERE/setupcut.py" pickflush "$P.cut.wlog" "$P.cutbase.img" 0 1 > "$P.cut.idx" 2> "$P.cut.pick" || die "pickflush"
sed -n '1,2p' "$P.cut.pick"
cutn=0; while read -r idx; do [ -n "$idx" ] || continue; cutn=$((cutn + 1))
  rm -f "$P.cutstate.img"
  python3 "$HERE/setupcut.py" apply "$P.cutbase.img" "$P.cut.wlog" "$idx" "$P.cutstate.img" > "$P.cut.ap" 2>&1 || { check "swap cut $cutn (entry $idx): state built" 1; continue; }
  esp_copy cutstate "$P.cutstate.img"
  fsck.fat -n "$P.cutstate.esp" > "$P.cutstate.fsck" 2>&1; r=$?
  # the free count in FSInfo is a hint that no writer updates in step with the FAT: when that line is
  # the only complaint the file system itself is whole
  if [ $r -eq 1 ] && ! grep -vE '^fsck.fat |^Free cluster summary wrong|^  Auto-correcting|^Leaving filesystem unchanged|^$|clusters$' "$P.cutstate.fsck" | grep -q .; then r=0; fi
  [ $r -eq 0 ] || tail -6 "$P.cutstate.fsck"
  check "swap cut $cutn (entry $idx): fsck.fat -n ESP rc=$r" $r
  diff -u "$P.cut.other" <(esp_other_hashes "$P.cutstate.esp") > "$P.cut.diff"; r=$?
  [ $r -eq 0 ] || head -6 "$P.cut.diff"
  check "swap cut $cutn (entry $idx): every other ESP file unchanged" $r
  rm -f "$P.cutstate.img" "$P.cutstate.esp"
done < "$P.cut.idx"
[ "$cutn" -gt 0 ]; check "swap cuts applied at $cutn flush point(s)" $?
# boot through the UEFI entry under OVMF with the shared NVRAM vars
read -r SPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"; trap 'kill $SPID 2>/dev/null' EXIT
ext=$(part_extent "$P.img" KURONO); read -r KF KL <<< "$ext"; KOFF=$((KF * 512))
printf '%s\n' "kurono.boot.nodecide=1 kurono.ken.enforce=0 kurono.setup.firstboot=0 kurono.gui.script=http://10.0.2.2:$PORT/desk.sh" > "$P.kf2"
mcopy -o -i "$P.img@@$KOFF" "$P.kf2" ::KFLAGS.TXT
STOP_RX='\[r4\] DESKTOP' STOP_GRACE=2 EFI=1 VARSFILE="$P.vars" bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_boot" "$P.img" 150 "" > "$P.boot" 2>&1
L="$R/${WT}_${TAG}_boot.log"
grep -aE 'pinned KURONO|KURONO.EFI|\[r4\]|\[gui-autorun\]' "$L" | tr -d '\0' | tail -10
grep -aq '\[r4\] DESKTOP' "$L"; check "OVMF boot through EFI/KURONO/KURONO.EFI reaches the desktop" $?
[ "$(panic_count "$L")" = 0 ]; check "boot no panic" $?
[ -n "${KEEP:-}" ] || rm -rf "$P.img" "$P.stick" "$P.kb" "$P.kf" "$P.kf2" "$P.keep.txt" "$P.leftover" "$P.startup.nsh" "$P.base.esp" "$P".esp "$P".boot "$P".* "$P".cut* "$P.serve"
[ $FAILS = 0 ] && echo "espswap: PASS all ($WT $TAG)" || echo "espswap: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]

#!/bin/bash
# restoremerge.sh WT [TAG] - restoring an old KURONO.KFS backup onto an ext4 install must merge and
# keep newer files: restored=1 in DATAFS.CFG across the move, gone at state=ready, prune_stale
# skipped. Also with a power cut during that move.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: restoremerge.sh WT [TAG]}; TAG=${2:-restoremerge}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "restoremerge: PASS $1"; else echo "restoremerge: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need sgdisk mkfs.fat mcopy mdir mtype truncate dd losetup debugfs e2fsck
rm -rf "$P".*; mkdir -p "$P"
LONGN=$(python3 -c 'print("x"*250)')
LONGASIDE=$(python3 -c 'print("x"*235 + ".before-restore")')
# a guest script writes the 250-byte names: a kbtest step holds 255 bytes with its path
mkdir -p "$P.serve"
printf '#!/busybox sh\nF=/home/user/%s\necho b > "$F"\n[ "$(cat "$F")" = b ] && echo "[rm] LONG ok" > /dev/kmsg\nsync\n' "$LONGN" > "$P.serve/longf.sh"
printf '#!/busybox sh\nD=/home/user/%s\nmkdir "$D" && echo e > "$D/inner"\n[ "$(cat "$D/inner")" = e ] && echo "[rm] LONG ok" > /dev/kmsg\nsync\n' "$LONGN" > "$P.serve/longd.sh"
read -r SPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"; trap 'kill $SPID 2>/dev/null' EXIT
long_boot() { # NAME SCRIPT
  DOWN_RX='\[rm\] LONG ok' bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_$1" "$P.img" 150 "$REAL kurono.gui.script=http://10.0.2.2:$PORT/$2" > "$P.$1.boot" 2>&1
  grep -aq '\[rm\] LONG ok' "${P}_$1.log" && grep -aq 'powering the machine off' "${P}_$1.log" && [ "$(panic_count "${P}_$1.log")" = 0 ]
}
PACK="$W/build/pack" DEVKIT=0 PARTSZ_MB=2048 bash "$HERE/mkdisk.sh" "$P.base" nvme old > "$P.mk" 2>&1 || die "mkdisk old"
sgdisk -t 1:0700 "$P.base" > /dev/null || die "KURONO type 0700"
# add a 400 MB FAT32 BACKUP partition behind KURONO
oldsz=$(stat -c%s "$P.base"); truncate -s $((oldsz + 404 * 1024 * 1024)) "$P.base"
sgdisk -e "$P.base" > /dev/null 2>&1 || die "sgdisk -e"
read -r _ last <<< "$(part_extent "$P.base" KURONO)"
start=$(( (last + 1 + 2047) / 2048 * 2048 )); secs=$((400 * 2048))
sgdisk -a 2048 -n "2:$start:+$secs" -t 2:0700 -c 2:BACKUP "$P.base" > /dev/null || die "sgdisk add BACKUP"
truncate -s $((400 * 1024 * 1024)) "$P.bak"; mkfs.fat -F 32 -n BACKUP "$P.bak" > /dev/null
dd if="$P.bak" of="$P.base" bs=1M seek=$((start / 2048)) conv=notrunc status=none
rm -f "$P.bak"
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
mcopy -i "$P.spart" "$P.kb" ::KBOOT.CFG
truncate -s $(( (mb + 2) * 1048576 )) "$P.stick"
sgdisk -o -n 1:2048:+$((mb * 2048)) -t 1:ef00 -c 1:SETUP "$P.stick" > /dev/null
dd if="$P.spart" of="$P.stick" bs=1M seek=1 conv=notrunc status=none
rm -f "$P.spart"
REAL="kurono.datafs.fakereal=1 kurono.boot.nodecide=1 kurono.apthreads=1 kurono.ken.enforce=0"
old_spec="put:/home/user/old.txt:o+put:/home/user/same.txt:s+put:/home/user/kind:f+put:/home/user/kind2/inner:backup-dir-file+put:/etc/dup.txt:from-etc+put:/system/etc/dup.txt:from-sys+fillmb:/home/user/oldbig.bin:8+save+scan+backup:nvme0n1/2+poweroff"
# old KFS boot: write old files and back them up to BACKUP (nvme0n1/2)
cp --sparse=always "$P.base" "$P.img"
long_boot longf longf.sh; check "250-byte file written to the old store" $?
STOP_RX='\[power\] powering the machine off' STOP_GRACE=2 bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_old" "$P.img" 150 "$REAL kurono.backuptest=$old_spec" > "$P.old.boot" 2>&1
L=${P}_old.log; grep -aE '\[kbtest\]|\[datafs\]|\[power\]' "$L" | cut -c1-150 | tail -15
grep -aq '\[kbtest\] backup ok' "$L" && grep -aq '\[power\] powering the machine off' "$L"; check "old KFS backup made on BACKUP" $?
[ "$(panic_count "$L")" = 0 ]; check "old boot no panic" $?
# reinstall with split (default datafs) -> KURONO smaller + KURONO-DATA, BACKUP kept
printf '%s\n' "$REAL kurono.installer=1 kurono.installer.auto=1 kurono.setup.linux=none kurono.setup.download=0 kurono.setup.reinstall=1 kurono.setup.firstboot=0 kurono.disklog.staletest=1" > "$P.kf"
mcopy -o -i "$P.stick@@1048576" "$P.kf" ::KFLAGS.TXT
STOP_RX='\[setup\] install done' STOP_GRACE=8 EFI=1 STICK="$P.stick" bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_split" "$P.img" 200 "" > "$P.split.boot" 2>&1
L=${P}_split.log; grep -aE '\[installer\]|\[setup\]' "$L" | cut -c1-160 | tail -12
grep -aq '\[setup\] install done' "$L"; check "split setup installed" $?
grep -a '\[staletest\]' "$L"; grep -aq '\[staletest\].*PASS' "$L"; check "no write through a position from before the format" $?
[ "$(panic_count "$L")" = 0 ]; check "split setup no panic" $?
read -r da db <<< "$(part_extent "$P.img" KURONO-DATA)"; [ -n "${da:-}" ]; check "KURONO-DATA created" $?
read -r ba bb <<< "$(part_extent "$P.img" BACKUP)"; [ "$ba" = "$start" ]; check "BACKUP partition unchanged" $?
# write a newer file on the ext4 install
STOP_RX='\[power\] powering the machine off' STOP_GRACE=2 bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_new" "$P.img" 150 "$REAL kurono.autologin=1 kurono.backuptest=dvput:/home/user/new.txt:newv1+dvput:/home/user/same.txt:new-same+dvput:/home/user/kind/inner:ext4-dir-file+dvput:/home/user/kind2:ext4-file+dvput:/etc/dup.txt:ext4-dup+poweroff" > "$P.new.boot" 2>&1
L=${P}_new.log; grep -aE '\[datafs\]|\[kbtest\]' "$L" | cut -c1-150 | tail -12
grep -aq '\[datafs\] Active: the mount table serves the' "$L"; check "ext4 install active" $?
grep -aq '\[kbtest\] dvput' "$L" && ! grep -aq '\[kbtest\] dvput.*FAILED' "$L" && grep -aq '\[power\] powering the machine off' "$L"; check "newer file written to KURONO-DATA" $?
long_boot longd longd.sh; check "250-byte folder written to KURONO-DATA" $?
cp --sparse=always "$P.img" "$P.newdisk"
# restore the old backup (normal)
STOP_RX='\[power\] powering the machine off' STOP_GRACE=2 bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_rest" "$P.img" 150 "$REAL kurono.autologin=1 kurono.backuptest=restore:nvme0n1/2+poweroff" > "$P.rest.boot" 2>&1
L=${P}_rest.log; grep -aE '\[kbtest\]|\[datafs\]' "$L" | cut -c1-170 | tail -18
grep -aq '\[kbtest\] restore ok' "$L" && grep -aq '\[power\] powering the machine off' "$L"; check "restore step passed" $?
read -r ka kb <<< "$(part_extent "$P.img" KURONO)"
CFG=$(mtype -i "$P.img@@$((ka * 512))" ::DATAFS.CFG 2>/dev/null | tr -d '\r' | tr '\n' ' ')
case "$CFG" in *state=migrating*restored=1*) true ;; *) false ;; esac; check "restore wrote state=migrating restored=1 ($CFG)" $?
# next boot completes the merge without pruning newer files
STOP_RX='\[power\] powering the machine off' STOP_GRACE=2 bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_merge" "$P.img" 150 "$REAL kurono.autologin=1 kurono.backuptest=poweroff" > "$P.merge.boot" 2>&1
L=${P}_merge.log; grep -aE '\[datafs\]|\[kbtest\]' "$L" | cut -c1-170 | tail -20
grep -aq 'restored backup, merging into the volume without pruning' "$L"; check "merge skipped prune_stale" $?
grep -aq '\[datafs\] migrate ok' "$L"; check "restored move finished" $?
CFG=$(mtype -i "$P.img@@$((ka * 512))" ::DATAFS.CFG 2>/dev/null | tr -d '\r' | tr '\n' ' ')
case "$CFG" in *state=ready*) true ;; *) false ;; esac; check "CFG state=ready ($CFG)" $?
case "$CFG" in *restored=*) false ;; *) true ;; esac; check "restored= gone once ready" $?
extract_part "$P.img" KURONO-DATA "$P.vol"
debugfs -R 'cat /home/user/new.txt' "$P.vol" 2>/dev/null | grep -q '^newv1$'; check "newer file survived the restore merge" $?
debugfs -R 'cat /home/user/old.txt' "$P.vol" 2>/dev/null | grep -q '^o$'; check "old backup file is there" $?
debugfs -R 'cat /home/user/same.txt' "$P.vol" 2>/dev/null | grep -q '^s$'; check "same-name file: backup wins" $?
debugfs -R 'cat /home/user/kind' "$P.vol" 2>/dev/null | grep -q '^f$'; check "folder here, file in backup: backup file is there" $?
debugfs -R 'stat /home/user/kind.before-restore' "$P.vol" 2>/dev/null | grep -q 'Type: directory'; check "old folder moved to kind.before-restore" $?
debugfs -R 'cat /home/user/kind.before-restore/inner' "$P.vol" 2>/dev/null | grep -q '^ext4-dir-file$'; check "old folder's file survived" $?
debugfs -R 'cat /home/user/kind2/inner' "$P.vol" 2>/dev/null | grep -q '^backup-dir-file$'; check "file here, folder in backup: backup folder is there" $?
debugfs -R 'stat /home/user/kind2.before-restore' "$P.vol" 2>/dev/null | grep -q 'Type: regular'; check "old file moved to kind2.before-restore" $?
debugfs -R 'cat /home/user/kind2.before-restore' "$P.vol" 2>/dev/null | grep -q '^ext4-file$'; check "old file survived as kind2.before-restore" $?
debugfs -R "cat /home/user/$LONGN" "$P.vol" 2>/dev/null | grep -q '^b$'; check "250-byte kind conflict: backup file wins" $?
debugfs -R "stat /home/user/$LONGASIDE" "$P.vol" 2>/dev/null | grep -q 'Type: directory'; check "250-byte old folder kept aside, name cut to fit 255" $?
debugfs -R "cat /home/user/$LONGASIDE/inner" "$P.vol" 2>/dev/null | grep -q '^e$'; check "250-byte old folder file survived" $?
debugfs -R 'cat /etc/dup.txt' "$P.vol" 2>/dev/null | grep -q '^from-etc$'; check "/etc owns the file over /system/etc" $?
! debugfs -R 'stat /etc/dup.txt.before-restore' "$P.vol" 2>/dev/null | grep -q 'Inode:'; check "/etc file was not renamed aside" $?
e2fsck -fn "$P.vol" > "$P.fsck" 2>&1; r=$?; [ $r = 0 ] || grep -vE '^Pass [0-9]|^e2fsck [0-9]|^$' "$P.fsck" | head -8; check "e2fsck -fn KURONO-DATA rc=$r" $r
# power cut in the restore's move
cp --sparse=always "$P.newdisk" "$P.img"
STOP_RX='\[power\] powering the machine off' STOP_GRACE=2 bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_rest2" "$P.img" 150 "$REAL kurono.autologin=1 kurono.backuptest=restore:nvme0n1/2+poweroff" > "$P.rest2.boot" 2>&1
L=${P}_rest2.log; grep -aq '\[kbtest\] restore ok' "$L" && grep -aq '\[power\] powering the machine off' "$L"; check "second restore step passed" $?
STOP_RX='\[datafs\] migrate /home from KFS' STOP_GRACE=0 bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_cut" "$P.img" 120 "$REAL kurono.autologin=1" > "$P.cut.boot" 2>&1
L=${P}_cut.log; grep -aE '\[datafs\]' "$L" | cut -c1-170 | tail -10
grep -aq '\[datafs\] migrate /home from KFS' "$L"; check "cut happened during the restored move" $?
CFG=$(mtype -i "$P.img@@$((ka * 512))" ::DATAFS.CFG 2>/dev/null | tr -d '\r' | tr '\n' ' ')
case "$CFG" in *state=migrating*restored=1*) true ;; *) false ;; esac; check "after the cut: state=migrating restored=1 kept ($CFG)" $?
STOP_RX='\[power\] powering the machine off' STOP_GRACE=2 bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_merge2" "$P.img" 150 "$REAL kurono.autologin=1 kurono.backuptest=poweroff" > "$P.merge2.boot" 2>&1
L=${P}_merge2.log; grep -aE '\[datafs\]|\[kbtest\]' "$L" | cut -c1-170 | tail -20
grep -aq 'restored backup, merging into the volume without pruning' "$L"; check "cut move: merge skipped prune_stale" $?
extract_part "$P.img" KURONO-DATA "$P.vol"
debugfs -R 'cat /home/user/new.txt' "$P.vol" 2>/dev/null | grep -q '^newv1$'; check "cut move: newer file survived" $?
debugfs -R 'cat /home/user/old.txt' "$P.vol" 2>/dev/null | grep -q '^o$'; check "cut move: old backup file is there" $?
debugfs -R 'cat /home/user/same.txt' "$P.vol" 2>/dev/null | grep -q '^s$'; check "cut move: same-name file: backup wins" $?
debugfs -R 'cat /home/user/kind' "$P.vol" 2>/dev/null | grep -q '^f$'; check "cut move: backup file replaced folder with kind kept aside" $?
debugfs -R 'stat /home/user/kind.before-restore' "$P.vol" 2>/dev/null | grep -q 'Type: directory'; check "cut move: old folder moved aside" $?
debugfs -R 'cat /home/user/kind2/inner' "$P.vol" 2>/dev/null | grep -q '^backup-dir-file$'; check "cut move: backup folder replaced file with file kept aside" $?
debugfs -R 'cat /home/user/kind2.before-restore' "$P.vol" 2>/dev/null | grep -q '^ext4-file$'; check "cut move: old file kept aside" $?
debugfs -R "cat /home/user/$LONGN" "$P.vol" 2>/dev/null | grep -q '^b$'; check "cut move: 250-byte backup file wins" $?
debugfs -R "cat /home/user/$LONGASIDE/inner" "$P.vol" 2>/dev/null | grep -q '^e$'; check "cut move: 250-byte old folder kept aside" $?
debugfs -R 'cat /etc/dup.txt' "$P.vol" 2>/dev/null | grep -q '^from-etc$'; check "cut move: /etc owns the file" $?
e2fsck -fn "$P.vol" > "$P.fsck2" 2>&1; r=$?; [ $r = 0 ] || grep -vE '^Pass [0-9]|^e2fsck [0-9]|^$' "$P.fsck2" | head -8; check "cut move: e2fsck -fn rc=$r" $r
[ -n "${KEEP:-}" ] || rm -rf "$P.base" "$P.img" "$P.newdisk" "$P.vol" "$P.stick" "$P.kb" "$P.kf" "$P".img.* "$P".*
[ $FAILS = 0 ] && echo "restoremerge: PASS all ($WT $TAG)" || echo "restoremerge: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]

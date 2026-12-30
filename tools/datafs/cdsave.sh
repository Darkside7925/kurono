#!/bin/bash
# cdsave.sh WT [TAG] - R2: a boot with no disk (live cd) has no unreadable-storage notice, and the
# qemu raw store without a partition (lba 0) still saves and restores.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: cdsave.sh WT [TAG]}; TAG=${2:-cdsave}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "cdsave: PASS $1"; else echo "cdsave: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need qemu-system-x86_64 grub-mkrescue truncate
rm -rf "$P".*; mkdir -p "$P.serve"
cat > "$P.serve/write.sh" <<'EOS'
#!/busybox sh
echo rawvalue > /home/user/rawcheck
sync
echo "[r2] WROTE" > /dev/kmsg
EOS
cat > "$P.serve/read.sh" <<'EOS'
#!/busybox sh
echo "[r2] RAW=$(cat /home/user/rawcheck)" > /dev/kmsg
EOS
read -r SPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"; trap 'kill $SPID 2>/dev/null' EXIT
F="kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT"
DOWN_RX='\[r2\] WROTE' NODISK=1 bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_cd" /nonexistent 120 \
  "$F/write.sh" > "$P.cd.boot" 2>&1
L="$R/${WT}_${TAG}_cd.log"
grep -aq '\[r2\] WROTE' "$L" && grep -aq '\[gui-autorun\] auto-logged in' "$L"; check "cd boot reaches the desktop" $?
! grep -aq '\[datafs\] the KURONO root cannot be read' "$L"; check "cd boot: no unreadable-root log line" $?
! grep -aq 'on screen: nothing is saved in this session' "$L"; check "cd boot: no storage notice" $?
truncate -s 256M "$P.raw.img"
DOWN_RX='\[r2\] WROTE' bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_raw1" "$P.raw.img" 150 \
  "$F/write.sh" > "$P.raw1.boot" 2>&1
L1="$R/${WT}_${TAG}_raw1.log"
grep -aq '\[r2\] WROTE' "$L1" && [ "$(panic_count "$L1")" = 0 ]; check "raw store boot 1 wrote a file" $?
grep -aq 'raw disk store from lba 0 (qemu test disk, no partition table)' "$L1"; check "raw store was chosen" $?
! grep -aq '\[datafs\] the KURONO root cannot be read' "$L1"; check "raw store boot: no unreadable-root log line" $?
! grep -aq 'on screen: nothing is saved in this session' "$L1"; check "raw store boot: saves not blocked" $?
DOWN_RX='\[r2\] RAW=' bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_raw2" "$P.raw.img" 150 \
  "$F/read.sh" > "$P.raw2.boot" 2>&1
L2="$R/${WT}_${TAG}_raw2.log"
grep -aq '\[r2\] RAW=rawvalue' "$L2" && [ "$(panic_count "$L2")" = 0 ]; check "raw store boot 2 restored the file" $?
! grep -aq '\[datafs\] the KURONO root cannot be read' "$L2"; check "raw store boot 2: no unreadable-root log line" $?
[ -n "${KEEP:-}" ] || rm -rf "$P.raw.img" "$P".img.* "$P".*
[ $FAILS = 0 ] && echo "cdsave: PASS all ($WT $TAG)" || echo "cdsave: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]

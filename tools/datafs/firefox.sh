#!/bin/bash
# firefox.sh WT [TAG]
#
# Firefox from /apps on the data volume with its profile in /home:
#   disk   fresh datafs disk (mkdisk.sh datafs, DEVKIT=0, 1 GiB KURONO FAT32)
#          with the Firefox tar placed on the KURONO root (FIREFOX_TAR, default
#          runs/datafs-FIREFOX.TAR); if the tar is missing the kernel downloads
#          it from the origin on boot 1.
#   boot 1 kurono.gui.run=firefox+http://10.0.2.2:PORT/page1.html: the kernel
#          installs Firefox into /apps on the data volume, Firefox opens the
#          local page (orange), the page sets a localStorage value + cookie and
#          reports back to the host server, kurono.ffpref sets a pref written
#          into /apps/firefox/firefox.cfg, then a clean power-off. Snapshot
#          after KWPAINT (SNAP_DELAY=12 s) checked for the page colour.
#   host   e2fsck -fn KURONO-DATA rc 0; debugfs: /apps/firefox/firefox +
#          firefox.cfg with the pref, profile prefs.js, places.sqlite with the
#          page URL.
#   boot 2 same page path page2.html, no ffpref: page reports the stored
#          localStorage value/cookie back to the host (profile survived), the
#          install must not be re-downloaded, snapshot painted, clean power-off,
#          e2fsck -fn rc 0.
#
# Env: FIREFOX_TAR=path, OFFDELAY=45000 ms, SNAP_DELAY=10, SECS=140,
#      EXTRA_FLAGS="...". Images/logs in $HOME/kw/runs.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"

WT=${1:?usage: firefox.sh WT [TAG]}
TAG=${2:-firefox}
W=$(wt_dir "$WT")
KERNEL=$W/build/kurono_base.elf
[ -f "$KERNEL" ] || die "kernel not found: $KERNEL (build $WT first)"
PACK="$W/build/pack"
[ -d "$PACK" ] || die "pack dir not found: $PACK"
FF_TAR=${FIREFOX_TAR:-$R/datafs-FIREFOX.TAR}
OFFDELAY=${OFFDELAY:-45000}
SNAP_DELAY=${SNAP_DELAY:-10}
SECS=${SECS:-140}
EXTRA_FLAGS=${EXTRA_FLAGS:-}
IMG=${DISK:-$R/datafs_${WT}_${TAG}.img}
need sgdisk mkfs.ext4 e2fsck dumpe2fs debugfs dd mcopy mtype sha256sum grep

places_has() {  # places_has IMG PATTERN -> 0 when places.sqlite or its WAL has it
    local img=$1 pat=$2 f tmp="$R/.ffp.$$.tmp"
    for f in places.sqlite places.sqlite-wal; do
        rm -f "$tmp"
        debugfs -R "dump /home/user/.mozilla/firefox/kurono.default/$f $tmp" "$img" >/dev/null 2>&1
        if [ -f "$tmp" ] && grep -aq "$pat" "$tmp"; then
            echo "  profile $f contains $pat ($(stat -c %s "$tmp") bytes)"
            rm -f "$tmp"
            return 0
        fi
    done
    rm -f "$tmp"
    return 1
}

FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "firefox: PASS $1"; else echo "firefox: FAIL $1"; FAILS=$((FAILS + 1)); fi; }

if [ -z "${DISK:-}" ]; then
    if [ -f "$FF_TAR" ]; then
        PACK="$PACK" DEVKIT=0 PARTSZ_MB=${PARTSZ_MB:-1024} DATA_MB=${DATA_MB:-1024} FIREFOX_TAR="$FF_TAR" \
            bash "$HERE/mkdisk.sh" "$IMG" nvme datafs > "$R/${WT}_${TAG}_mkdisk.log" 2>&1
    else
        echo "firefox: warning: no $FF_TAR, boot 1 will download Firefox from the origin"
        PACK="$PACK" DEVKIT=0 PARTSZ_MB=${PARTSZ_MB:-1024} DATA_MB=${DATA_MB:-1024} \
            bash "$HERE/mkdisk.sh" "$IMG" nvme datafs > "$R/${WT}_${TAG}_mkdisk.log" 2>&1
    fi
    if [ $? -ne 0 ] || ! grep -q 'mkdisk: PASS' "$R/${WT}_${TAG}_mkdisk.log"; then
        tail -8 "$R/${WT}_${TAG}_mkdisk.log"
        die "mkdisk failed (see $R/${WT}_${TAG}_mkdisk.log)"
    fi
fi

SERVE=$R/${WT}_${TAG}.serve
rm -rf "$SERVE"; mkdir -p "$SERVE"
cp "$HERE/workloads/firefox_page1.html" "$SERVE/page1.html"
cp "$HERE/workloads/firefox_page2.html" "$SERVE/page2.html"
REQLOG=$R/${WT}_${TAG}_req.log
SRVPID=""
trap '[ -n "$SRVPID" ] && kill "$SRVPID" 2>/dev/null; true' EXIT
read -r SRVPID PORT <<< "$(serve_start "$SERVE" "$R/.srv.$$.port" "$REQLOG")"
echo "firefox: served $SERVE on 10.0.2.2:$PORT"

B1PNG=$R/${WT}_${TAG}_b1.png
B2PNG=$R/${WT}_${TAG}_b2.png
FLAGS1="kurono.ken.enforce=0 kurono.gui.run=firefox+http://10.0.2.2:$PORT/page1.html kurono.ffpref=datafs.rig.pref:persist-1 kurono.power.test=shutdown kurono.power.test.delay=$OFFDELAY $EXTRA_FLAGS"
echo "== boot 1 (firefox page1) =="
SNAP_AT_RX='\[KWPAINT\]' SNAP_OUT="$B1PNG" SNAP_DELAY="$SNAP_DELAY" \
    bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_b1" "$IMG" "$SECS" "$FLAGS1" > "$R/${WT}_${TAG}_b1.boot" 2>&1
cat "$R/${WT}_${TAG}_b1.boot"
L1=$R/${WT}_${TAG}_b1.log
grep -aE '\[fftl\]|\[KWPAINT\]|\[kpkg\] firefox|\[datafs\]|\[power\]' "$L1" | grep -av 'bg t=' | cut -c1-170 | tail -25

grep -aq '\[KWPAINT\]' "$L1"; check "boot1 firefox painted (KWPAINT)" $?
grep -aq 'GET /page1.html' "$REQLOG"; check "boot1 fetched page1.html" $?
grep -aq 'GET /beat?boot=1' "$REQLOG"; check "boot1 page script ran (beat)" $?
grep -aq '\[power\] powering the machine off' "$L1"; check "boot1 clean shutdown" $?
P=$(panic_count "$L1"); [ "$P" -eq 0 ]; check "boot1 no panics ($P)" $?
if [ -f "$B1PNG" ]; then python3 "$HERE/imgcheck.py" "$B1PNG" 255 120 20 0.10 > "$R/${WT}_${TAG}_b1.imgchk" 2>&1; cat "$R/${WT}_${TAG}_b1.imgchk"; check "boot1 screenshot shows the page" $?; else echo "firefox: no boot1 screenshot"; check "boot1 screenshot shows the page" 1; fi

extract_part "$IMG" KURONO-DATA "$R/.ffdata.$$.img" || die "cannot extract KURONO-DATA"
e2fsck -fn "$R/.ffdata.$$.img" > "$R/.ffdata.$$.fsck" 2>&1
FRC=$?
[ $FRC -ne 0 ] && { grep -vE '^Pass [0-9]|^e2fsck [0-9]|^$' "$R/.ffdata.$$.fsck" | head -8 | sed 's/^/  /'; }
[ $FRC -eq 0 ]; check "boot1 e2fsck -fn KURONO-DATA rc=0" $?
debugfs -R "stat /apps/firefox/firefox" "$R/.ffdata.$$.img" 2>/dev/null | grep -q 'Type: regular'
check "boot1 Firefox installed on KURONO-DATA (/apps/firefox/firefox)" $?
debugfs -R "cat /apps/firefox/firefox.cfg" "$R/.ffdata.$$.img" 2>/dev/null | grep -q 'datafs.rig.pref'
check "boot1 pref written to /apps/firefox/firefox.cfg on the volume" $?
debugfs -R "stat /home/user/.mozilla/firefox/kurono.default/prefs.js" "$R/.ffdata.$$.img" 2>/dev/null | grep -q 'Type: regular'
check "boot1 profile prefs.js on the volume" $?
if places_has "$R/.ffdata.$$.img" page1.html; then
    check "boot1 places.sqlite on the volume has page1 URL" 0
else
    echo "  profile files: $(debugfs -R 'ls -l /home/user/.mozilla/firefox/kurono.default' "$R/.ffdata.$$.img" 2>/dev/null | grep -o 'places[^ ]*' | tr '\n' ' ')"
    check "boot1 places.sqlite on the volume has page1 URL" 1
fi
# boot 2's kurono.power.test=shutdown would skip the action because boot 1's
# marker (/home/user/.power_test_done) is on the data volume, and boot 2 runs
# gui.run (not gui.script). Remove it from the extracted volume with debugfs
# and write the partition back before boot 2 (no e2fsck -fy: only debugfs for
# markers; e2fsck -fn must stay rc 0).
debugfs -w -R "rm /home/user/.power_test_done" "$R/.ffdata.$$.img" >/dev/null 2>&1 || true
e2fsck -fn "$R/.ffdata.$$.img" > "$R/.ffdata.$$.fsck2" 2>&1
PATCH_OK=$?
if [ $PATCH_OK -eq 0 ]; then
    read -r DF DL <<< "$(part_extent "$IMG" KURONO-DATA)"
    dd if="$R/.ffdata.$$.img" of="$IMG" bs=512 seek="$DF" conv=notrunc status=none
fi
check "boot1 power-test marker removed cleanly for boot2" $PATCH_OK
rm -f "$R/.ffdata.$$.img" "$R/.ffdata.$$.fsck" "$R/.ffdata.$$.fsck2" "$R/.ffplaces.$$"

echo "== boot 2 (firefox page2, profile survived, no reinstall) =="
FLAGS2="kurono.ken.enforce=0 kurono.gui.run=firefox+http://10.0.2.2:$PORT/page2.html kurono.power.test=shutdown kurono.power.test.delay=$OFFDELAY $EXTRA_FLAGS"
SNAP_AT_RX='\[KWPAINT\]' SNAP_OUT="$B2PNG" SNAP_DELAY="$SNAP_DELAY" \
    bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_b2" "$IMG" "$SECS" "$FLAGS2" > "$R/${WT}_${TAG}_b2.boot" 2>&1
cat "$R/${WT}_${TAG}_b2.boot"
L2=$R/${WT}_${TAG}_b2.log
grep -aE '\[fftl\]|\[KWPAINT\]|\[kpkg\] firefox|\[datafs\]|\[power\]' "$L2" | grep -av 'bg t=' | cut -c1-170 | tail -25

grep -aq '\[KWPAINT\]' "$L2"; check "boot2 firefox painted (KWPAINT)" $?
grep -aq 'GET /page2.html' "$REQLOG"; check "boot2 fetched page2.html" $?
grep -aq 'GET /beat?boot=2' "$REQLOG"; check "boot2 page script ran (beat)" $?
if grep -aq 'beat?boot=2.*persisted-value-1' "$REQLOG" || grep -aq 'beat?boot=2.*persisted-cookie-1' "$REQLOG"; then
    echo "firefox: $(grep -a 'beat?boot=2' "$REQLOG" | tail -1 | cut -c1-160)"
    check "boot2 profile data (localStorage/cookie) survived" 0
else
    check "boot2 profile data (localStorage/cookie) survived" 1
fi
if grep -aq 'FIREFOX.TAR found\|FIREFOX.TAR read start\|connecting to origin\|entries extracted' "$L2"; then
    check "boot2 reused the saved /apps install (no reinstall/download)" 1
else
    check "boot2 reused the saved /apps install (no reinstall/download)" 0
fi
grep -aq '\[power\] powering the machine off' "$L2"; check "boot2 clean shutdown" $?
P=$(panic_count "$L2"); [ "$P" -eq 0 ]; check "boot2 no panics ($P)" $?
if [ -f "$B2PNG" ]; then python3 "$HERE/imgcheck.py" "$B2PNG" 255 120 20 0.10 > "$R/${WT}_${TAG}_b2.imgchk" 2>&1; cat "$R/${WT}_${TAG}_b2.imgchk"; check "boot2 screenshot shows the page" $?; else echo "firefox: no boot2 screenshot"; check "boot2 screenshot shows the page" 1; fi

extract_part "$IMG" KURONO-DATA "$R/.ffdata.$$.img" || die "cannot extract KURONO-DATA"
e2fsck -fn "$R/.ffdata.$$.img" > "$R/.ffdata.$$.fsck" 2>&1
FRC=$?
[ $FRC -ne 0 ] && { grep -vE '^Pass [0-9]|^e2fsck [0-9]|^$' "$R/.ffdata.$$.fsck" | head -8 | sed 's/^/  /'; }
[ $FRC -eq 0 ]; check "boot2 e2fsck -fn KURONO-DATA rc=0" $?
if places_has "$R/.ffdata.$$.img" page2.html; then
    check "boot2 places.sqlite on the volume has page2 URL" 0
else
    check "boot2 places.sqlite on the volume has page2 URL" 1
fi
rm -f "$R/.ffdata.$$.img" "$R/.ffdata.$$.fsck" "$R/.ffplaces.$$"

kill "$SRVPID" 2>/dev/null; SRVPID=""
[ -n "${KEEP:-}" ] || [ -n "${DISK:-}" ] || rm -f "$IMG" "$IMG".*
rm -rf "$SERVE"
if [ "$FAILS" -eq 0 ]; then
    echo "firefox: PASS all ($WT on $IMG)"
    exit 0
fi
echo "firefox: FAIL $FAILS check(s) ($WT on $IMG)"
exit 1

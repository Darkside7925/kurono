#!/bin/bash
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"

WT=${1:?usage: upgrade.sh WT [TAG]}
TAG=${2:-upgrade}
W=$(wt_dir "$WT")
KERNEL=$W/build/kurono_base.elf
[ -f "$KERNEL" ] || die "new kernel not found: $KERNEL (build $WT first)"
OLD_KERNEL=${OLD_KERNEL:-$R/datafs-old-b2f0ec5b.kernel.elf}
OLD_PACK=${OLD_PACK:-$R/datafs-old-pack}
[ -f "$OLD_KERNEL" ] || die "old kernel snapshot missing: $OLD_KERNEL"
[ -d "$OLD_PACK" ] || die "old pack snapshot missing: $OLD_PACK"
UPGRADE_DATA=${UPGRADE_DATA:-empty}
case "$UPGRADE_DATA" in empty|ext4|none) ;; *) die "UPGRADE_DATA must be empty, ext4 or none" ;; esac
UPGRADE_DATA_MB=${UPGRADE_DATA_MB:-512}
OFFDELAY=${OFFDELAY:-15000}
SECS=${SECS:-90}
EXTRA_FLAGS=${EXTRA_FLAGS:-}
need sgdisk mkfs.ext4 e2fsck dumpe2fs debugfs dd mcopy mtype mdir sha256sum

IMG=$R/datafs_${WT}_${TAG}.img
rm -f "$IMG" "$IMG".*
SERVE=$R/${WT}_${TAG}.serve
rm -rf "$SERVE"; mkdir -p "$SERVE"
cp "$HERE/workloads/upgrade_rig_write.sh" "$HERE/workloads/upgrade_rig_check.sh" \
   "$HERE/workloads/upgrade_rig_goback.sh" "$SERVE/"
SRVPID=""
trap '[ -n "$SRVPID" ] && kill "$SRVPID" 2>/dev/null; true' EXIT
read -r SRVPID PORT <<< "$(serve_start "$SERVE" "$R/.srv.$$.port")"

FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "upgrade: PASS $1"; else echo "upgrade: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
fat() { echo "$IMG@@1048576"; }
fatfile() { mtype -i "$(fat)" "::$1" 2>/dev/null; }

echo "== build old-layout disk =="
PACK="$OLD_PACK" DEVKIT=0 bash "$HERE/mkdisk.sh" "$IMG" nvme old > "$R/${WT}_${TAG}_mkdisk.log" 2>&1
if [ $? -ne 0 ] || ! grep -q 'mkdisk: PASS' "$R/${WT}_${TAG}_mkdisk.log"; then
    tail -8 "$R/${WT}_${TAG}_mkdisk.log"
    die "mkdisk old failed"
fi
echo "upgrade: PASS old-layout disk built (KURONO FAT32 + KURONO.KFS)"

echo "== old boot (populate KURONO.KFS) =="
FLAGS_OLD="kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/upgrade_rig_write.sh kurono.power.test=shutdown kurono.power.test.delay=$OFFDELAY $EXTRA_FLAGS"
KERNEL="$OLD_KERNEL" bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_old" "$IMG" "$SECS" "$FLAGS_OLD" > "$R/${WT}_${TAG}_old.boot" 2>&1
cat "$R/${WT}_${TAG}_old.boot"
L=$R/${WT}_${TAG}_old.log
grep -aE '\[datafs-rig\]|\[power\]|\[persist\]' "$L" | grep -av 'bg t=' | cut -c1-170 | tail -12
grep -aq '\[datafs-rig\] WRITE PASS files=7' "$L"; check "old boot wrote 7 files" $?
grep -aq '\[power\] save ok' "$L"; check "old boot saved KURONO.KFS" $?
grep -aq '\[power\] powering the machine off' "$L"; check "old boot clean shutdown" $?
P=$(panic_count "$L"); [ "$P" -eq 0 ]; check "old boot no panics ($P)" $?

KFSMAGIC=$(fatfile KURONO.KFS | head -c 4 | od -An -tx1 | tr -d ' \n')
[ "$KFSMAGIC" = "3253464b" ]; check "KURONO.KFS has KFS2 magic ($KFSMAGIC)" $?
OLD_KFS_HASH=$(fatfile KURONO.KFS | sha256sum | awk '{print $1}')
echo "upgrade: old KURONO.KFS sha256=$OLD_KFS_HASH"

echo "== add KURONO-DATA partition ($UPGRADE_DATA) =="
KEND=$(sgdisk -i 1 "$IMG" | awk '/Last sector/ { print $3 }')
START=$((KEND + 1))
START=$(( (START + 2047) / 2048 * 2048 ))
DATA_SECT=$((UPGRADE_DATA_MB * 2048))
if [ "$UPGRADE_DATA" != none ]; then
    NEWTOTAL=$((START + DATA_SECT + 2048))
    truncate -s $((NEWTOTAL * 512)) "$IMG" || die "grow disk"
    sgdisk -e "$IMG" >/dev/null 2>&1 || die "sgdisk -e failed"
    IDX=$(sgdisk -p "$IMG" | awk '$1 ~ /^[0-9]+$/ { n=$1 } END { print n + 1 }')
    [ -n "$IDX" ] || IDX=2
    sgdisk -n "$IDX:$START:+$DATA_SECT" -t "$IDX:8300" -c "$IDX:KURONO-DATA" "$IMG" >/dev/null \
        || die "sgdisk add KURONO-DATA failed"
    if [ "$UPGRADE_DATA" = ext4 ]; then
        if [ "${UPGRADE_MKFS:-driver}" = host ]; then
            # exactly the doc procedure: plain mkfs.ext4 -L KURONO-DATA, no -O
            truncate -s $((UPGRADE_DATA_MB * 1048576)) "$R/.upgradedata.$$.img" || die "truncate KURONO-DATA"
            mkfs.ext4 -q -F -L KURONO-DATA "$R/.upgradedata.$$.img" || die "plain mkfs.ext4 KURONO-DATA failed"
            echo "upgrade: plain host mkfs.ext4 -L KURONO-DATA: $(dumpe2fs -h "$R/.upgradedata.$$.img" 2>/dev/null | awk -F: '/Filesystem features|Block size|Inode size/{print $1"="$2}' | xargs)"
        else
            mkfs_data_volume "$R/.upgradedata.$$.img" "$UPGRADE_DATA_MB" \
                || die "mkfs.ext4 empty KURONO-DATA failed"
        fi
        e2fsck -fn "$R/.upgradedata.$$.img" >/dev/null 2>&1 || die "empty KURONO-DATA not clean"
        dd if="$R/.upgradedata.$$.img" of="$IMG" bs=512 seek="$START" conv=notrunc status=none \
            || die "dd KURONO-DATA failed"
        rm -f "$R/.upgradedata.$$.img"
    fi
    echo "upgrade: PASS added KURONO-DATA (lba $START, $UPGRADE_DATA_MB MiB, $UPGRADE_DATA)"
else
    # the kernel makes the partition itself: it needs a free gap to put it in
    truncate -s $(((START + DATA_SECT + 2048) * 512)) "$IMG" || die "grow disk"
    sgdisk -e "$IMG" >/dev/null 2>&1 || die "sgdisk -e failed"
fi

echo "== new boot 1 (migration) =="
EXTRA_DATA_FLAG="kurono.datafs=ext4"
[ "$UPGRADE_DATA" = empty ] && EXTRA_DATA_FLAG="$EXTRA_DATA_FLAG kurono.datafs.format=1"
[ "$UPGRADE_DATA" = none ] && EXTRA_DATA_FLAG="$EXTRA_DATA_FLAG kurono.datafs.mkpart=1"
FLAGS_NEW="kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/upgrade_rig_check.sh kurono.power.test=shutdown kurono.power.test.delay=$OFFDELAY $EXTRA_DATA_FLAG $EXTRA_FLAGS"
bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_mig" "$IMG" "$SECS" "$FLAGS_NEW" > "$R/${WT}_${TAG}_mig.boot" 2>&1
cat "$R/${WT}_${TAG}_mig.boot"
L=$R/${WT}_${TAG}_mig.log
grep -aE '\[datafs-rig\]|\[datafs\]|\[power\]|\[ext4\]|\[mkfs\]' "$L" | grep -av 'bg t=' | cut -c1-170 | tail -25
grep -aq '\[datafs-rig\] CHECK PASS files=7' "$L"; check "migration boot: guest verified all 7 files" $?
grep -aq '\[power\] powering the machine off' "$L"; check "migration boot clean shutdown" $?
P=$(panic_count "$L"); [ "$P" -eq 0 ]; check "migration boot no panics ($P)" $?

CFG=$(fatfile DATAFS.CFG | tr -d '\r')
echo "upgrade: DATAFS.CFG: $(echo "$CFG" | tr '\n' ' ')"
echo "$CFG" | grep -q '^state=ready$'; check "DATAFS.CFG state=ready" $?
DIDX=$(sgdisk -p "$IMG" | awk '$NF == "KURONO-DATA" { print $1; exit }')
[ -n "$DIDX" ] || DIDX=-1
DGUID=$(sgdisk -i "$DIDX" "$IMG" 2>/dev/null | awk -F': ' '/Partition unique GUID/ { print tolower($2) }' | tr -d ' ')
echo "$CFG" | grep -q "part=$DGUID"; check "DATAFS.CFG part=$DGUID matches KURONO-DATA" $?
OLDHASH_NOW=$(fatfile KURONO.OLD | sha256sum | awk '{print $1}')
[ -n "$OLDHASH_NOW" ] && [ "$OLDHASH_NOW" = "$OLD_KFS_HASH" ]; check "KURONO.OLD kept (sha256 matches pre-migration KFS)" $?
if fatfile KURONO.KFS | head -c 1 | grep -q .; then KFS_GONE=1; else KFS_GONE=0; fi
[ "$KFS_GONE" = 0 ]; check "KURONO.KFS renamed away" $?

extract_part "$IMG" KURONO-DATA "$R/.upgdata.$$.img" || die "cannot extract KURONO-DATA"
e2fsck -fn "$R/.upgdata.$$.img" > "$R/.upgdata.$$.fsck" 2>&1
FRC=$?
if [ $FRC -ne 0 ]; then grep -vE '^Pass [0-9]|^e2fsck [0-9]|^$' "$R/.upgdata.$$.fsck" | head -10 | sed 's/^/  /'; fi
[ $FRC -eq 0 ]; check "migration e2fsck -fn KURONO-DATA rc=0" $?
debugfs -R "cat /home/user/rig_home.txt" "$R/.upgdata.$$.img" 2>/dev/null | grep -q 'home line one' \
    && debugfs -R "cat /apps/rig_app.txt" "$R/.upgdata.$$.img" 2>/dev/null | grep -q 'apps payload' \
    && debugfs -R "cat /opt/rig_opt.txt" "$R/.upgdata.$$.img" 2>/dev/null | grep -q 'opt payload'
check "files present on KURONO-DATA with debugfs" $?
rm -f "$R/.upgdata.$$.img" "$R/.upgdata.$$.fsck"

echo "== new boot 2 (from ext4) =="
FLAGS_NEW2="kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/upgrade_rig_check.sh kurono.power.test=shutdown kurono.power.test.delay=$OFFDELAY $EXTRA_FLAGS"
bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_b2" "$IMG" "$SECS" "$FLAGS_NEW2" > "$R/${WT}_${TAG}_b2.boot" 2>&1
cat "$R/${WT}_${TAG}_b2.boot"
L=$R/${WT}_${TAG}_b2.log
grep -aE '\[datafs-rig\]|\[datafs\]|\[power\]|\[ext4\]' "$L" | grep -av 'bg t=' | cut -c1-170 | tail -25
grep -aq '\[datafs-rig\] CHECK PASS files=7' "$L"; check "second boot: guest verified all 7 files from ext4" $?
grep -aq '\[power\] powering the machine off' "$L"; check "second boot clean shutdown" $?
P=$(panic_count "$L"); [ "$P" -eq 0 ]; check "second boot no panics ($P)" $?
CFG2=$(fatfile DATAFS.CFG | tr -d '\r')
echo "$CFG2" | grep -q '^state=ready$'; check "second boot DATAFS.CFG still state=ready" $?
OLDHASH2=$(fatfile KURONO.OLD | sha256sum | awk '{print $1}')
[ "$OLDHASH2" = "$OLD_KFS_HASH" ]; check "second boot KURONO.OLD untouched" $?
extract_part "$IMG" KURONO-DATA "$R/.upgdata.$$.img" || die "cannot extract KURONO-DATA"
e2fsck -fn "$R/.upgdata.$$.img" > "$R/.upgdata.$$.fsck" 2>&1
FRC=$?
[ $FRC -eq 0 ]; check "second boot e2fsck -fn KURONO-DATA rc=0" $?
rm -f "$R/.upgdata.$$.img" "$R/.upgdata.$$.fsck"

echo "== boot 3 (going back: DATAFS.CFG deleted and kurono.datafs=kfs) =="
read -r gf _ <<< "$(part_extent "$IMG" KURONO)"; mdel -i "$IMG@@$((gf * 512))" ::DATAFS.CFG || die "mdel DATAFS.CFG"   # the record wins over the flag
FLAGS3="kurono.datafs=kfs kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/upgrade_rig_goback.sh kurono.power.test=shutdown kurono.power.test.delay=$OFFDELAY $EXTRA_FLAGS"
bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_gb" "$IMG" "$SECS" "$FLAGS3" > "$R/${WT}_${TAG}_gb.boot" 2>&1
cat "$R/${WT}_${TAG}_gb.boot"
L=$R/${WT}_${TAG}_gb.log
grep -aE '\[datafs-rig\]|\[datafs\]|\[power\]|\[persist\]' "$L" | grep -av 'bg t=' | cut -c1-170 | tail -25
grep -aq '\[datafs\] going back: renamed KURONO.OLD back to KURONO.KFS' "$L"; check "going back: log says KURONO.OLD renamed back" $?
grep -aq '\[datafs-rig\] GOBACK PASS files=2' "$L"; check "going back: old KFS serves /home and /root" $?
grep -aq '\[power\] powering the machine off' "$L"; check "going back clean shutdown" $?
P=$(panic_count "$L"); [ "$P" -eq 0 ]; check "going back no panics ($P)" $?
KFSMAGIC3=$(fatfile KURONO.KFS | head -c 4 | od -An -tx1 | tr -d ' \n')
[ "$KFSMAGIC3" = "3253464b" ]; check "going back: KURONO.KFS restored with KFS2 magic ($KFSMAGIC3)" $?
if fatfile KURONO.OLD | head -c 1 | grep -q .; then OLD_GONE=1; else OLD_GONE=0; fi
[ "$OLD_GONE" = 0 ]; check "going back: KURONO.OLD no longer present" $?

kill "$SRVPID" 2>/dev/null; SRVPID=""
rm -rf "$SERVE"
[ -n "${KEEP:-}" ] || rm -f "$IMG"
if [ "$FAILS" -eq 0 ]; then
    echo "upgrade: PASS all ($WT, UPGRADE_DATA=$UPGRADE_DATA)"
    exit 0
fi
echo "upgrade: FAIL $FAILS check(s) ($WT, UPGRADE_DATA=$UPGRADE_DATA)"
exit 1

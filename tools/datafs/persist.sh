#!/bin/bash
# persist.sh WT [TAG]
#
# Persistence gate on the data volume:
#   disk   a fresh datafs disk (KURONO FAT32 + KURONO-DATA ext4 + DATAFS.CFG,
#          made by mkdisk.sh from WT's build/pack) unless DISK= is given
#   boot 1 boots WT's kernel (default datafs mode: DATAFS.CFG ready + QEMU disk),
#          runs workloads/persist_rig_write.sh from the host http server through
#          kurono.gui.script: ring-3 files under EVERY mounted prefix
#          (/home /root /opt /apps /etc /var /srv) plus kernel-written /etc files
#          (ui.conf, passwd, shadow, kurono.conf, hostname), then a clean
#          power-off (kurono.power.test=shutdown)
#   host   e2fsck -fn on KURONO-DATA rc 0; debugfs confirms EVERY ring-3 file
#          and the kernel-written /etc files are on the ext4 image with the
#          right content
#   boot 2 boots the same disk, runs workloads/persist_rig_check.sh (verifies
#          every ring-3 file byte for byte through the mounted tree, and that
#          UIConfig loads /etc/kurono/ui.conf with no rewrite), clean power-off,
#          e2fsck -fn rc 0, debugfs confirms the files again
#
# Env: BUS=nvme|sata (default nvme), OFFDELAY=15000 ms, SECS=60 watchdog per
#      boot, EXTRA_FLAGS="..." appended to both boots.
# Images/logs under $HOME/kw/runs. Prints "persist: PASS ..." lines.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"

WT=${1:?usage: persist.sh WT [TAG]}
TAG=${2:-persist}
W=$(wt_dir "$WT")
KERNEL=$W/build/kurono_base.elf
[ -f "$KERNEL" ] || die "kernel not found: $KERNEL (build $WT first)"
PACK="$W/build/pack"
[ -d "$PACK" ] || die "pack dir not found: $PACK"
BUS=${BUS:-nvme}
OFFDELAY=${OFFDELAY:-15000}
SECS=${SECS:-60}
EXTRA_FLAGS=${EXTRA_FLAGS:-}
IMG=${DISK:-$R/datafs_${WT}_${TAG}.img}

FAILS=0
check() {  # check NAME RC
    if [ "$2" -eq 0 ]; then echo "persist: PASS $1"; else echo "persist: FAIL $1"; FAILS=$((FAILS + 1)); fi
}

df_is_regular() { debugfs -R "stat $2" "$1" 2>/dev/null | grep -q 'Type: regular'; }

host_check_file() {  # host_check_file IMG PATH EXPECT_OR_size:N_OR_has:STR [LABEL]
    local img=$1 path=$2 what=$3 label=${4:-$3} ok=1
    if ! df_is_regular "$img" "$path"; then
        ok=0
    else
        case "$what" in
            size:*) [ "$(debugfs -R "cat $path" "$img" 2>/dev/null | wc -c | tr -d ' ')" = "${what#size:}" ] || ok=0 ;;
            has:*)  debugfs -R "cat $path" "$img" 2>/dev/null | grep -q "${what#has:}" || ok=0 ;;
            *)      [ "$(debugfs -R "cat $path" "$img" 2>/dev/null)" = "$what" ] || ok=0 ;;
        esac
    fi
    check "debugfs $path on KURONO-DATA ($label)" $((1 - ok))
}

host_checks() {  # host_checks IMG  -> every prefix file + kernel-written /etc files
    local img=$1
    host_check_file "$img" /home/user/rig_home.txt "home line one
home line two" content
    host_check_file "$img" /home/user/rigdir/sub/nested.txt "nested file 42" content
    host_check_file "$img" /home/user/rig_empty.txt size:0 size=0
    host_check_file "$img" /home/user/rigdir/multi.txt size:10400 size=10400
    host_check_file "$img" /root/rig_root.txt "root file" content
    host_check_file "$img" /opt/rig_opt.txt "opt payload" content
    host_check_file "$img" /apps/rig_app.txt "apps payload" content
    host_check_file "$img" /etc/rig_etc.conf "etc=persist
version=1
journal=1" content
    host_check_file "$img" /var/rig_var.txt "var payload" content
    host_check_file "$img" /srv/rig_srv.txt "srv payload" content
    # kernel-written /etc files (KVFS API -> the data volume's /etc)
    host_check_file "$img" /etc/kurono/ui.conf has:= "has ="
    host_check_file "$img" /etc/passwd has:user: "has user:"
    host_check_file "$img" /etc/shadow has:user: "has user:"
    host_check_file "$img" /etc/kurono.conf has:user. "has [user."
    host_check_file "$img" /etc/hostname has:kurono "has kurono"
}

if [ -z "${DISK:-}" ]; then
    PACK="$PACK" bash "$HERE/mkdisk.sh" "$IMG" "$BUS" datafs > "$R/${WT}_$TAG.mkdisk.log" 2>&1
    if [ $? -eq 0 ] && grep -q 'mkdisk: PASS' "$R/${WT}_$TAG.mkdisk.log"; then
        echo "persist: PASS mkdisk datafs ($IMG)"
    else
        tail -8 "$R/${WT}_$TAG.mkdisk.log"
        die "mkdisk failed; see $R/${WT}_$TAG.mkdisk.log"
    fi
fi

SERVE=$R/${WT}_$TAG.serve
rm -rf "$SERVE"; mkdir -p "$SERVE"
cp "$HERE/workloads/persist_rig_write.sh" "$HERE/workloads/persist_rig_check.sh" "$SERVE/"
SRVPID=""
trap '[ -n "$SRVPID" ] && kill "$SRVPID" 2>/dev/null; true' EXIT
read -r SRVPID PORT <<< "$(serve_start "$SERVE" "$R/.srv.$$.port")"
echo "persist: served $SERVE on 10.0.2.2:$PORT"

# kurono.ken.enforce=0: the workload writes /etc /apps /opt as the desktop
# user; without it KEN pops an admin approval modal nobody can click headless.
FLAGS="kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/persist_rig_write.sh kurono.power.test=shutdown kurono.power.test.delay=$OFFDELAY $EXTRA_FLAGS"
echo "== boot 1 (write) =="
bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_b1" "$IMG" "$SECS" "$FLAGS" > "$R/${WT}_${TAG}_b1.boot" 2>&1
cat "$R/${WT}_${TAG}_b1.boot"
L1=$R/${WT}_${TAG}_b1.log
grep -aE '\[datafs-rig\]|\[kmsg\].*datafs-rig' "$L1" | cut -c1-170 | tail -10
grep -aE '\[datafs\]|\[power\]|\[power-test\]|\[ext4' "$L1" | grep -av 'bg t=' | cut -c1-170 | tail -15

grep -aq '\[datafs-rig\] WRITE PASS files=10' "$L1"; check "boot1 write workload" $?
grep -aq '\[power\] powering the machine off' "$L1"; check "boot1 clean shutdown" $?
P=$(panic_count "$L1"); [ "$P" -eq 0 ]; check "boot1 no panics ($P)" $?
grep -aq '\[UIConfig\] wrote default config to /etc/kurono/ui.conf' "$L1"; check "boot1 kernel wrote /etc/kurono/ui.conf" $?
extract_part "$IMG" KURONO-DATA "$R/${WT}_${TAG}_b1.data" && fsck_image "$R/${WT}_${TAG}_b1.data" > "$R/${WT}_${TAG}_b1.fsck" 2>&1
cat "$R/${WT}_${TAG}_b1.fsck"
grep -q '^e2fsck -fn rc=0' "$R/${WT}_${TAG}_b1.fsck"; check "boot1 e2fsck -fn KURONO-DATA rc=0" $?
host_checks "$R/${WT}_${TAG}_b1.data"
[ -n "${KEEP:-}" ] && cp --sparse=always "$R/${WT}_${TAG}_b1.data" "$R/${WT}_${TAG}_after_write.img" 2>/dev/null
rm -f "$R/${WT}_${TAG}_b1.data"

FLAGS2="kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/persist_rig_check.sh kurono.power.test=shutdown kurono.power.test.delay=$OFFDELAY $EXTRA_FLAGS"
echo "== boot 2 (verify) =="
bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_b2" "$IMG" "$SECS" "$FLAGS2" > "$R/${WT}_${TAG}_b2.boot" 2>&1
cat "$R/${WT}_${TAG}_b2.boot"
L2=$R/${WT}_${TAG}_b2.log
grep -aE '\[datafs-rig\]|\[kmsg\].*datafs-rig' "$L2" | cut -c1-170 | tail -10
grep -aE '\[datafs\]|\[power\]|\[power-test\]|\[ext4' "$L2" | grep -av 'bg t=' | cut -c1-170 | tail -15

grep -aq '\[datafs-rig\] CHECK PASS files=10' "$L2"; check "boot2 verify workload" $?
grep -aq '\[power\] powering the machine off' "$L2"; check "boot2 clean shutdown" $?
P=$(panic_count "$L2"); [ "$P" -eq 0 ]; check "boot2 no panics ($P)" $?
if grep -aq '\[UIConfig\] loaded' "$L2" && ! grep -aq '\[UIConfig\] wrote default config' "$L2"; then
    check "boot2 read /etc/kurono/ui.conf from the volume (no rewrite)" 0
else
    check "boot2 read /etc/kurono/ui.conf from the volume (no rewrite)" 1
fi
extract_part "$IMG" KURONO-DATA "$R/${WT}_${TAG}_b2.data" && fsck_image "$R/${WT}_${TAG}_b2.data" > "$R/${WT}_${TAG}_b2.fsck" 2>&1
cat "$R/${WT}_${TAG}_b2.fsck"
grep -q '^e2fsck -fn rc=0' "$R/${WT}_${TAG}_b2.fsck"; check "boot2 e2fsck -fn KURONO-DATA rc=0" $?
host_checks "$R/${WT}_${TAG}_b2.data"
rm -f "$R/${WT}_${TAG}_b2.data"

kill "$SRVPID" 2>/dev/null; SRVPID=""
rm -rf "$SERVE"
[ -n "${KEEP:-}" ] || [ -n "${DISK:-}" ] || rm -f "$IMG" "$IMG".*
if [ "$FAILS" -eq 0 ]; then
    echo "persist: PASS all ($WT on $IMG)"
else
    echo "persist: FAIL $FAILS check(s) ($WT on $IMG)"
fi
exit $([ "$FAILS" -eq 0 ] && echo 0 || echo 1)

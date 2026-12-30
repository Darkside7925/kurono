#!/busybox sh
# upgrade_rig_check.sh - guest verification for upgrade.sh (new kernel, after
# migration and again on the second boot). Checks every upgrade fixture file.
B=busybox
klog() { echo "[datafs-rig] $*" > /dev/kmsg 2>/dev/null; echo "[datafs-rig] $*"; }
LINE=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef

# a previous boot's power.test marker on the data volume would make this
# boot's kurono.power.test=shutdown skip the action; clear it first.
$B rm -f /home/user/.power_test_done 2>/dev/null

# create and delete files (and one open-then-unlink file) to exercise the
# inode/free and orphan paths on the volume; e2fsck -fn after the clean
# shutdown must stay clean.
i=0
while [ $i -lt 8 ]; do
    $B printf 'del %d\n' "$i" > /home/user/rigdir/del_$i.txt 2>/dev/null
    i=$((i + 1))
done
i=0
while [ $i -lt 8 ]; do
    $B rm -f /home/user/rigdir/del_$i.txt 2>/dev/null
    i=$((i + 1))
done
if exec 3>/home/user/rigdir/orphan.txt; then
    $B rm -f /home/user/rigdir/orphan.txt 2>/dev/null
    printf 'orphan-data\n' >&3
    exec 3>&-
fi

n=0
bad=0
ck() {
    n=$((n + 1))
    [ -f "$1" ] || { klog "CHECK FAIL $1 missing"; bad=$((bad + 1)); return; }
    got=$(cat "$1" 2>/dev/null)
    if [ "$got" != "$2" ]; then
        klog "CHECK FAIL $1 content mismatch"
        bad=$((bad + 1))
    fi
}

ck /home/user/rig_home.txt "home line one
home line two"
ck /home/user/rigdir/sub/nested.txt "nested file 42"
ck /root/rig_root.txt "root file"
ck /apps/rig_app.txt "apps payload"
ck /opt/rig_opt.txt "opt payload"

n=$((n + 1))
if [ ! -f /home/user/rig_empty.txt ]; then
    klog "CHECK FAIL /home/user/rig_empty.txt missing"; bad=$((bad + 1))
elif [ "$($B wc -c < /home/user/rig_empty.txt 2>/dev/null)" != "0" ]; then
    klog "CHECK FAIL /home/user/rig_empty.txt not empty"; bad=$((bad + 1))
fi

n=$((n + 1))
if [ ! -f /home/user/rigdir/multi.txt ]; then
    klog "CHECK FAIL /home/user/rigdir/multi.txt missing"; bad=$((bad + 1))
else
    sz=$($B wc -c < /home/user/rigdir/multi.txt 2>/dev/null)
    first=$($B head -n 1 /home/user/rigdir/multi.txt 2>/dev/null)
    last=$($B tail -n 1 /home/user/rigdir/multi.txt 2>/dev/null)
    if [ "$sz" != "10400" ] || [ "$first" != "$LINE" ] || [ "$last" != "$LINE" ]; then
        klog "CHECK FAIL /home/user/rigdir/multi.txt size=$sz first/last mismatch"
        bad=$((bad + 1))
    fi
fi

if [ $bad -eq 0 ]; then
    klog "CHECK PASS files=$n"
else
    klog "CHECK FAIL files=$n bad=$bad"
fi

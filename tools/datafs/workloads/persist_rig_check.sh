#!/busybox sh
# persist_rig_check.sh - boot 2 workload of persist.sh: verifies the files boot 1
# wrote survived on the data volume, byte for byte. Logs PASS/FAIL to /dev/kmsg.
B=busybox
klog() { echo "[datafs-rig] $*" > /dev/kmsg 2>/dev/null; echo "[datafs-rig] $*"; }
LINE=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef

# a previous boot's power.test marker (in the data volume /home on datafs)
# would make this boot's kurono.power.test=shutdown skip the action; clear it
# before the power-test delay fires.
$B rm -f /home/user/.power_test_done 2>/dev/null

n=0
bad=0
ck() {  # ck PATH EXPECTED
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
ck /opt/rig_opt.txt "opt payload"
ck /apps/rig_app.txt "apps payload"
ck /etc/rig_etc.conf "etc=persist
version=1
journal=1"
ck /var/rig_var.txt "var payload"
ck /srv/rig_srv.txt "srv payload"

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
    klog "CHECK PASS files=10"
else
    klog "CHECK FAIL files=$n bad=$bad"
fi

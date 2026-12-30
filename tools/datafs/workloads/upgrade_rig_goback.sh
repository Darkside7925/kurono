#!/busybox sh
# upgrade_rig_goback.sh - boot 3 of upgrade.sh (kurono.datafs=kfs): the old KFS
# path restored KURONO.OLD -> KURONO.KFS and serves it. Only the two roots the
# old KFS loader restores eagerly (/home, /root) are checked; /apps is deferred
# and /opt is not restored by the old loader.
B=busybox
klog() { echo "[datafs-rig] $*" > /dev/kmsg 2>/dev/null; echo "[datafs-rig] $*"; }
$B rm -f /home/user/.power_test_done 2>/dev/null
n=0; bad=0
ck() {
    n=$((n + 1))
    [ -f "$1" ] || { klog "GOBACK FAIL $1 missing"; bad=$((bad + 1)); return; }
    [ "$(cat "$1" 2>/dev/null)" = "$2" ] || { klog "GOBACK FAIL $1 mismatch"; bad=$((bad + 1)); }
}
ck /home/user/rig_home.txt "home line one
home line two"
ck /root/rig_root.txt "root file"
if [ $bad -eq 0 ]; then
    klog "GOBACK PASS files=$n"
else
    klog "GOBACK FAIL files=$n bad=$bad"
fi

#!/busybox sh
# upgrade_rig_write.sh - boot 1 workload of upgrade.sh (OLD kernel, old KFS layout).
# Writes files the OLD kernel's SaveTree mirrors into KURONO.KFS: /home, /root,
# /apps and /opt (ring-3 /etc is translated to /system/etc by the Linux layer
# and is not in the old KFS save roots, so it is not part of the upgrade
# fixture; persist.sh tests /etc on the data volume).
B=busybox
LINE=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef
klog() { echo "[datafs-rig] $*" > /dev/kmsg 2>/dev/null; echo "[datafs-rig] $*"; }
fail() { klog "WRITE FAIL $*"; exit 1; }

$B mkdir -p /home/user/rigdir/sub /apps/rigapp /opt/rigapp /root/rigapp || fail "mkdir"

printf 'home line one\nhome line two\n' > /home/user/rig_home.txt || fail "rig_home.txt"
$B printf 'nested file 42\n' > /home/user/rigdir/sub/nested.txt || fail "nested.txt"
: > /home/user/rig_empty.txt || fail "rig_empty.txt"
$B printf 'root file\n' > /root/rig_root.txt || fail "rig_root.txt"
$B printf 'apps payload\n' > /apps/rig_app.txt || fail "rig_app.txt"
$B printf 'opt payload\n' > /opt/rig_opt.txt || fail "rig_opt.txt"

: > /home/user/rigdir/multi.txt || fail "multi.txt create"
i=0
while [ $i -lt 160 ]; do
    printf '%s\n' "$LINE" >> /home/user/rigdir/multi.txt || fail "multi.txt append $i"
    i=$((i + 1))
done
$B sync
klog "WRITE PASS files=7"

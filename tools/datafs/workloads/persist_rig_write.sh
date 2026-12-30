#!/busybox sh
# persist_rig_write.sh - boot 1 workload of persist.sh (served to kurono.gui.script).
# Creates files in /home /etc /root /apps and logs its verdict to /dev/kmsg (serial).
B=busybox
klog() { echo "[datafs-rig] $*" > /dev/kmsg 2>/dev/null; echo "[datafs-rig] $*"; }

LINE=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef
fail() { klog "WRITE FAIL $*"; exit 1; }

$B mkdir -p /home/user/rigdir/sub /apps/rigapp /opt/rigapp || fail "mkdir /home /apps /opt"

printf 'home line one\nhome line two\n' > /home/user/rig_home.txt || fail "rig_home.txt"
$B printf 'nested file 42\n' > /home/user/rigdir/sub/nested.txt || fail "nested.txt"
: > /home/user/rig_empty.txt || fail "rig_empty.txt"
# ring-3 writes under EVERY mounted prefix (/etc /home /root /opt /apps /var
# /srv); the mount layer routes /etc to the data volume's /etc (union /etc),
# and the kernel's own /etc files are checked on the host with debugfs.
$B printf 'root file\n' > /root/rig_root.txt || fail "rig_root.txt"
$B printf 'opt payload\n' > /opt/rig_opt.txt || fail "rig_opt.txt"
$B printf 'apps payload\n' > /apps/rig_app.txt || fail "rig_app.txt"
$B printf 'etc=persist\nversion=1\njournal=1\n' > /etc/rig_etc.conf || fail "rig_etc.conf"
$B printf 'var payload\n' > /var/rig_var.txt || fail "rig_var.txt"
$B printf 'srv payload\n' > /srv/rig_srv.txt || fail "rig_srv.txt"

# 160 lines x 65 bytes = 10400 bytes (multi-block, more than one extent)
: > /home/user/rigdir/multi.txt || fail "multi.txt create"
i=0
while [ $i -lt 160 ]; do
    printf '%s\n' "$LINE" >> /home/user/rigdir/multi.txt || fail "multi.txt append $i"
    i=$((i + 1))
done
$B sync
klog "WRITE PASS files=10"

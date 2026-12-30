#!/busybox sh
# realdisk_e.sh - guest workload for realdisk.sh case (e)
B=busybox
klog() { echo "[realdisk] $*" > /dev/kmsg 2>/dev/null; }
$B mkdir -p /home/user 2>/dev/null
$B printf 'real disk e\n' > /home/user/realdisk_e.txt 2>/dev/null
v=$($B cat /home/user/realdisk_e.txt 2>/dev/null)
if [ "$v" = "real disk e" ]; then
    klog "E PASS"
else
    klog "E FAIL readback='$v'"
fi

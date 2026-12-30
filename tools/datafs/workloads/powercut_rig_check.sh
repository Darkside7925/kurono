#!/busybox sh
# powercut_rig_check.sh - the NEXT KURONO BOOT after a power cut (powercut.sh).
# Runs on the killed disk without any host e2fsck: the kernel must mount the
# data volume (replaying its journal), the fsync'd start marker must be there,
# it must serve the volume read-write (write + read back a new file), then a
# clean power-off so the host can e2fsck -fn.
B=busybox
klog() { echo "[datafs-rig] $*" > /dev/kmsg 2>/dev/null; echo "[datafs-rig] $*"; }
$B rm -f /home/user/.power_test_done 2>/dev/null
bad=0
$B mkdir -p /home/user/powercut 2>/dev/null
if [ "$(cat /home/user/powercut/start.txt 2>/dev/null)" != "start" ]; then
    klog "NEXTBOOT FAIL /home/user/powercut/start.txt missing or wrong"
    bad=$((bad + 1))
fi
$B printf 'rw ok\n' > /home/user/powercut/after_boot.txt 2>/dev/null || {
    klog "NEXTBOOT FAIL cannot write after_boot.txt (volume read-only?)"
    bad=$((bad + 1))
}
if [ "$(cat /home/user/powercut/after_boot.txt 2>/dev/null)" != "rw ok" ]; then
    klog "NEXTBOOT FAIL /home/user/powercut/after_boot.txt readback"
    bad=$((bad + 1))
fi
if [ $bad -eq 0 ]; then
    klog "NEXTBOOT PASS files=2"
else
    klog "NEXTBOOT FAIL bad=$bad"
fi

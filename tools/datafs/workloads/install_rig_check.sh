#!/busybox sh
# install_rig_check.sh - first boot of the freshly installed disk (install.sh).
# Verifies the layout dirs exist and writes a marker on the data volume, then
# the caller's power.test=shutdown gives a clean unmount.
B=busybox
klog() { echo "[datafs-rig] $*" > /dev/kmsg 2>/dev/null; echo "[datafs-rig] $*"; }
bad=0
for d in /home/user /apps /opt /root /etc; do
    [ -d "$d" ] || { klog "INSTALL CHECK FAIL missing dir $d"; bad=$((bad + 1)); }
done
$B printf 'installed by the installer rig\n' > /home/user/install_rig.txt || { klog "INSTALL CHECK FAIL write /home/user/install_rig.txt"; bad=$((bad + 1)); }
$B printf 'apps marker\n' > /apps/install_rig.txt || { klog "INSTALL CHECK FAIL write /apps/install_rig.txt"; bad=$((bad + 1)); }
if [ $bad -eq 0 ]; then
    klog "INSTALL CHECK PASS"
else
    klog "INSTALL CHECK FAIL bad=$bad"
fi

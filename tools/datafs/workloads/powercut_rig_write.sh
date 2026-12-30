#!/busybox sh
# powercut_rig_write.sh - the write workload powercut.sh kills mid-flight.
# Runs forever on the data volume (journal on): appends to a log, overwrites a
# record, creates/updates small files under /home /etc /apps, and does not
# unmount. Logs CUT START to /dev/kmsg the instant it starts, so the host stops
# the boot at a random point after the workload is running.
B=busybox
LINE=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef
klog() { echo "[datafs-rig] $*" > /dev/kmsg 2>/dev/null; }

$B mkdir -p /home/user/powercut /etc/powercut /apps/powercut
$B printf 'start\n' > /home/user/powercut/start.txt
# busybox in the build has no fsync applet; sync(2) commits+flushes mounted
# volumes (mount b92a0d04), so the marker is durable before CUT START.
$B sync 2>/dev/null || true
klog "CUT START"
i=0
while true; do
    $B printf 'record %08d %s\n' "$i" "$LINE" > /home/user/powercut/rec.txt
    $B printf 'record %08d %s\n' "$i" "$LINE" >> /home/user/powercut/log.txt
    $B printf 'meta %08d\n' "$i" > /etc/powercut/conf.txt
    $B printf 'app %08d %s\n' "$i" "$LINE" > "/home/user/powercut/f$((i % 8)).dat"
    $B printf 'apps %08d\n' "$i" > /apps/powercut/data.txt
    # a larger multi-block update every few rounds
    if [ $((i % 4)) -eq 3 ]; then
        j=0
        : > /home/user/powercut/bulk.dat
        while [ $j -lt 32 ]; do
            $B printf '%s\n' "$LINE" >> /home/user/powercut/bulk.dat
            j=$((j + 1))
        done
        $B mv /home/user/powercut/bulk.dat /home/user/powercut/bulk.new
    fi
    i=$((i + 1))
done

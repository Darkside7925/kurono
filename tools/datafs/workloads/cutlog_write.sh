#!/busybox sh
# cutlog_write.sh - workload for cutlog.sh. every round has known content, and after a
# sync or fsync returned it says so in a marker file on the same volume; the host then demands
# that data back from disk states where unflushed writes were lost or torn.
B=busybox
D=/home/user/cut
klog() { echo "[cutlog] $*" > /dev/kmsg 2>/dev/null; }
# the marker's own data write is the point in the disk's write log where the promise was made. the
# kernel log is no use for that: it reaches the disk seconds later.
mark() { echo "[cutmark] $*" | $B dd of=$D/mark bs=512 conv=notrunc,fsync 2>/dev/null; klog "$*"; }
pat() { $B yes "round $1 file $2 abcdefghijklmnopqrstuvwxyz0123456789" | $B head -c $3; }
is() { [ "$($B stat -c %s "$1" 2>/dev/null)" = "$2" ]; }   # a helper process that died is not the disk's fault
$B mkdir -p $D/s $D/f
$B sync
klog "START"
i=1
while true; do
    # sync rounds: a directory of files, one append log, one deletion, one sync(2), and one file
    # that is already deleted but still open
    $B mkdir $D/s/$i
    pat $i a 700 > $D/s/$i/a
    pat $i b 9000 > $D/s/$i/b
    pat $i c 70000 > $D/s/$i/c
    $B mv $D/s/$i/b $D/s/$i/b2
    echo "line $i" >> $D/log.txt
    [ $i -gt 6 ] && $B rm -r $D/s/$((i - 6))
    exec 7> $D/open.$i
    pat $i o 30000 >&7
    $B rm $D/open.$i
    if is $D/s/$i/a 700 && is $D/s/$i/b2 9000 && is $D/s/$i/c 70000; then W=SYNCED; else W=SYNCBAD; fi
    $B sync || W=SYNCBAD
    mark "$W $i"
    # fsync rounds:
    if pat $i f 5000 | $B dd of=$D/f/$i bs=8192 conv=fsync 2>/dev/null && is $D/f/$i 5000; then
        mark "FSYNCED $i"
    else klog "FSYNCBAD $i"; fi
    pat $i state 6000 | $B dd of=$D/state.tmp bs=8192 conv=fsync 2>/dev/null
    is $D/state.tmp 6000 && $B mv $D/state.tmp $D/state
    i=$((i + 1))
done

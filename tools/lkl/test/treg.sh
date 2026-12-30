# regression: posix timers, then read-only partitions, then writes
B=busybox; U=http://10.0.2.2:8093
log(){ echo "[lkltest] $*" > /dev/kmsg; echo "[lkltest] $*"; }
cd /tmp && $B wget -q -O ptimertest $U/ptimertest && chmod +x ptimertest
./ptimertest > pt.log 2>&1; log "ptimertest rc=$? $($B tail -n 1 pt.log)"
$B wget -q -O t3r.sh $U/t3r.sh && . ./t3r.sh
$B wget -q -O t3w.sh $U/t3w.sh && . ./t3w.sh
log "TREG DONE"

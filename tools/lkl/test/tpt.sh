# posix timer test under KLS
B=busybox; U=http://10.0.2.2:8093
log(){ echo "[lkltest] $*" > /dev/kmsg; echo "[lkltest] $*"; }
cd /tmp && $B wget -q -O ptimertest $U/ptimertest && chmod +x ptimertest
./ptimertest > pt.log 2>&1; log "ptimertest rc=$?"
while read l; do log "$l"; done < pt.log
log "TPT DONE"

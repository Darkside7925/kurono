# end to end: mount the ext4 partition LINUXDATA read-only, browse it in Files, allow writes,
# remount it read-write, copy a file in from Kurono, unmount.
B=busybox; U=http://10.0.2.2:8093; M=/mnt/LINUXDATA
log(){ echo "[lkltest] $*" > /dev/kmsg; echo "[lkltest] $*"; }
waitfor(){ i=0; while [ $i -lt 100 ]; do [ -d $M ] && $B ls $M >/dev/null 2>&1 && return 0; $B sleep 0.2; i=$((i+1)); done; return 1; }
gone(){ i=0; while [ $i -lt 150 ]; do [ -e $M ] || return 0; $B sleep 0.2; i=$((i+1)); done; return 1; }
mkdir -p /tmp/lkl && cd /tmp/lkl
$B wget -q -O klkl $U/klkl && chmod +x klkl
./klkl list 2>&1 | while read l; do log "list | $l"; done
./klkl mount LINUXDATA > mnt1.log 2>&1 &
waitfor && log "ro mount up" || log "ro mount FAILED: $($B cat mnt1.log)"
$B ls -la $M 2>&1 | while read l; do log "ls | $l"; done
log "hello: $($B cat $M/hello.txt)"
log "big: $($B sha256sum $M/docs/big.bin)"
$B touch $M/should_fail 2>/dev/null && log "ro write SUCCEEDED (bad)" || log "ro write refused (good)"
./klkl open $M 2>&1 | while read l; do log "open | $l"; done
$B sleep 5
log "CLICK"
$B sleep 14
log "SHOT1"
./klkl umount LINUXDATA 2>&1 | while read l; do log "umount1 | $l"; done
gone && log "ro unmounted" || log "ro unmount FAILED"
./klkl mount LINUXDATA --rw > mnt0.log 2>&1; log "rw without allow rc=$? $($B cat mnt0.log)"
./klkl allow LINUXDATA && log "allowed" || log "allow FAILED"
./klkl mount LINUXDATA --rw > mnt2.log 2>&1 &
waitfor && log "rw mount up" || log "rw mount FAILED: $($B cat mnt2.log)"
$B dd if=/dev/urandom of=/tmp/lkl/fromkurono.bin bs=1024 count=2048 2>/dev/null
printf 'copied in from Kurono through LKL\n' > "/tmp/lkl/Kurono note ✓.txt"
log "src $($B sha256sum /tmp/lkl/fromkurono.bin)"
mkdir $M/fromkurono && log "mkdir ok" || log "mkdir FAILED"
$B cp /tmp/lkl/fromkurono.bin $M/fromkurono/ && log "cp bin ok" || log "cp bin FAILED"
$B cp "/tmp/lkl/Kurono note ✓.txt" $M/fromkurono/ && log "cp txt ok" || log "cp txt FAILED"
log "readback $($B sha256sum $M/fromkurono/fromkurono.bin)"
$B ls -la $M/fromkurono 2>&1 | while read l; do log "ls2 | $l"; done
./klkl umount LINUXDATA 2>&1 | while read l; do log "umount2 | $l"; done
gone && log "rw unmounted" || log "rw unmount FAILED"
$B cat mnt2.log | while read l; do log "srv | $l"; done
log "T4 DONE"

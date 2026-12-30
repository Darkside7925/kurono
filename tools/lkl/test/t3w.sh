# cptofs writes into /dev/nvme0n1p3 (ntfs) and p4 (ext4) on the disk. The host checks the run
# image afterwards.
B=busybox; U=http://10.0.2.2:8093
log(){ echo "[lkltest] $*" > /dev/kmsg; echo "[lkltest] $*"; }
mkdir -p /tmp/lkl && cd /tmp/lkl
$B wget -q -O cptofs $U/cptofs; chmod +x cptofs; $B ln -sf cptofs cpfromfs
$B wget -q -O new.tar $U/new.tar && $B tar xf new.tar || log "new.tar fetch failed"
for pair in ntfs3:/dev/nvme0n1p3 ext4:/dev/nvme0n1p4; do
  t=${pair%%:*}; d=${pair#*:}
  ./cptofs -p -i $d -t $t new / > w_$t.log 2>&1; rc=$?
  log "cptofs $t $d rc=$rc"
  $B grep -iE "error|fail|warn|mounted|dirty" w_$t.log | $B head -n 6 | while read l; do log "  | $l"; done
  $B rm -rf rb_$t; mkdir -p rb_$t
  ./cpfromfs -i $d -t $t /new rb_$t > r_$t.log 2>&1; log "readback $t rc=$?"
  (cd rb_$t/new && for f in *; do log "  rb $($B sha256sum "$f")"; done)
done
$B sync
log "T3W DONE"

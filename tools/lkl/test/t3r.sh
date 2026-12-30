# read-only copy-out of /dev/nvme1n1p1 (ntfs) and p2 (ext4) on a virtual nvme disk
B=busybox; U=http://10.0.2.2:8093
log(){ echo "[lkltest] $*" > /dev/kmsg; echo "[lkltest] $*"; }
mkdir -p /tmp/lkl && cd /tmp/lkl
$B wget -q -O cptofs $U/cptofs; chmod +x cptofs; $B ln -sf cptofs cpfromfs
log "dev: $($B ls /dev | $B grep -E 'nvme|sd' | $B tr '\n' ' ')"
for pair in ntfs3:/dev/nvme0n1p3 ext4:/dev/nvme0n1p4; do
  t=${pair%%:*}; d=${pair#*:}
  $B rm -rf o_$t; mkdir -p o_$t
  t0=$($B date +%s)
  ./cpfromfs -p -i $d -t $t / o_$t > r_$t.log 2>&1; rc=$?
  log "cpfromfs $t $d rc=$rc secs=$(( $($B date +%s) - t0 ))"
  $B grep -iE "error|fail|ntfs3|EXT4|mounted|warn" r_$t.log | $B head -n 8 | while read l; do log "  | $l"; done
  (cd o_$t && $B find . -type f | $B sort | while read f; do log "  $($B sha256sum "$f")"; done)
done
log "T3R DONE"

# lkl test, run by kurono.gui.run inside Kurono (busybox sh)
B=busybox; U=http://10.0.2.2:8093
log(){ echo "[lkltest] $*" > /dev/kmsg; echo "[lkltest] $*"; }
mkdir -p /tmp/lkl && cd /tmp/lkl || { log "no /tmp"; exit 1; }
for f in cptofs ntfs.img ext4.img exfat.img btrfs.img seed.sha; do $B wget -q -O $f $U/$f || log "wget $f failed"; done
chmod +x cptofs; $B ln -sf cptofs cpfromfs
log "fetched: $($B ls -la | $B tr '\n' '|')"
for im in ntfs.img ext4.img exfat.img btrfs.img; do log "pre $($B sha256sum $im)"; done
run(){ # fstype image outdir
  $B rm -rf $3; mkdir -p $3
  t0=$($B date +%s)
  ./cpfromfs -p -i $2 -t $1 / $3 > $3.log 2>&1; rc=$?
  log "cpfromfs $1 rc=$rc secs=$(( $($B date +%s) - t0 ))"
  $B tail -n 15 $3.log | while read l; do log "  | $l"; done
  (cd $3 && $B find . -type f | $B sort | while read f; do log "  $($B sha256sum "$f")"; done)
}
run ntfs3 ntfs.img /tmp/lkl/on
run ext4 ext4.img /tmp/lkl/oe
run exfat exfat.img /tmp/lkl/ox
run btrfs btrfs.img /tmp/lkl/ob
for im in ntfs.img ext4.img exfat.img btrfs.img; do log "post $($B sha256sum $im)"; done
log "M1 DONE"
[ -f $U ] || true
log "ALL DONE"

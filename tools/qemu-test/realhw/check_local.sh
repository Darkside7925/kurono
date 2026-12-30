#!/bin/bash
# check_local.sh IMG - the sharedesp track's copy of check.sh. Prints the KURONO
# partition's fsck.fat result and file list, the per-partition hashes after the
# run, and a diff of every partition EXCEPT the new KURONO one against before.txt.
# For the shared-ESP test the Windows ESP (p1) and the Linux ESP (p6) are the
# parts that must stay identical, so they are in the "must match" set.
set -u
W=${W:?set W to the rig work dir}
img=${1:-$W/disk.img}
KP=${KP:-5}
s=$(sgdisk -i $KP "$img" | awk '/First sector/{print $3}'); e=$(sgdisk -i $KP "$img" | awk '/Last sector/{print $3}')
echo "KURONO p$KP: $s..$e name=$(sgdisk -i $KP "$img" | awk -F"'" '/Partition name/{print $2}')"
if [ -n "${s:-}" ] && [ -n "${e:-}" ]; then
  lo=$(sudo -n losetup --find --show --offset $((s*512)) --sizelimit $(((e-s+1)*512)) -r "$img")
  sudo -n fsck.fat -n -v "$lo" 2>&1 | tail -8
  sudo -n mkdir -p "$W/rhw5"
  sudo -n mount -o ro "$lo" "$W/rhw5" && { echo "--- KURONO root"; ls -la "$W/rhw5" | head -30; echo "--- EFI"; find "$W/rhw5/EFI" -maxdepth 2 2>/dev/null | head -20; sudo -n umount "$W/rhw5"; }
  sudo -n losetup -d "$lo"
fi
# the ESPs: their own fsck and file list, read only
for n in 1 6; do
  s=$(sgdisk -i $n "$img" | awk '/First sector/{print $3}'); e=$(sgdisk -i $n "$img" | awk '/Last sector/{print $3}')
  [ -n "$s" ] && [ -n "$e" ] || continue
  lo=$(sudo -n losetup --find --show --offset $((s*512)) --sizelimit $(((e-s+1)*512)) -r "$img")
  echo "--- ESP p$n fsck:"; sudo -n fsck.fat -n "$lo" 2>&1 | tail -4
  sudo -n mkdir -p "$W/rhw$n"; sudo -n mount -o ro "$lo" "$W/rhw$n" && { echo "--- ESP p$n files:"; find "$W/rhw$n" -type f | sort; sudo -n umount "$W/rhw$n"; }
  sudo -n losetup -d "$lo"
done
python3 -I "$W/hashparts.py" "$img" > "$W/after.txt"
echo "--- other partitions + both GPT copies vs before (p5 and the gap are expected to differ)"
diff <(grep -v -E "^gap-|^PRIMARY|^BACKUP|^p5 " "$W/before.txt") <(grep -v -E "^gap-|^PRIMARY|^BACKUP|^p5 " "$W/after.txt") \
  && echo "every other partition: IDENTICAL to before"
echo "--- GPT copies"
grep -E "^PRIMARY|^BACKUP" "$W/before.txt" "$W/after.txt"

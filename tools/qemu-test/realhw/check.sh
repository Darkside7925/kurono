#!/bin/bash
# check.sh IMG : fsck.fat -n on the KURONO partition, file list, then per-partition hashes vs before.txt
D=/mnt/sda4/kw/realhw; img=$1
s=$(sgdisk -i ${KP:-5} $img | awk '/First sector/{print $3}'); e=$(sgdisk -i ${KP:-5} $img | awk '/Last sector/{print $3}')
echo "KURONO p5: $s..$e name=$(sgdisk -i ${KP:-5} $img | awk -F"'" '/Partition name/{print $2}')"
lo=$(sudo -n losetup --find --show --offset $((s*512)) --sizelimit $(((e-s+1)*512)) -r $img)
sudo -n fsck.fat -n -v $lo 2>&1 | tail -12
sudo -n mkdir -p /mnt/rhw5; sudo -n mount -o ro $lo /mnt/rhw5 && { ls -la /mnt/rhw5 /mnt/rhw5/EFI/BOOT /mnt/rhw5/EFI/KURONO | head -50; sudo -n umount /mnt/rhw5; }
sudo -n losetup -d $lo
python3 -I $D/hashparts.py $img > $D/after.txt
echo "--- other partitions + both GPT copies vs before (p5 and the gap are expected to differ)"
diff <(grep -v -E "^gap-|^PRIMARY|^BACKUP" $D/before.txt) <(grep -v -E "^gap-|^PRIMARY|^BACKUP|^p5 " $D/after.txt) && echo "p1,p2,p3,p4,p6,p7,p8,p9: IDENTICAL to before"
grep -E "^PRIMARY|^BACKUP" $D/before.txt $D/after.txt

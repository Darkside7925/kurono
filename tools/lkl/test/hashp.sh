#!/bin/bash
# hashp.sh DISK: sha256 of each GPT partition of DISK (raw image)
D=${1:-/mnt/sda4/kw/lkl/disks/lkldisk.img}
for n in ${PARTS:-1 2}; do
  s=$(sgdisk -i $n $D | awk '/First sector/{print $3}'); e=$(sgdisk -i $n $D | awk '/Last sector/{print $3}')
  echo "p$n $(dd if=$D bs=1M iflag=skip_bytes,count_bytes skip=$((s*512)) count=$(((e-s+1)*512)) status=none | sha256sum | cut -c1-64)"
done

#!/bin/bash
# build_initramfs.sh: alpine netboot modloop + busybox-static -> ALPINIT.BIN
# (gzip cpio), and copy the matching vmlinuz-virt to ALPKERN.BIN.
#   env G = guest dir holding dl/ (downloads) and scripts/ (this file)
set -e
G=${G:-$HOME/kw/kw_alp/guest}
KV=$(ls $G/dl/modloop/modules | grep -v firmware | head -1)
M=$G/dl/modloop/modules/$KV
T=$(mktemp -d /var/tmp/kalp_ird.XXXX)
mkdir -p $T/bin $T/mods $T/proc $T/sys $T/dev $T/newroot
cp $G/dl/bbs/bin/busybox.static $T/bin/busybox
python3 -I - "$M" "$T" <<'PY'
import sys, os, shutil
M, T = sys.argv[1], sys.argv[2]
dep = {}
for l in open(M + '/modules.dep'):
    k, _, v = l.strip().partition(':'); dep[k] = v.split()
want = ['virtio_blk', 'ext4']
byname = {os.path.basename(k).split('.ko')[0]: k for k in dep}
order = []
def add(p):
    for d in dep[p]: add(d)
    if p not in order: order.append(p)
for w in want: add(byname[w])
with open(T + '/mods/order.txt', 'w') as f:
    for p in order:
        n = os.path.basename(p)
        shutil.copy(M + '/' + p, T + '/mods/' + n); f.write(n + '\n')
print(len(order), 'modules:', ' '.join(os.path.basename(p) for p in order))
PY
cp $G/scripts/init.sh $T/init; chmod +x $T/init
OUT=${OUT:-$G/out}; mkdir -p $OUT
( cd $T && find . | cpio -o -H newc -R 0:0 --quiet | gzip -9 ) > $OUT/ALPINIT.BIN
cp $G/dl/vmlinuz-virt $OUT/ALPKERN.BIN
rm -rf $T
ls -la $OUT/ALPINIT.BIN $OUT/ALPKERN.BIN
echo "kernel $KV"
# end

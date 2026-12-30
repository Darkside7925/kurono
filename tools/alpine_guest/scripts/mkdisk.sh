#!/bin/bash
# mkdisk.sh [IMG] [SIZE_MB] files...: gpt test disk with a KURONO fat32 partition
R=$HOME/kw/kw_alp; D=${1:-$R/rig/vm.img}; SZ=${2:-6144}
rm -f $D; truncate -s ${SZ}M $D
parted -s $D mklabel gpt mkpart FAKEWIN 1MiB 65MiB mkpart KURONO 65MiB $((SZ-1))MiB
SEC=$(( (SZ-66)*2048 ))
mformat -i $D@@65M -F -T $SEC -v KURONO ::
T=$R/rig/tmpfiles; mkdir -p $T
[ -f $T/KURONO.LOG ] || truncate -s 16M $T/KURONO.LOG
[ -f $T/KURONO.KFS ] || truncate -s 512M $T/KURONO.KFS
mcopy -i $D@@65M $T/KURONO.LOG ::KURONO.LOG
mcopy -i $D@@65M $T/KURONO.KFS ::KURONO.KFS
for f in "${@:3}"; do mcopy -i $D@@65M $f ::; done
mdir -i $D@@65M ::

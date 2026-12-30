#!/bin/bash
# dl_test.sh KERNEL.elf TAG : 20 downloads of 64 MiB inside one boot, every wrong byte named
# (sysupdate.cpp dl_test). the disk only has to boot: DISK=...
set -u
exec </dev/null
T=$(cd "$(dirname "$0")/../.." && pwd)
K=$1; TAG=$2; PORT=${PORT:-8317}
W=$HOME/kw/runs/sp09/dl-$TAG; mkdir -p $W/repo/system
python3 -c '
import array
a = array.array("I", ((i * 0x9E3779B1) & 0xffffffff for i in range(16 << 20)))
open("'$W'/repo/system/dl.bin", "wb").write(a.tobytes())'
python3 $T/tools/kpkg/test/mirror.py $W/repo --port $PORT --log $W/mirror.log >$W/mirror.out 2>&1 &
MP=$!
KERNEL=$K MEM=${MEM:-2G} SMP=4 STOP_RX='\[dltest\] done' STOP_GRACE=1 bash $HOME/kw/smoke.sh sp09-dl-$TAG 420 "kurono.kpkg.repo=10.0.2.2:$PORT kurono.sysupdate.run=dltest ${FLAGS:-}" >/dev/null 2>&1
kill $MP
grep -a '\[dltest\]' $HOME/kw/runs/sp09-dl-$TAG.log | cut -c1-170
rm -rf $W/repo

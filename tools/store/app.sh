# app.sh PKG [KEEP] [ACTIONS]: one native store trial in qemu through the local mirror
# (mirror.py 8765 running), with the window kept open for pictures and input.
# env: KERNEL, DISK (a KURONO disk with room), SMOKE (the boot rig), RUNS, MEM, SECS
S=$(cd "$(dirname "$0")" && pwd)
pkg=$1; keep=${2:-40}; t=ap_$pkg; export RUNS=${RUNS:-$HOME/kw/runs}
A=${3:-$S/default.act}; SMOKE=${SMOKE:-$HOME/kw/smoke.sh}
mkdir -p $RUNS/qtshots; rm -f $RUNS/qtshots/${t}_*.png $RUNS/$t.log
ss -ltn | grep -q :8765 || { echo "mirror not running"; exit 1; }
python3 $S/drive.py $t $A & D=$!
KERNEL=${KERNEL:-$S/../../build/kurono_base.elf} MEM=${MEM:-2G} SMP=4 DISK=${DISK:-$HOME/kw/ff/big.img} \
  STOP_RX='\[storetest\] native (PASS|FAIL)' STOP_GRACE=1 QX="-qmp unix:$RUNS/$t.qmp,server,nowait" \
  bash $SMOKE $t ${SECS:-600} "kurono.storetest=native:$pkg kurono.storetest.keep=$keep kurono.store.mirror=http://10.0.2.2:8765/alpine kurono.ken.enforce=0 $X" >/dev/null 2>&1
kill $D 2>/dev/null; wait
grep -aE '\[storetest\]|\[store\] (test:|trial|install|installed)|window after|\[usrflt\] vec|KERNEL PANIC' $RUNS/$t.log | cut -c1-200 | tail -${TAILN:-16}
ls $RUNS/qtshots | grep "^${t}_" | tr '\n' ' '; echo

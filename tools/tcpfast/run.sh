#!/bin/bash
# run.sh KERNEL.elf TAG "tcpbench commands" [SECS] [HOST] : one boot, the guest wired through netbox to a
# linux peer in its own network namespace. FLAGS, SMP, MEM from the environment.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
K=$1; TAG=$2; CMDS=$3; SECS=${4:-600}; H=${5:-10.0.2.2}
W=$HOME/kw/runs/tcpfast/$TAG; NS=tf-$TAG; PORT=8500
rm -rf $W; mkdir -p $W
gcc -O2 -w -o $W/netbox $HERE/netbox.c || exit 1
musl-gcc -static -O2 -pthread -o $W/tcpbench $HERE/tcpbench.c || exit 1
ip netns add $NS || exit 1
cleanup() { kill ${SP:-} ${NP:-} 2>/dev/null; ip netns del $NS 2>/dev/null; rm -f $W/tcpbench $W/netbox $W/q.sock; }
trap cleanup EXIT
ip -n $NS link set lo up
ip -n $NS tuntap add dev tap0 mode tap
ip netns exec $NS sysctl -qw net.ipv6.conf.tap0.accept_dad=0 net.ipv6.conf.tap0.addr_gen_mode=1
ip -n $NS addr add 10.0.2.2/24 dev tap0
ip -n $NS addr add fe80::1/64 dev tap0 nodad
ip -n $NS addr add fd00:1::2/64 dev tap0 nodad
ip -n $NS link set tap0 up
echo "delay=0" > $W/ctl
ip netns exec $NS $W/netbox $W/q.sock tap0 $W/ctl $W/stat 2>$W/netbox.err & NP=$!
ip netns exec $NS python3 -I $HERE/srv.py $PORT $W 2>$W/srv.err & SP=$!
cat > $W/go.sh <<EOG
B=busybox
sleep ${PRE:-6}
\$B wget -q -O /tmp/tb http://10.0.2.2:$PORT/f/tcpbench; \$B chmod 755 /tmp/tb
/tmp/tb $H $PORT $CMDS 2>&1 | while IFS= read -r l; do echo "[tb] \$l" > /dev/kmsg; done
echo "[tb] DONE" > /dev/kmsg
EOG
# smoke.sh with another network card backend
sed 's|-netdev user,id=n0 |-netdev stream,id=n0,server=off,addr.type=unix,addr.path=$NETSOCK |' $HOME/kw/smoke.sh > $W/smoke.sh
sed -i 's|^QP=\$!$|QP=$!; echo $QP > "$QPIDFILE"|' $W/smoke.sh
for i in $(seq 50); do [ -S $W/q.sock ] && break; sleep 0.1; done
NETSOCK=$W/q.sock QPIDFILE=$W/qpid KERNEL=$K MEM=${MEM:-2G} SMP=${SMP:-4} STOP_RX='\[tb\] DONE|PANIC ===' STOP_GRACE=1 \
  timeout $((SECS + 120)) bash $W/smoke.sh tcpfast-$TAG $SECS "kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/f/go.sh ${FLAGS:-}" >$W/smoke.out 2>&1
L=$HOME/kw/runs/tcpfast-$TAG.log
echo "== $TAG"; cat $W/results 2>/dev/null
grep -a '\[tb\]' $L | grep -aE 'BAD|WRONG|FAIL|DONE|bad' | head; grep -a 'PANIC ===\|freeze record\|usrflt\] vec' $L | head -5
grep -c . $W/netbox.err | grep -v '^0$' && tail -3 $W/netbox.err

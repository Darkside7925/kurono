# run.sh KERNEL TAG SMP (WT_DIR=this tree): sockets against kernel downloads (kurono.tcprace)
HERE=$(cd "$(dirname "$0")" && pwd)
cd $HOME/kw; D=$HERE; T=$2; W=$PWD/runs/$T.srv
rm -rf $W; mkdir -p $W
musl-gcc -static -O2 -pthread -o $W/netstress $D/netstress.c || exit 1
PORT=$((20000 + RANDOM % 20000))
python3 -I $D/netsrv.py $PORT $W 2>$W.err & SP=$!; trap 'kill $SP 2>/dev/null' EXIT
cat > $W/go.sh <<EOG
#!/busybox sh
B=busybox
sleep 6
\$B wget -q -O /tmp/netstress http://10.0.2.2:$PORT/netstress; \$B chmod 755 /tmp/netstress
/tmp/netstress $PORT 45 2>&1 | while IFS= read -r l; do echo "[ns] \$l" > /dev/kmsg; done
echo "[ns] DONE" > /dev/kmsg
EOG
KERNEL=$PWD/runs/$1 MEM=2G SMP=$3 STOP_RX='\[ns\] DONE' timeout 900 bash smoke.sh $T 110 "kurono.tcprace=$PORT kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/go.sh" >/dev/null 2>&1
echo "$T smp$3:"; grep -a '\[ns\]\|tcprace\]\|PANIC ===\|freeze record\|Send window\|Send failed' runs/$T.log | sed 's/.*\(\[ns\]\|\[tcprace\]\)/\1/' | tail -6 | cut -c1-170; grep -c . $W.err; tail -3 $W.err; rm -rf $W

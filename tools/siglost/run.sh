# run.sh KERNEL TAG SMP "secs-per-kind [kind]" "boot flags" [SECS] : siglost.c on a booted kernel
HERE=$(cd "$(dirname "$0")" && pwd); cd $HOME/kw; T=$2; W=$PWD/runs/$T.srv
rm -rf $W; mkdir -p $W
musl-gcc -static -O2 -pthread -o $W/siglost $HERE/siglost.c || exit 1
PORT=$((20000 + RANDOM % 20000))
python3 -I $HERE/../netrace/netsrv.py $PORT $W 2>$W.err & SP=$!; trap 'kill $SP 2>/dev/null' EXIT
cat > $W/go.sh <<EOG
#!/busybox sh
B=busybox
sleep 4
\$B wget -q -O /tmp/siglost http://10.0.2.2:$PORT/siglost; \$B chmod 755 /tmp/siglost
/tmp/siglost $4 2>&1 | while IFS= read -r l; do echo "[sg] \$l" > /dev/kmsg; done
echo "[sg] DONE" > /dev/kmsg
EOG
KERNEL=$PWD/runs/$1 MEM=1536M SMP=$3 STOP_RX='\[sg\] DONE|END PANIC|freeze record' timeout 900 bash smoke.sh $T ${6:-150} "kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/go.sh $5" >/dev/null 2>&1
echo "$T smp$3:"; grep -a '\[sg\]\|PANIC ===\|freeze record' runs/$T.log | sed 's/.*\[sg\]/ /' | cut -c1-150; rm -rf $W $W.err

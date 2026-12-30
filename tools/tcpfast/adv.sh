# adv.sh KERNEL TAG HOST : loss and reordering, without sack, an old peer, a shrinking window, a narrow line
T=$(dirname "$0"); M=16777216
c="ctl:delay=10,loss=10,reorder=10 log:loss down:$M up:$M down:$M up:$M"
c="$c ctl:delay=10,loss=10,reorder=10,nosack=1 log:nosack down:$M up:$M down:$M up:$M"
c="$c ctl:delay=10,nowscale=1 log:nowscale down:$M up:$M"
c="$c ctl:delay=5,shrink=40 log:shrink down:$M up:$M up:$M"
c="$c ctl:delay=10,rate=100,buf=256 log:100mbit down:$M up:$M"
c="$c ctl:delay=40,rate=100,buf=512 log:100mbit-80ms down:$M up:$M"
c="$c ctl:delay=10,loss=10,reorder=20 many:200:4096 many:200:65536"
bash $T/run.sh $1 $2 "$c" 900 $3

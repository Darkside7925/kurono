# matrix.sh KERNEL TAG [secs] : idle, then 3 x down and up at 0, 20, 80 ms round trip
T=$(dirname "$0"); M=67108864
c="ctl:delay=0 sleep:8"
r(){ c="$c ctl:delay=$1 down:$2 down:$2 down:$2 up:$3 up:$3 up:$3"; }
r 0 $M $M
r 10 $M ${U20:-$M}
r 40 $M ${U80:-$M}
bash $T/run.sh $1 $2 "$c" ${3:-900}

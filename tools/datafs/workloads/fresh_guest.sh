#!/busybox sh
# fresh_guest.sh - ring 3 side of fresh.sh. @MODE@ is promise, held or gone.
B=busybox; D=/home/user/prom
say() { echo "[fresh] $*" > /dev/kmsg 2>/dev/null; echo "[fresh] $*"; }
cd /
case @MODE@ in
promise) $B mkdir -p $D; i=0
   while [ $i -lt 400 ]; do i=$((i + 1)); $B seq $i $((i + 900 * (i % 7 + 1))) > $D/f$i.t; $B mv $D/f$i.t $D/f$i; $B sync && say "PROMISED $i"; [ $((i % 5)) = 0 ] && $B rm -f $D/f$((i - 4)).t; done ;;
held) n=0; i=0
   while [ $i -lt 400 ]; do i=$((i + 1)); [ -f $D/f$i ] || break
      [ "$($B seq $i $((i + 900 * (i % 7 + 1))) | $B sha256sum)" = "$($B sha256sum < $D/f$i)" ] || { say "WRONG $i"; break; }; n=$i; done
   $B sync; say "HELD $n" ;;
gone) say "GONE home=$($B ls /home/user/mig /home/user/prom 2>/dev/null | $B wc -l) fs=$($B stat -f -c %T /home/user 2>/dev/null)" ;;
esac

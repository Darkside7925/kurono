#!/busybox sh
# migcut_guest.sh - ring 3 side of migcut.sh. @MODE@ is fill, change or check.
B=busybox; U=http://10.0.2.2:@PORT@
say() { echo "[migcut] $*" > /dev/kmsg 2>/dev/null; echo "[migcut] $*"; }
cd /
case @MODE@ in
fill) $B wget -q -O - $U/t1.tar | $B tar -xpof - -C / || say "tar rc=$?"; $B sync; say "FILL DONE $($B ls /home/user/mig/small | $B wc -l)" ;;
change) $B wget -q -O - $U/t2.tar | $B tar -xpof - -C / || say "tar rc=$?"
   $B wget -q -O /tmp/gone $U/gone.txt; while IFS= read -r p; do $B rm -f "$p"; done < /tmp/gone; $B sync; say "CHANGE DONE $($B ls /home/user/mig/small | $B wc -l)" ;;
check) $B wget -q -O /tmp/sums $U/sums; $B sha256sum -c /tmp/sums > /tmp/r 2>/dev/null
   say "CHECK ok=$($B grep -c ': OK$' /tmp/r) bad=$($B grep -vc ': OK$' /tmp/r) link=$($B readlink /home/user/mig/rel)"
   $B grep -v ': OK$' /tmp/r | $B head -5 | while read -r l; do say "$l"; done
   echo work-after-the-move > /home/user/after.txt; $B sync; say "AFTER $($B cat /home/user/after.txt)" ;;
esac

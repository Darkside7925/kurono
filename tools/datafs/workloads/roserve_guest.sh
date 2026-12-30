#!/busybox sh
# roserve_guest.sh - ring 3 side of roserve.sh, @MODE@ is fill, crash, look or back.
B=busybox; D=/home/user/ro
say() { echo "[ro] $*" > /dev/kmsg; }
sum() { (cd $D && $B cat f* | $B md5sum | $B cut -c1-32); }
cd /
case @MODE@ in
fill) $B mkdir -p $D/sub; i=0; while [ $i -lt 200 ]; do echo "file $i $($B expr $i \* 7919)" > $D/f$i; i=$((i+1)); done
   $B dd if=/dev/urandom of=$D/fbig bs=65536 count=64 2>/dev/null; echo first > $D/note; $B sync
   echo second > $D/note; $B ln -s f7 $D/link; $B mv $D/f199 $D/sub/moved; $B sync
   say "SUM $(sum)"; say "FILLED" ;;
look) say "SUM $(sum)"; say "note=$($B cat $D/note) link=$($B cat $D/link) moved=$($B cat $D/sub/moved)"
   n=0; tryit() { if "$@" 2>/tmp/err; then say "ACCEPTED $*"; else n=$((n+1)); say "refused: $($B head -c 120 /tmp/err)"; fi; }
   tryit $B sh -c "echo x > $D/note"; tryit $B sh -c "echo x > $D/new"; tryit $B mkdir $D/newdir; tryit $B rm $D/f1
   tryit $B mv $D/f2 $D/f2b; tryit $B truncate -s 0 $D/f3; tryit $B chmod 600 $D/f4; tryit $B ln $D/f5 $D/f5b; tryit $B touch $D/f6
   say "refused $n of 9"; echo ok > /tmp/works; say "tmp=$($B cat /tmp/works)"; $B sync; say "SUM $(sum)"; $B sleep 15; say "LOOKED" ;;
crash) echo crashed > $D/crashnote 2>/dev/null || true; say "CRASHSTATE"; $B sleep 60 ;;
back) say "SUM $(sum)"; echo third > $D/note; $B sync; say "note=$($B cat $D/note)"; say "BACK" ;;
esac

#!/busybox sh
# ioerr_guest.sh - ring 3 side of ioerr.sh. @MODE@ is work or again. a line "PROMISE name" is only
# written when the program was told that the file is safe.
B=busybox; D=/home/user/io
say() { echo "[io] $*" > /dev/kmsg; }
gen() { i=0; while [ $i -lt ${2:-90} ]; do echo "$1 line $i $1 $1 $1 $1"; i=$((i+1)); done; }
cd /
case @MODE@ in
work) $B mkdir -p $D; gen warm > /tmp/x; k=0
   while [ $k -lt 60 ]; do gen a$k > $D/a$k; k=$((k+1)); done; $B sync && say "PROMISE a0..a59"
   say GO; $B sleep 4; ok=0; bad=0; k=0
   while [ $k -lt 50 ]; do gen b$k 400 > /tmp/b; if $B dd if=/tmp/b of=$D/b$k bs=4096 conv=fsync 2>/tmp/e; then ok=$((ok+1)); say "PROMISE b$k"; else bad=$((bad+1)); [ $bad -lt 3 ] && say "told: $($B tail -n 1 /tmp/e)"; fi
     [ $k = 10 ] && { $B rm $D/a1 2>/dev/null; $B mv $D/a2 $D/a2.new 2>/dev/null; $B mkdir $D/dir 2>/dev/null; }
     [ $k = 20 ] && $B sleep 4; k=$((k+1)); done
   say "fsync ok=$ok refused=$bad"; k=3; r=0; while [ $k -lt 60 ]; do gen a$k > /tmp/a; $B cmp -s /tmp/a $D/a$k || r=$((r+1)); k=$((k+1)); done
   say "old files unreadable or wrong: $r"; if $B sync; then say "sync ok"; else say "sync refused"; fi; say WORKED ;;
again) $B ls $D | $B wc -l > /tmp/n; echo again > $D/again && $B sync && say "WRITES AGAIN, $($B cat /tmp/n) names" ; say AGAIN ;;
esac

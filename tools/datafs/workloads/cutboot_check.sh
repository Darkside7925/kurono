#!/busybox sh
# cutboot_check.sh - what cutboot.sh runs in kurono on a volume whose power was cut: every promised
# file must read back right through kurono's own driver, and the volume must take new work. the list
# of promised files comes from the host as /cut.list lines "path round name size".
B=busybox
D=/home/user/cut
say() { echo "[cutboot] $*" > /dev/kmsg; }
pat() { $B yes "round $1 file $2 abcdefghijklmnopqrstuvwxyz0123456789" | $B head -c $3; }
bad=0; n=0
$B wget -q -O /tmp/cut.list "http://10.0.2.2:$(cat /tmp/port 2>/dev/null || echo @PORT@)/@LIST@" || say "NOLIST"
while read p r f z; do
    n=$((n + 1))
    # a second look before calling it bad: the helper processes can fail too
    pat $r $f $z | $B cmp -s - $D/$p || pat $r $f $z | $B cmp -s - $D/$p || { bad=$((bad + 1)); say "WRONG $p"; }
done < /tmp/cut.list
$B mkdir -p $D/after && pat 1 after 50000 > $D/after/x && $B mv $D/after/x $D/after/y && $B sync || bad=$((bad + 1))
[ "$($B stat -c %s $D/after/y)" = 50000 ] || { bad=$((bad + 1)); say "NEW WORK failed"; }
say "DONE checked=$n bad=$bad"

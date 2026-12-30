#!/busybox sh
# migsmall_guest.sh - ring 3 side of migsmall.sh. @MODE@ is small1, small2 or grown.
B=busybox; U=http://10.0.2.2:@PORT@; M=/home/user/mig/small
say() { echo "[migcut] $*" > /dev/kmsg 2>/dev/null; }
cd /
say "SMALL START"
s=sums_kfs; [ @MODE@ = grown ] && s=sums
$B wget -q -O /tmp/sums $U/$s; $B sha256sum -c /tmp/sums > /tmp/r 2>/dev/null
say "CHECK ok=$($B grep -c ': OK$' /tmp/r) bad=$($B grep -vc ': OK$' /tmp/r)"
$B grep -v ': OK$' /tmp/r | $B head -5 | while read -r l; do say "$l"; done
[ -e $M/n2 ] && g=back || g=gone
[ @MODE@ = small1 ] || say "KEPT $($B cat $M/n1) $g"
echo "saved in @MODE@" > $M/n1; $B rm -f $M/n2; $B sync
say "SMALL DONE"

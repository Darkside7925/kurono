#!/run/kurono/busybox sh
# kurono "my linux" network fallback: the installed system brings its own
# network setup, which may name a nic this vm does not have (debian's
# /etc/network/interfaces names the install-time one). when no address came
# after 30 s, ask kurono's dhcp for the vm's nic. nothing is written to the
# disk: addresses are runtime state, the resolver goes to systemd-resolved or
# a file in /run.
B=/run/kurono/busybox
$B sleep 30
$B ip -4 addr show scope global 2>/dev/null | $B grep -q inet && exit 0
IF=
for d in /sys/class/net/*; do
  n=${d##*/}; [ "$n" = lo ] && continue
  [ -e "$d/device" ] && { IF=$n; break; }
done
[ -n "$IF" ] || exit 0
echo "<5>kurono: $IF has no address after 30 s: using kurono's dhcp (the system's own network config does not fit this vm)" > /dev/kmsg
$B ip link set "$IF" up
exec $B udhcpc -i "$IF" -n -q -t 8 -T 2 -s /run/kurono/udhcpc.script
# end

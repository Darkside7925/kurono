#!/bin/busybox sh
# kurono debian guest initramfs (DEBINIT.BIN): load the virtio and ext4
# modules of the stock debian kernel, mount the persistent root read-write and
# hand over to the kurono guest init. the modules come first: virtio_console
# is a module in linux-image-amd64, so hvc0 (the console) only exists after
# it loads.
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev
for m in $(cat /mods/order.txt); do insmod /mods/$m 2>/dev/null || echo "kurono: insmod $m failed"; done
ROOT=/dev/vda
for a in $(cat /proc/cmdline); do
  case $a in
    kroot=*) ROOT=${a#kroot=} ;;
    kshell=1) exec /bin/sh ;;
  esac
done
echo "kurono: debian initramfs on $(uname -r)"
i=0; while [ ! -b $ROOT ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i+1)); done
if [ -b $ROOT ] && mount -t ext4 -o rw,noatime $ROOT /newroot; then
  echo "kurono: root $ROOT mounted"
  mount --move /proc /newroot/proc 2>/dev/null
  mount --move /sys /newroot/sys 2>/dev/null
  mount --move /dev /newroot/dev 2>/dev/null
  exec switch_root /newroot /sbin/kurono-init
fi
echo "kurono: could not mount $ROOT. block devices:"
cat /proc/partitions
echo "kurono: dropping to a rescue shell"
exec /bin/sh
# end

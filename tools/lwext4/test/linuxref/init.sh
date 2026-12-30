#!/busybox sh
# /init for the linuxref ext4 reference run: busybox initramfs, mounts the ext4
# image, runs e4lbench, unmounts, powers off. Parameters come on the kernel
# cmdline so one cpio serves every configuration:
#   e4.dev=/dev/sda | /dev/nvme0n1     the block device (default /dev/sda)
#   e4.opts=sync                       extra mount options (default: none)
#   e4.raw=1                           run only the raw-device phases
#   e4.dir=/mnt/e4bench                bench directory (default)
export PATH=/:/bin
exec >/dev/console 2>&1
BB=/busybox

$BB mount -t proc proc /proc
$BB mount -t sysfs sysfs /sys
$BB mount -t devtmpfs devtmpfs /dev

DEV=/dev/sda
OPTS=
RAW=
BDIR=/mnt/e4bench
LKL=0
for a in $($BB cat /proc/cmdline); do
    case "$a" in
        e4.dev=*)  DEV=${a#e4.dev=} ;;
        e4.opts=*) OPTS=${a#e4.opts=} ;;
        e4.raw=1)  RAW=--raw-only ;;
        e4.dir=*)  BDIR=${a#e4.dir=} ;;
        e4.lkl=1)  LKL=1 ;;
    esac
done

# the Alpine virt kernel carries ext4, nvme and the SCSI disk driver as
# modules; the 6.12.99 kernel has ext4, AHCI and sd built in and no NVMe at
# all. Both cases: load, ignore failures.
$BB depmod -b / $($BB uname -r) 2>/dev/null
$BB modprobe -q ext4 2>/dev/null
$BB modprobe -q sd_mod 2>/dev/null
$BB modprobe -q nvme 2>/dev/null

i=0
while [ $i -lt 50 ] && [ ! -b "$DEV" ]; do $BB sleep 0.1; i=$((i + 1)); done
if [ ! -b "$DEV" ]; then
    echo "E4L: FAIL device $DEV never appeared; block devices: $($BB ls /sys/block)"
    $BB poweroff -f
fi
MODEL=$($BB cat /sys/block/*/device/model 2>/dev/null | $BB head -1)
echo "E4L: kernel $($BB uname -r) dev $DEV model ${MODEL:-?} opts ${OPTS:-default}"

$BB mkdir -p /mnt
if [ -n "$OPTS" ]; then
    $BB mount -t ext4 -o "$OPTS" "$DEV" /mnt
else
    $BB mount -t ext4 "$DEV" /mnt
fi
if [ $? -ne 0 ]; then
    echo "E4L: FAIL mount $DEV $OPTS"
    $BB poweroff -f
fi
$BB grep ' /mnt ' /proc/mounts | $BB sed 's/^/E4L: mount /'

if [ "$LKL" = 1 ]; then
    # the same shell workload the LKL leg runs, but with the real kernel's ext4
    LEG=linux M=/mnt U= LKLDEV="$DEV" $BB sh /lklbench.sh
    echo "E4L: lklbench rc=$?"
    $BB sync
    $BB umount /mnt
    $BB poweroff -f
fi

/bench --dev="$DEV" --dir="$BDIR" $RAW
RC=$?
echo "E4L: bench rc=$RC"

$BB sync
$BB umount /mnt || { $BB sleep 1; $BB umount /mnt; }
echo "E4L: umount rc=$?"
$BB sync
$BB poweroff -f

#!/bin/sh
# boot the kjump kernel + test initramfs in qemu/kvm and log com1
#
# usage: run.sh TAG MODE [ROUNDS] [SECS]
#   MODE stub|kurono|shell. the window layout mirrors the laptop: one
#   window below 4 GiB and a big one above, in an 8 GiB guest
# env: KERNEL (bzImage), INITRD, SMP (4), MEM (8G), EXTRA (more cmdline),
#      QEMU_EXTRA (more qemu args, e.g. "-d cpu_reset -D x.qlog")
set -eu

ws=/mnt/sda4/kw/warmswitch
tag=$1
mode=$2
rounds=${3:-3}
secs=${4:-240}
kernel=${KERNEL:-$ws/linux/linux-7.1.6/arch/x86/boot/bzImage}
initrd=${INITRD:-$ws/qemu/initramfs.cpio.gz}
log=$ws/qemu/$tag.log

# 8 GiB pc guest: ram 0..3 GiB and 4..9 GiB. kurono windows: 256 MiB at
# 2 GiB (below 4 GiB) and 4 GiB at 4 GiB
append='console=ttyS0,115200 panic=5 memmap=256M$0x80000000 memmap=4G$0x100000000'
append="$append kstest=$mode ksrounds=$rounds ${EXTRA:-}"

# ACCEL=tcg: no kvm, so "-d int" in QEMU_EXTRA can log the exceptions
# that lead to a triple fault
if [ "${ACCEL:-kvm}" = tcg ]; then
	accel="-accel tcg -cpu max"
else
	accel="-enable-kvm -cpu host"
fi
rm -f "$log"
qemu-system-x86_64 $accel -machine pc -m "${MEM:-8G}" -smp "${SMP:-4}" \
	-display none -monitor none -serial "file:$log" -no-reboot \
	-kernel "$kernel" -initrd "$initrd" -append "$append" ${QEMU_EXTRA:-} &
qpid=$!
echo "qemu pid $qpid, log $log"
stop_qemu() {
	kill "$qpid" 2>/dev/null || true
	sleep 1
	kill -9 "$qpid" 2>/dev/null || true
}
t0=$(date +%s)
while kill -0 "$qpid" 2>/dev/null; do
	if [ $(($(date +%s) - t0)) -ge "$secs" ]; then
		echo "timeout after $secs s, killing qemu $qpid"
		stop_qemu
		break
	fi
	# a verdict or a panic: give the guest 5 s to power off, then kill
	if grep -aq 'TEST-PASS\|TEST-FAIL\|Kernel panic' "$log" 2>/dev/null; then
		sleep 5
		stop_qemu
		break
	fi
	sleep 1
done
wait "$qpid" 2>/dev/null || true
grep -a 'TEST-PASS\|TEST-FAIL\|Kernel panic' "$log" || echo "no verdict line"
# end

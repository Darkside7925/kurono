#!/bin/bash
# boot.sh WT TAG DISK SECS "flags"
#
# Boot a worktree's kernel on a GPT test disk (made by mkdisk.sh).
#   WT    worktree name under $HOME/kw/wt, or an absolute path
#   TAG   run label: serial log in runs/<TAG>.log
#   DISK  disk image (also gets its bus from DISK.bus unless BUS= is set)
#   SECS  hard watchdog seconds (the VM is killed after SECS; a clean power-off
#         exits earlier)
#   flags extra kernel cmdline tokens appended after
#         "kurono.autologin=1 kurono.apthreads=1"
#
# Bus: BUS=nvme|sata overrides DISK.bus. The disk is opened read-write in place
# (persist-style scripts boot the same image twice); copy it first if the master
# must not change.
# Env: SMP=4, MEM=3G (clamped like smoke.sh), STOP_RX="regex" (stop early after
#      it matches, STOP_GRACE=4 s), INPLACE=1 (unused today; the disk is in place).
#      EFI=1: no iso, OVMF starts the loader on the disk (flags come from its KFLAGS.TXT)
# Takes one of the 5 shared VM slots (runs/.vm.lock.N) like smoke.sh.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"

[ $# -ge 4 ] || die "usage: boot.sh WT TAG DISK SECS \"flags\""
WT=$1; TAG=$2; DISK=$3; SECS=$4; XARGS=${5:-}
case "$SECS" in ''|*[!0-9]*) die "SECS must be a positive integer" ;; esac
[ "$SECS" -ge 1 ] || die "SECS must be >= 1"
W=$(wt_dir "$WT")
KERNEL=${KERNEL:-$W/build/kurono_base.elf}
[ -f "$KERNEL" ] || die "kernel not found: $KERNEL (build the worktree)"
[ "${NODISK:-}" = 1 ] || [ -f "$DISK" ] || die "disk not found: $DISK"
need qemu-system-x86_64 grub-mkrescue

BUS=${BUS:-}
if [ -z "$BUS" ] && [ -f "$DISK.bus" ]; then BUS=$(cat "$DISK.bus"); fi
BUS=${BUS:-nvme}
case "$BUS" in nvme|sata|usb) ;; *) die "bus must be nvme, sata or usb (got $BUS)" ;; esac

SMP=${SMP:-4}
MEM=${MEM:-3G}
case "$SMP" in ''|*[!0-9]*) SMP=4 ;; esac
[ "$SMP" -ge 1 ] 2>/dev/null || SMP=4
[ "$SMP" -le 4 ] 2>/dev/null || SMP=4
mb=$(printf '%s' "$MEM" | sed 's/[^0-9]//g')
case "$MEM" in *[Gg]) mb=$((mb * 1024)) ;; *[Mm]) ;; *) mb=3072 ;; esac
[ "$mb" -ge 256 ] 2>/dev/null || mb=3072
[ "$mb" -gt 3072 ] 2>/dev/null && mb=3072
MEM="${mb}M"

vm_slot_acquire

LOG=$R/$TAG.log
MON=$R/$TAG.mon
ISO=$R/$TAG.iso
ISO_DIR=$R/$TAG.iso.d
if [ -n "${EFI:-}" ]; then
if [ -n "${VARSFILE:-}" ]; then
    [ -f "$VARSFILE" ] || cp /usr/share/OVMF/OVMF_VARS_4M.fd "$VARSFILE"
    VARS=$VARSFILE
else
    VARS=$R/$TAG.vars
    cp /usr/share/OVMF/OVMF_VARS_4M.fd "$VARS"
fi
MEDIA=(-machine q35 -drive "if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd" -drive "if=pflash,format=raw,file=$VARS")
STICKDEV=()
# a rig boot stick (the setup loader on its own FAT32 ESP) comes first
if [ -n "${STICK:-}" ]; then
    STICKDEV=(-drive "if=none,id=stick0,format=raw,file=$STICK" -device "usb-storage,bus=xh.0,drive=stick0,bootindex=1")
fi
else
STICKDEV=()
rm -rf "$ISO_DIR"; mkdir -p "$ISO_DIR/boot/grub"
# kurono.boot.nodecide=1: a grub multiboot2 boot has no EFI loader, so the
# kernel otherwise runs KernelDecide and counts a short boot (before the 60 s
# boot-watch confirm) against KBOOT.CFG's fail streak; two of those start
# Recovery on the next boot. The rigs have no loader, skip that decision.
# a file-mode setup kernel (kurono.elf) needs the base kernel as an mb2
# module: the loader would have passed it
MODLINE=""
if [ "${KERNEL##*/}" = kurono.elf ] && [ -f "$(dirname "$KERNEL")/kurono_base.elf" ]; then
    cp "$(dirname "$KERNEL")/kurono_base.elf" "$ISO_DIR/boot/kurono_base_mod.elf"
    MODLINE=$'  module2 /boot/kurono_base_mod.elf\n'
fi
printf 'insmod all_video\ninsmod multiboot2\ninsmod efi_gop\ninsmod vbe\ninsmod gfxterm\nset gfxmode=auto\nterminal_output gfxterm\nset timeout=0\nset default=0\nmenuentry "t" {\n  set gfxpayload=keep\n  multiboot2 /boot/kurono_base.elf kurono.autologin=1 kurono.apthreads=1 kurono.boot.nodecide=1 %s\n%s  boot\n}\n' "$XARGS" "$MODLINE" > "$ISO_DIR/boot/grub/grub.cfg"
cp "$KERNEL" "$ISO_DIR/boot/kurono_base.elf"
rm -f "$ISO"
grub-mkrescue -o "$ISO" "$ISO_DIR" >/dev/null 2>&1 || { rm -rf "$ISO_DIR"; die "grub-mkrescue failed"; }
rm -rf "$ISO_DIR"
MEDIA=(-boot d -cdrom "$ISO")
fi

rm -f "$LOG" "$MON"
TOFLAG=$R/$TAG.timeout
STFLAG=$R/$TAG.stoprx
rm -f "$TOFLAG" "$STFLAG"
USBDRIVE=()
NVMEOPT="serial=krn_boot"
[ -n "${NVME_BS:-}" ] && NVMEOPT="$NVMEOPT,logical_block_size=$NVME_BS,physical_block_size=$NVME_BS"
if [ -n "${BLKLOG:-}" ]; then   # record every write and flush (cutlog.sh)
    DRIVE=(-blockdev "driver=raw,node-name=d0,file.driver=file,file.filename=$DISK" -blockdev "driver=raw,node-name=l0,file.driver=file,file.filename=$BLKLOG" -blockdev "driver=blklogwrites,node-name=nv0,file=d0,log=l0" -device "nvme,drive=nv0,serial=krn_boot")
elif [ -n "${STALL_FOR:-}" ]; then   # the disk answers nothing for STALL_FOR seconds once STALL_RX is in the log (ioerr.sh stall)
    qemu-nbd -t -f raw --cache=writeback -k "$MON.nbd" "$DISK" 9>&- & NBDP=$!
    for _ in $(seq 50); do [ -S "$MON.nbd" ] && break; sleep .1; done
    DRIVE=(-blockdev "driver=nbd,node-name=d0,server.type=unix,server.path=$MON.nbd" -blockdev "driver=raw,node-name=nv0,file=d0" -device "nvme,drive=nv0,$NVMEOPT")
elif [ -n "${IOERR:-}" ]; then   # the disk starts to fail once IOERR_RX is in the log (ioerr.sh)
    DRIVE=(-blockdev "driver=file,node-name=d0,filename=$DISK" -blockdev "driver=raw,node-name=nv0,file=d0" -device "nvme,drive=nv0,$NVMEOPT" -qmp "unix:$MON.qmp,server,nowait")
elif [ -n "${BLKDBG:-}" ]; then   # a blkdebug inject-error rule from boot time (root read error tests)
    if [ "$BUS" = usb ]; then
        DRIVE=()
        USBDRIVE=(-blockdev "driver=file,node-name=ud0,filename=$DISK" -blockdev "driver=blkdebug,node-name=ubd0,image=ud0,$BLKDBG" -blockdev "driver=raw,node-name=ur0,file=ubd0" -device "usb-storage,bus=xh.0,drive=ur0")
    else
        DRIVE=(-blockdev "driver=file,node-name=d0,filename=$DISK" -blockdev "driver=blkdebug,node-name=bd0,image=d0,$BLKDBG" -blockdev "driver=raw,node-name=nv0,file=bd0" -device "nvme,drive=nv0,$NVMEOPT")
    fi
elif [ "$BUS" = nvme ]; then
    if [ -n "${QMP:-}" ]; then
        DRIVE=(-blockdev "driver=file,node-name=d0,filename=$DISK" -blockdev "driver=raw,node-name=nv0,file=d0" -device "nvme,drive=nv0,$NVMEOPT")
    else
        DRIVE=(-drive "file=$DISK,if=none,id=nv0,format=raw,cache=writeback" -device "nvme,drive=nv0,$NVMEOPT")
    fi
elif [ "$BUS" = usb ]; then
    DRIVE=()
    if [ -n "${BLKDBG:-}" ]; then
        USBDRIVE=(-blockdev "driver=file,node-name=ud0,filename=$DISK" -blockdev "driver=blkdebug,node-name=ubd0,image=ud0,$BLKDBG" -blockdev "driver=raw,node-name=ur0,file=ubd0" -device "usb-storage,bus=xh.0,drive=ur0")
    else
        USBDRIVE=(-drive "file=$DISK,if=none,id=ur0,format=raw,cache=writeback" -device "usb-storage,bus=xh.0,drive=ur0")
    fi
else
    DRIVE=(-drive "file=$DISK,if=none,id=s0,format=raw,cache=writeback" -device "ahci,id=ah" -device "ide-hd,drive=s0,bus=ah.0")
fi

[ "${NODISK:-}" = 1 ] && DRIVE=()
VGAOPT=()
[ -n "${VGA_X:-}" ] && [ -n "${VGA_Y:-}" ] && VGAOPT=(-global "VGA.xres=$VGA_X" -global "VGA.yres=$VGA_Y")
QMPOPT=()
[ -n "${QMP:-}" ] && [ -z "${IOERR:-}" ] && QMPOPT=(-qmp "unix:$MON.qmp,server,nowait")
qemu-system-x86_64 -enable-kvm -cpu host -smp "$SMP" -m "$MEM" \
  "${MEDIA[@]}" \
  "${DRIVE[@]}" \
  -netdev user,id=n0 -device e1000,netdev=n0 \
  -device qemu-xhci,id=xh "${STICKDEV[@]}" ${USBDRIVE[@]+"${USBDRIVE[@]}"} -device usb-kbd,bus=xh.0 -device usb-tablet,bus=xh.0 \
  -vga std -global VGA.vgamem_mb=64 "${VGAOPT[@]}" -display none -no-reboot \
  -serial "file:$LOG" \
  -monitor "unix:$MON,server,nowait" \
  "${QMPOPT[@]}" ${QX:-} >/dev/null 2>&1 &
QP=$!
echo "boot: $TAG qemu pid $QP bus=$BUS, running ${SECS}s"
( exec 9>&-; sleep "$SECS"; touch "$TOFLAG"; kill -9 "$QP" 2>/dev/null ) &
KILLER=$!
STOPPER=""
if [ -n "${STOP_RX:-}" ]; then
    ( exec 9>&-; while kill -0 "$QP" 2>/dev/null; do
          if grep -aqE "$STOP_RX" "$LOG" 2>/dev/null; then sleep "${STOP_GRACE:-4}"; touch "$STFLAG"; kill -9 "$QP" 2>/dev/null; break; fi
          sleep 0.1
      done ) &
    STOPPER=$!
fi
SNAPW=""
if [ -n "${SNAP_AT_RX:-}" ] && [ -n "${SNAP_OUT:-}" ]; then
    rm -f "$SNAP_OUT"
    ( exec 9>&-; while kill -0 "$QP" 2>/dev/null; do
          if grep -aqE "$SNAP_AT_RX" "$LOG" 2>/dev/null; then
              sleep "${SNAP_DELAY:-2}"
              python3 "$HERE/snap.py" "$MON" "$SNAP_OUT" >/dev/null 2>&1 || true
              break
          fi
          sleep 1
      done ) &
    SNAPW=$!
fi
DOWNP=""
if [ -n "${DOWN_RX:-}" ]; then   # press the acpi power button once this is in the log (clean shutdown), then DOWN_KEYS, one every 5 s
    ( exec 9>&-; while kill -0 "$QP" 2>/dev/null; do
          if grep -aqE "$DOWN_RX" "$LOG" 2>/dev/null; then
              python3 -c 'import socket,sys,time
s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); time.sleep(.3); s.recv(65536); s.send(b"system_powerdown\n"); time.sleep(.5)
for k in sys.argv[2:]: time.sleep(5); s.send(b"sendkey "+k.encode()+b"\n"); time.sleep(.5)' "$MON" ${DOWN_KEYS:-}
              sleep 25
          fi
          sleep 1
      done ) &
    DOWNP=$!
fi
ERRP=""
if [ -n "${IOERR:-}" ]; then
    ( exec 9>&-; while kill -0 "$QP" 2>/dev/null; do
          if grep -aqE "$IOERR_RX" "$LOG" 2>/dev/null; then
              echo "ioerr: $(python3 "$HERE/ioerr.py" "$MON.qmp" add "$IOERR")"
              [ "${IOERR_FOR:-0}" -gt 0 ] && { sleep "$IOERR_FOR"; echo "ioerr: $(python3 "$HERE/ioerr.py" "$MON.qmp" clear)"; }
              break
          fi
          sleep .3
      done ) &
    ERRP=$!
fi
if [ -n "${STALL_FOR:-}" ]; then
    ( exec 9>&-; while kill -0 "$QP" 2>/dev/null; do
          grep -aqE "$STALL_RX" "$LOG" 2>/dev/null && { kill -STOP "$NBDP"; sleep "$STALL_FOR"; kill -CONT "$NBDP"; echo "stall: the disk stood still for $STALL_FOR s"; break; }
          sleep .3
      done ) &
    ERRP=$!
fi
wait "$QP" 2>/dev/null
kill "$KILLER" 2>/dev/null; wait "$KILLER" 2>/dev/null
[ -n "${NBDP:-}" ] && { kill -CONT "$NBDP"; kill "$NBDP"; wait "$NBDP"; rm -f "$MON.nbd"; } 2>/dev/null
[ -n "$STOPPER" ] && { kill "$STOPPER" 2>/dev/null; wait "$STOPPER" 2>/dev/null; }
[ -n "$ERRP" ] && { kill "$ERRP" 2>/dev/null; wait "$ERRP" 2>/dev/null; }
[ -n "$DOWNP" ] && { kill "$DOWNP" 2>/dev/null; wait "$DOWNP" 2>/dev/null; }
[ -n "$SNAPW" ] && { kill "$SNAPW" 2>/dev/null; wait "$SNAPW" 2>/dev/null; }
kill -9 "$QP" 2>/dev/null; wait "$QP" 2>/dev/null
rm -f "$ISO" "$MON" "$MON.qmp"; [ -z "${VARSFILE:-}" ] && rm -f "$R/$TAG.vars"
[ -n "${SNAP_OUT:-}" ] && [ -f "$SNAP_OUT" ] && echo "boot: snapshot $SNAP_OUT"

[ -f "$LOG" ] || die "no serial log produced (qemu died early?)"
if [ -f "$STFLAG" ]; then
    echo "boot: stopped early by STOP_RX"
elif [ -f "$TOFLAG" ]; then
    echo "boot: watchdog fired after ${SECS}s"
else
    echo "boot: VM exited on its own"
fi
rm -f "$TOFLAG" "$STFLAG"
echo "log: $LOG"
echo "panics: $(panic_count "$LOG")"

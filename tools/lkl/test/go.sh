#!/bin/bash
# go.sh TAG SECS [SCRIPT] [FLAGS]: boot the test kernel in QEMU/KVM through the
# selfhost run.sh (with qemu's stderr kept); kurono.gui.script makes Kurono fetch
# SCRIPT (default t1.sh) from upsrv.py on the host (10.0.2.2:8093) and run it in
# a terminal. [lkltest] lines land in the serial log TAG.log. env: KERNEL, BASE
# (lklbase.img from mkdisk.sh for the partition tests), KEEP=1 keeps the run
# image in /mnt/sda4/kw/runs.
H=$(cd "$(dirname "$0")" && pwd)
RIG=${RIG:-/mnt/sda4/kw/lkl/rig}
mkdir -p "$RIG"
if [ ! -x "$RIG/run.sh" ]; then
  sed -e 's|>/dev/null 2>&1 &|>$W/$TAG.qerr 2>\&1 \&|' -e "s|^W=.*|W=$RIG|" \
      -e 's|\$(cat \$W/p1.sha)|$(cat $HOME/kw/scratch/selfhost/p1.sha)|' \
      -e 's|\${BASE:-\$W/base.img}|${BASE:-/mnt/sda4/kw/selfhost/base.img}|' \
      $HOME/kw/scratch/selfhost/run.sh > "$RIG/run.sh"
  chmod +x "$RIG/run.sh"
fi
KERNEL=${KERNEL:-$H/../../../build/kurono_base.elf} "$RIG/run.sh" "$1" "$2" "kurono.gui.script=http://10.0.2.2:8093/${3:-t1.sh} ${4:-}"

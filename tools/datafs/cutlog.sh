#!/bin/bash
# cutlog.sh WT [CUTS=200] [TAG] - power cuts with a disk that loses what was not flushed.
#
# powercut.sh kills qemu, and then every write the guest made is on the disk image. A real
# ssd may lose or reorder anything written after the last flush. Here one boot runs with
# qemu's blklogwrites (every write and flush recorded in order), and cutlog.py builds CUTS
# states such a disk could be in, repairs each with e2fsck and checks that everything a
# finished sync/fsync covered is there. Env: SECS=45, SEED=1, KEEP=1, EXTRA_FLAGS, MEM, SAVE=K (raw states for cutboot.sh).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: cutlog.sh WT [CUTS] [TAG]}; N=${2:-200}; TAG=${3:-cutlog}
W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; IMG=$P.img; SECS=${SECS:-45}; SEED=${SEED:-1}
export SAVE=${SAVE:-0}
need sgdisk e2fsck debugfs python3
PACK="$W/build/pack" DEVKIT=0 bash "$HERE/mkdisk.sh" "$IMG" nvme datafs > "${P}_mkdisk.log" 2>&1 || die "mkdisk failed, see ${P}_mkdisk.log"
extract_part "$IMG" KURONO-DATA "$P.base"
rm -rf "$P.serve"; mkdir -p "$P.serve" "$P.work"; rm -f "$P.work"/*
cp "$HERE/workloads/cutlog_write.sh" "$P.serve/"
rm -f "$P.wlog"; truncate -s 16G "$P.wlog"
read -r SRVPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"
trap 'kill $SRVPID 2>/dev/null' EXIT
BLKLOG="$P.wlog" bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}" "$IMG" "$SECS" \
  "kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/cutlog_write.sh ${EXTRA_FLAGS:-}" > "$P.boot" 2>&1
grep -a 'panics\|boot:' "$P.boot" | tail -2
echo "guest: $(grep -ac '\[cutlog\] SYNCED' "$P.log") sync rounds"
read -r A B <<< "$(part_extent "$IMG" KURONO-DATA)"
rc=0
python3 "$HERE/cutlog.py" "$P.base" "$P.wlog" "$A" "$B" "$N" 0 "$SEED" "$P.work" & X=$!
mkdir -p "$P.work2"; rm -f "$P.work2"/*
python3 "$HERE/cutlog.py" "$P.base" "$P.wlog" "$A" "$B" "$N" 1 "$SEED" "$P.work2" > "$P.tear" || rc=1
wait $X || rc=1; cat "$P.tear"
[ -n "${KEEP:-}" ] || rm -rf "$IMG" "$IMG".* "$P.wlog" "$P.serve"
exit $rc

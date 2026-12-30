#!/bin/bash
# stress.sh WT CASE [TAG] - e4stress (workloads/e4stress.c, static musl) on the data volume in kurono.
#   mix     6 workers, files, holes, links, renames, truncates, shared mappings; checked while it runs,
#           after a restart in kurono, and by the same program on linux (loop mount), e2fsck -fn clean
#   full    a 300 MB volume filled to the last block, then to the last inode, then used again
#   big     a 5 GB file (past 2 and 4 GB), read back after a restart
#   lowmem  mix and a 1 GB file with 512 MB of ram
# Env: SEED=1, OPS=10000, PROCS=6, SECS, EXTRA_FLAGS, KEEP=1.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: stress.sh WT mix|full|big|lowmem [TAG]}; CASE=${2:-mix}; TAG=${3:-stress_$CASE}
W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; SEED=${SEED:-1}; OPS=${OPS:-10000}; PROCS=${PROCS:-6}; FAILS=0; D=/home/user/st
check() { if [ "$2" -eq 0 ]; then echo "stress: PASS $1"; else echo "stress: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need musl-gcc sgdisk e2fsck
M=3072M; T=${SECS:-900}
case $CASE in
mix) MB=2048; RUN="run $D $SEED $OPS $PROCS;verify $D $PROCS"; AGAIN="verify $D $PROCS" ;;
full) MB=300; RUN="full /home/user/fu;inodes /home/user/in;run $D $SEED 3000 $PROCS;verify $D $PROCS"; AGAIN="verify $D $PROCS" ;;
big) MB=9000; RUN="big /home/user/big 5"; AGAIN="bigck /home/user/big 5"; T=${SECS:-900} ;;
lowmem) MB=3000; M=512M; RUN="run $D $SEED $OPS $PROCS;verify $D $PROCS;big /home/user/big 1"; AGAIN="verify $D $PROCS;bigck /home/user/big 1"; T=${SECS:-900} ;;
*) die "case?" ;;
esac
rm -rf "$P".*; mkdir -p "$P.serve"
musl-gcc -static -O2 -w -o "$P.serve/e4stress" "$HERE/workloads/e4stress.c" || die "build"
PACK="$W/build/pack" DEVKIT=0 DATA_MB=$MB bash "$HERE/mkdisk.sh" "$P.img" nvme datafs > "$P.mk" 2>&1 || die "mkdisk, see $P.mk"
read -r SRVPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"
trap 'kill $SRVPID 2>/dev/null' EXIT
script() {   # OUT CMDS
    printf '#!/busybox sh\nB=busybox\nsay() { while IFS= read -r l; do echo "[st] $l" > /dev/kmsg; done; }\n$B wget -q -O /home/user/e4stress http://10.0.2.2:%s/e4stress; $B chmod 755 /home/user/e4stress\n' "$PORT" > "$1"
    echo "$2" | tr ';' '\n' | while read -r c; do printf '{ /home/user/e4stress %s; echo "rc=$? : %s"; } 2>&1 | say\n' "$c" "$c"; done >> "$1"
    printf '$B sync; echo "[st] ALL DONE" > /dev/kmsg\n' >> "$1"
}
script "$P.serve/run.sh" "$RUN"; script "$P.serve/again.sh" "$AGAIN"
boot() {   # NAME: off when the workload is through
    DOWN_RX="\\[st\\] ALL DONE" MEM=$M bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_$1" "$P.img" "$T" "kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/$1.sh ${EXTRA_FLAGS:-}" > "${P}_$1.boot" 2>&1
    L=${P}_$1.log; grep -a '\[st\]' "$L" | sed 's/.*\[st\]/  [st]/' | cut -c1-200 | grep -v 'worker . files.*bad=0' | tail -${LINES_MAX:-14}
    [ "$(panic_count "$L")" = 0 ]; check "$1: no panic" $?
    grep -aq '\[st\] ALL DONE' "$L" && ! grep -aqE '\[st\] (e4s FAIL|rc=[1-9])' "$L"; check "$1: the workload" $?
    grep -aqE 'READ-ONLY|half way|commit FAILED' "$L"; [ $? = 1 ]; check "$1: the volume kept writing" $?
    grep -aq 'unmounted KURONO-DATA' "$L"; check "$1: clean shutdown" $?
    extract_part "$P.img" KURONO-DATA "$P.vol"; e2fsck -fn "$P.vol" > "$P.fsck" 2>&1; r=$?; [ $r = 0 ] || grep -v '^Pass\|^e2fsck' "$P.fsck" | head -8; check "$1: e2fsck -fn rc=$r" $r; }
boot run; boot again
mkdir -p "$P.mnt"; if mount -o loop,ro "$P.vol" "$P.mnt" 2>/dev/null; then
    echo "$AGAIN" | tr ';' '\n' | while read -r c; do "$P.serve/e4stress" $(echo "$c" | sed "s#/home#$P.mnt/home#") | tail -4; [ "${PIPESTATUS[0]}" = 0 ] || exit 1; done; check "linux reads the same" $?; umount "$P.mnt"
else echo "stress: SKIP linux mount (no loop devices here)"; fi
rm -rf "$P.mnt"; [ -n "${KEEP:-}" ] || rm -rf "$P.img" "$P".img.* "$P.vol" "$P.serve"
[ $FAILS = 0 ] && echo "stress: PASS all ($WT $CASE $TAG)" || echo "stress: FAIL $FAILS check(s) ($WT $CASE $TAG)"
[ $FAILS = 0 ]

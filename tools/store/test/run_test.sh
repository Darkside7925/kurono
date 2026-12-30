#!/bin/bash
# run_test.sh [TAG] [SECS] - the Store catalog self test in QEMU against a local mirror (never touches the real servers).
#   builds the fixtures (mkfixtures.py), starts mirror.py on 0.0.0.0:8099 (QEMU's user network reaches it as 10.0.2.2:8099),
#   boots this worktree's kernel with kurono.storetest=catalog and prints the [storetest] / [store] lines.
#   Run from inside the worktree after building (kbuild.sh).  PORT=8099 by default.
# the real-data run: REAL=1 run_test.sh  -> kurono.storetest=catreal, fetches from appstream.alpinelinux.org / deb.debian.org.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
W=$(git rev-parse --show-toplevel)
TAG=${1:-storecat}; SECS=${2:-240}; PORT=${PORT:-8099}
F=${STORE_TEST_DIR:-$HOME/kw/cat-data/fx}
python3 "$HERE/mkfixtures.py" "$F" "$PORT" >/dev/null || exit 1
python3 "$HERE/mirror.py" "$F" --port "$PORT" --log "$F/mirror.log" >"$F/mirror.out" 2>&1 &
MP=$!
trap 'kill $MP 2>/dev/null' EXIT
sleep 1
curl -s localhost:$PORT/ctl/state/base >/dev/null || { echo "mirror did not start"; exit 1; }
if [ "${REAL:-0}" = 1 ]; then FL="kurono.storetest=catreal"; STOP="\[storetest\] catalog (PASS|FAIL)"
else FL="kurono.storetest=catalog kurono.store.mirror=http://10.0.2.2:$PORT"; STOP="\[storetest\] catalog (PASS|FAIL)"; fi
export STOP_RX="$STOP"
cd "$W"
$HOME/kw/p7/ktest.sh "$TAG" "$SECS" "$FL" >/dev/null
L=$HOME/kw/runs/$(basename "$W")_$TAG.log
grep -aE "\[storetest\]|\[store\]" "$L" | sed 's/^\[[0-9 .]*\] //'
echo "panics: $(grep -acE 'RAWEXC|KERNEL PANIC' "$L")"
grep -aq "\[storetest\] catalog PASS" "$L"

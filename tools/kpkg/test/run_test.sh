#!/bin/bash
# run_test.sh [TAG] [SECS] - the whole repository self test in QEMU/KVM against a local mirror.
#   builds the test repository (signed with the TEST key), starts mirror.py on 127.0.0.1:8099, boots the kernel in
#   build/kurono_base.elf with kurono.kpkgtest=all (Kurono reaches the mirror as http://10.0.2.2:8099), and prints
#   the [kpkgtest] lines. Never touches kurono.satorut.com. Needs the selfhost rig (run.sh, base.img).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
R=$(cd "$HERE/../../.." && pwd)
TAG=${1:-kpkgt}; SECS=${2:-200}
W=${KPKG_TEST_DIR:-$HOME/kw/imggen/tmp/kpkg}
RIG=${KPKG_RIG:-$HOME/kw/scratch/selfhost}
PUB=$(cat $HOME/kpkg-signing/kpkg-TEST-ed25519.pub.hex)
mkdir -p "$W"
python3 "$HERE/mktestrepo.py" "$W/testrepo" >/dev/null || exit 1
python3 "$HERE/mirror.py" "$W/testrepo" --port 8099 --log "$W/mirror.log" >"$W/mirror.out" 2>&1 &
MP=$!
trap 'kill $MP 2>/dev/null' EXIT
sleep 1
curl -s localhost:8099/ctl/state/idx1 >/dev/null || { echo "mirror did not start"; exit 1; }
KERNEL=$R/build/kurono_base.elf "$RIG/run.sh" "$TAG" "$SECS" \
  "kurono.kpkgtest=all kurono.kpkg.repo=10.0.2.2:8099 kurono.kpkg.key=$PUB" >/dev/null
grep -a "\[kpkgtest\]" "$RIG/$TAG.log" | sed 's/^\[[0-9]*\] //'
grep -a -q "RESULT PASS" "$RIG/$TAG.log"

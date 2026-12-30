#!/bin/bash
# test_drvset.sh: the setup kernel's DRVSET.TAR carries the uvc container and
# accepts the required driver family list. Run from the worktree root.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT/src"
REQ="e1000e iwlwifi i915 i2chid uvc usbxhci sndhda"
rm -f ../build/.drvset_inputs
nice -n 19 make -j4 KURONO_REQUIRE_DRIVERS="$REQ" ../build/DRVSET.TAR >/dev/null
tar tf ../build/DRVSET.TAR | grep -qx 'KLDUVC.ELF'
echo "test_drvset: PASS KLDUVC.ELF in DRVSET.TAR"

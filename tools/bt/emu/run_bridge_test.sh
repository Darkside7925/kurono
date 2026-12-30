#!/bin/sh
# host check of src/drivers/usb_bridge.cpp with stub xhci.
set -e
H=$(cd "$(dirname "$0")/../../.." && pwd)
OUT=${BRIDGE_OUT:-$HOME/kw/runs/hwbt}/hwbt-bridge-test.$$
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT
cp "$H/src/drivers/usb_bridge.h" "$OUT/usb_bridge.h"
sed -i 's@#include "../kernel/types.h"@#include <cstdint>@' "$OUT/usb_bridge.h"
sed -e 's@#include "usb.h"@#include "stub_usb.h"@' \
    -e 's@#include "../kernel/kimage.h"@#include "stub_all.h"@' \
    -e 's@#include "../kernel/pmm.h"@@' \
    -e 's@#include "../linux/uaccess.h"@@' \
    -e 's@#include "../proc/spinlock.h"@@' \
    -e 's@#include "serial.h"@@' \
    -e 's@#include "timer.h"@@' \
    "$H/src/drivers/usb_bridge.cpp" > "$OUT/usb_bridge_impl.cpp"
g++ -std=c++17 -O1 -g -pthread -I"$OUT" -I"$H/tools/bt/emu/bridge_stub" -I"$H/tools/bt/emu" \
    "$OUT/usb_bridge_impl.cpp" "$H/tools/bt/emu/bridge_stub/stub_impl.cpp" "$H/tools/bt/emu/bridge_test.cpp" \
    -o "$OUT/bridge_test"
rc=0
for t in badcfg generation filling reap_claim control_stall control_recover control_retry open_release_leak release_teardown release_timeout release_cc11; do
    "$OUT/bridge_test" "$t" || rc=1
done
exit $rc

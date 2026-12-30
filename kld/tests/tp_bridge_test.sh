#!/bin/sh
# host test of the touchpad bridge (the real source, kernel includes dropped)
cd "$(dirname "$0")/.." || exit 2
T=$(mktemp -d)
grep -v '^#include <\|^#include "lx_' lx_emul/kimpl/lx_tp_bridge.c | sed "s|\"../../input/tp_logic.h\"|\"tp_logic.h\"|;s|\"../../input/tp_wire.h\"|\"tp_wire.h\"|" > $T/tp_bridge_body.c
cc -Wall -I$T -Itests -Iinput tests/tp_bridge_test.c input/tp_logic.c -o $T/t && $T/t
rc=$?
rm -rf $T
exit $rc

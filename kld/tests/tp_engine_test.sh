#!/bin/sh
# host test of tp_engine with finger tracks
cd "$(dirname "$0")/.." || exit 2
T=$(mktemp -d)
cc -Wall -Wextra -Iinput tests/tp_engine_test.c input/tp_engine.c -o $T/t && $T/t
rc=$?
rm -rf $T
exit $rc

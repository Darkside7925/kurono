#!/bin/sh
# vt_test.sh: host test of src/apps/vt.cpp
set -e
d=$(cd "$(dirname "$0")" && pwd); s="$d/../../src/apps"; o=$(mktemp -d)
g++ -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -I"$s" "$d/vt_test.cpp" "$s/vt.cpp" -o "$o/vt_test"
"$o/vt_test"; r=$?; rm -rf "$o"; exit $r

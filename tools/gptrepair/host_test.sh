#!/bin/bash
# host fault injection test for gpt_repair
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
out=${TMPDIR:-/tmp}/gptrepair_host_test
g++ -std=c++17 -O2 -Wall -Wextra -I "$root/src/system" "$here/host_test.cpp" "$root/src/system/gpt_repair.cpp" -o "$out" || exit 1
"$out"

#!/bin/bash
# Build and run the vDSO page test on the host. Nothing here needs the kernel,
# a VM or the network. Usage: run_vdso_test.sh [OUTDIR]
# OUTDIR gets the test binary, the raw pages and the readelf output
# (default: $HOME/kw/h-vdso).
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${1:-$HOME/kw/h-vdso}"
mkdir -p "$OUT" || exit 2

g++ -std=c++17 -O2 -Wall -Wextra -Werror -o "$OUT/vdso_test" "$HERE/vdso_test.cpp" || exit 2

echo "== new layout =="
"$OUT/vdso_test" --write "$OUT/vdso_page.bin"
new_rc=$?
echo "exit $new_rc"

echo
echo "== old layout (--old) =="
"$OUT/vdso_test" --old --write "$OUT/vdso_page_old.bin"
old_rc=$?
echo "exit $old_rc"

echo
echo "== readelf -aW vdso_page.bin =="
readelf -aW "$OUT/vdso_page.bin" > "$OUT/vdso_readelf.txt" 2>&1
echo "readelf exit $? (full output: $OUT/vdso_readelf.txt)"
grep -E 'VERSYM|VERDEF|VERSION|verdef|verdaux|Version|LINUX|linux-vdso|DYNAMIC|STRSZ|HASH|STRTAB|SYMTAB|NULL' "$OUT/vdso_readelf.txt"

[ "$new_rc" -eq 0 ] && [ "$old_rc" -eq 0 ]

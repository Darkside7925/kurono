#!/bin/sh
# pack_klkl.sh OUT: put a current klkl at OUT, built from source by build_lkl.sh
# in the LKL work tree (KURONO_LKL_DIR, else /mnt/sda4/kw/lkl or $HOME/kw/lkl).
# a first build fetches about 6 GB, so it is never started from make: run
# tools/lkl/build_lkl.sh once.
out=$1
here=$(cd "$(dirname "$0")" && pwd)
w=$KURONO_LKL_DIR
[ -n "$w" ] || for d in /mnt/sda4/kw/lkl $HOME/kw/lkl; do [ -d "$d/src/tools/lkl" ] && { w=$d; break; }; done
if [ -z "$w" ]; then echo "  klkl: ERROR: no LKL tree, run tools/lkl/build_lkl.sh once" >&2; rm -f "$out"; exit 1; fi
stamp="$w/out/klkl.src"
want=$(cat "$here/klkl.c" "$here/build_lkl.sh" "$here/kurono_lkl.config" "$here/../../src/linux/klkl_proto.h" "$here/../../src/kui/kui_launch_proto.h" | sha256sum | cut -c1-64)
if [ ! -x "$w/out/klkl" ] || [ "$(cat "$stamp" 2>/dev/null)" != "$want" ]; then
    echo "  klkl: building in $w"
    if bash "$here/build_lkl.sh" "$w" > "$w/build.log" 2>&1; then echo "$want" > "$stamp"
    else echo "  klkl: ERROR: build FAILED, see $w/build.log" >&2; rm -f "$out"; exit 1; fi
fi
mkdir -p "$(dirname "$out")"
cmp -s "$w/out/klkl" "$out" || cp "$w/out/klkl" "$out"

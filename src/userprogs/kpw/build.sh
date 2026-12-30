#!/bin/bash
# build.sh PIPEWIRE_SOURCE_DIR OUT: compiles libpipewire-0.3.so.0 against the official headers with musl.
set -e
here=$(cd "$(dirname "$0")" && pwd); PWS=$1; OUT=$2; mkdir -p "$OUT/inc/pipewire"
sed -e 's/@PIPEWIRE_API_VERSION@/0.3/; s/@PIPEWIRE_VERSION_MAJOR@/1/; s/@PIPEWIRE_VERSION_MINOR@/4/; s/@PIPEWIRE_VERSION_MICRO@/9/' "$PWS/src/pipewire/version.h.in" > "$OUT/inc/pipewire/version.h"
CF="-O2 -g -fPIC -std=gnu11 -fvisibility=hidden -Wall -Wextra -Wno-missing-field-initializers -Wno-unused-parameter -I$OUT/inc -I$PWS/src -I$PWS/spa/include"
musl-gcc $CF -c "$here/kpw.c" -o "$OUT/kpw.o"
if [ "$3" = stubs ]; then
  nm -D --defined-only /usr/lib/x86_64-linux-gnu/libpipewire-0.3.so.0 | awk '$2=="T"{print $3}' | sort > "$OUT/all.txt"
  nm --defined-only "$OUT/kpw.o" | awk '{print $3}' | sort > "$OUT/ours.txt"
  python3 -I "$here/gen_stubs.py" "$PWS" "$OUT/all.txt" "$OUT/ours.txt" > "$here/kpw_stubs.c"
fi
musl-gcc $CF -c "$here/kpw_stubs.c" -o "$OUT/kpw_stubs.o"
musl-gcc -shared -Wl,-soname,libpipewire-0.3.so.0 -Wl,-z,defs -Wl,--build-id=none -o "$OUT/libpipewire-0.3.so.0.full" "$OUT/kpw.o" "$OUT/kpw_stubs.o"
strip -o "$OUT/libpipewire-0.3.so.0" "$OUT/libpipewire-0.3.so.0.full"
ls -l "$OUT/libpipewire-0.3.so.0"; readelf -d "$OUT/libpipewire-0.3.so.0" | grep NEEDED

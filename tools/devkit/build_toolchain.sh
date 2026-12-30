#!/bin/bash
# build_toolchain.sh - the devkit's static native gcc/binutils (musl-cross-make, NATIVE=1).
# musl-cross-make's NATIVE build needs a matching cross compiler on PATH, so this builds
# the cross toolchain first, then the native one with it. tools/devkit/musl-cross-make.config.mak
# is the config.mak used (gcc 14.3.0, binutils 2.44, musl 1.2.6, linux 6.15.7 headers, c/c++).
set -e
W=${W:-$HOME/kw/devkit/work}
mkdir -p $W && cd $W
[ -d mcm ] || git clone https://github.com/richfelker/musl-cross-make mcm
cp "$(dirname "$0")/musl-cross-make.config.mak" mcm/config.mak
cd mcm
make -j$(nproc) OUTPUT=$W/cross install > $W/mcm_cross.log 2>&1
rm -rf build
PATH=$W/cross/bin:$PATH make -j$(nproc) NATIVE=1 OUTPUT=$W/toolchain install > $W/mcm_native.log 2>&1
echo "native toolchain in $W/toolchain"

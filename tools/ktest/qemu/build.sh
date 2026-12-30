#!/bin/bash
# build.sh [QEMU-TARBALL] : the test QEMU in $HOME/kw/qemu-fast, from Debian's or upstream's 10.0.13 source.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=${1:-$HOME/kw/qemu-src/qemu-10.0.13.tar.xz}
mkdir -p $HOME/kw/qemu-fast && cd $HOME/kw/qemu-fast
[ -d qemu-10.0.13 ] || tar xf "$SRC"
cd qemu-10.0.13
[ -f hw/nvme/ctrl.c.orig ] || cp hw/nvme/ctrl.c hw/nvme/ctrl.c.orig
cp hw/nvme/ctrl.c.orig hw/nvme/ctrl.c
python3 "$HERE/qemu_patch.py" .
mkdir -p build && cd build
[ -f build.ninja ] || CC="ccache gcc" ../configure --target-list=x86_64-softmmu --disable-docs --disable-werror --without-default-features --enable-kvm --enable-slirp --enable-tcg --enable-pixman
nice ninja -j"${JOBS:-4}" qemu-system-x86_64

#!/bin/sh
# builds tools/ownlinux/bin/kunzstd (committed, so a tree without libzstd.a
# still has it): static musl + the host's libzstd.a decoder.
set -e
here=$(cd "$(dirname "$0")" && pwd)
LIB=${LIBZSTD:-/usr/lib/x86_64-linux-gnu/libzstd.a}
INC=$(mktemp -d)
cp /usr/include/zstd.h /usr/include/zstd_errors.h "$INC/"
mkdir -p "$here/bin"
musl-gcc -static -Os -s -I"$INC" -o "$here/bin/kunzstd" "$here/kunzstd.c" "$LIB"
rm -rf "$INC"
ls -l "$here/bin/kunzstd"
# end

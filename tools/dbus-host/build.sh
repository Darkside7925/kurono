#!/bin/bash
# build the host harness of the in-kernel session bus. usage: build.sh OUTDIR
set -e
cd "$(dirname "$0")/../.."
O=${1:?outdir}; mkdir -p "$O"
CXX=${CXX:-c++}
S="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
K="-std=c++17 -ffreestanding -fno-exceptions -fno-rtti -fno-builtin -g -O1 $S -Isrc -w"
$CXX $K -c src/system/dbus_server.cpp    -o "$O/dbus_server.o" &
$CXX $K -c src/system/systemd_compat.cpp -o "$O/systemd_compat.o" &
$CXX $K -c tools/dbus-host/stubs.cpp     -o "$O/stubs.o" &
$CXX -std=c++17 -g -O1 $S -Wall -c tools/dbus-host/main.cpp -o "$O/main.o" &
for j in $(jobs -p); do wait $j; done
$CXX $S "$O"/{dbus_server,systemd_compat,stubs,main}.o -o "$O/dbus-host"

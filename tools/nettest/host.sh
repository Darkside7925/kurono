#!/bin/sh
# host tests and fuzzers for the real src/net files
cd "$(dirname "$0")/../.." || exit 1
o=$(mktemp -d)
F="-std=gnu++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -w -Isrc"
g++ $F -c src/net/tcpip.cpp -o "$o/tcpip.o" && g++ $F tools/nettest/tcp_host.cpp "$o/tcpip.o" -o "$o/t" && ASAN_OPTIONS=detect_leaks=0 "$o/t"
rc=$?
[ $rc = 0 ] && { g++ $F -c src/net/dhcp.cpp -o "$o/dhcp.o" && g++ $F tools/nettest/dhcp_host.cpp "$o/dhcp.o" -o "$o/d" && ASAN_OPTIONS=detect_leaks=0 "$o/d"; rc=$?; }
[ $rc = 0 ] && { g++ $F tools/nettest/wpa_host.cpp src/net/ieee80211.cpp src/net/wifi_crypto.cpp -o "$o/w" && ASAN_OPTIONS=detect_leaks=0 "$o/w"; rc=$?; }
rm -rf "$o"; exit $rc

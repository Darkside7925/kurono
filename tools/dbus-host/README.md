# dbus-host

Runs the real in-kernel session bus (`src/system/dbus_server.cpp` and
`systemd_compat.cpp`) as a normal process, so the protocol can be tested without
booting. Works on Linux and macOS with clang or gcc and python3.

```
tools/dbus-host/build.sh OUT                       # ASAN + UBSAN build
python3 tools/dbus-host/check.py OUT/dbus-host     # 33 checks, strict message parser
OUT/dbus-host --fuzz SEED 20000                    # broken lengths, random bytes, odd splits
OUT/dbus-host /tmp/bus                             # serve it for any other client
```

#!/bin/sh
# build btemu against a bluez source tree (apt-get source bluez, 5.82).
# needs libusbredirparser-dev libglib2.0-dev.  usage: build.sh BLUEZ_DIR OUT
set -e
H=$(cd "$(dirname "$0")" && pwd)
OUT=$(realpath -m "$2")
cd "$1"
if patch -p1 -N --dry-run -s -d "$1" < "$H/le_legacy.patch" >/dev/null 2>&1; then
  patch -p1 -N -s -d "$1" < "$H/le_legacy.patch"
fi
echo '#define VERSION "5.82"' > config.h
mkdir -p inc && ln -sfn ../lib inc/bluetooth
gcc -O1 -g -w -I. -Ilib -Iinc -include config.h $(pkg-config --cflags glib-2.0 libusbredirparser-0.5) \
  "$H/btemu.c" emulator/btdev.c emulator/bthost.c emulator/smp.c \
  src/shared/util.c src/shared/mainloop.c src/shared/mainloop-notify.c src/shared/io-mainloop.c \
  src/shared/timeout-mainloop.c src/shared/queue.c src/shared/ad.c lib/uuid.c src/shared/ecc.c \
  src/shared/crypto.c lib/bluetooth.c -o "$OUT" $(pkg-config --libs libusbredirparser-0.5 glib-2.0)

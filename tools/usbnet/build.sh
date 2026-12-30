#!/bin/sh
# builds usbnet_emu; needs libusbredirparser-dev.
cc -O2 -Wall "$(dirname "$0")/emu.c" -o "${1:-usbnet_emu}" -lusbredirparser

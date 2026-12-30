#!/bin/sh
# builds the scripted uvc camera; needs libusbredirparser-dev
cc -O2 -Wall "$(dirname "$0")/uvc_emul.c" -o "${1:-uvc_emul}" -lusbredirparser

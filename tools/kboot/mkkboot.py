#!/usr/bin/env python3
# writes an empty KBOOT.CFG (512 bytes, magic 'KBOT', version 1, fnv-1a 32 seal
# at 508; layout in src/system/bootcfg.h) so recovery and A/B updates work
# from the first boot of an image. usage: mkkboot.py OUT [flags]:
# flags are kernel words for the first start only (bit 5, oneshot[]).
import struct, sys
b = bytearray(512)
struct.pack_into('<IHH', b, 0, 0x544F424B, 1, 0)
once = ' '.join(sys.argv[2:]).encode()
if once:
    assert len(once) < 256
    struct.pack_into('<I', b, 12, 32)
    b[192:192 + len(once)] = once
h = 2166136261
for x in b[:508]:
    h ^= x
    h = (h * 16777619) & 0xffffffff
struct.pack_into('<I', b, 508, h)
open(sys.argv[1], 'wb').write(b)
# end

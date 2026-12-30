#!/usr/bin/env python3
# find the Wayland dma-buf test pattern in a QEMU screendump. The client (kld/tests/dri_app.c, the
# dma-buf test) fills a 320x240 buffer with 8 vertical bars of 40 px (white, yellow, cyan, green,
# magenta, red, blue, black) and a 16x16 one-pixel checkerboard at (64,64). The window can be anywhere
# on the desktop, so the pattern is searched for, not assumed at a location. usage:
import sys

BARS = [(255,255,255),(255,255,0),(0,255,255),(0,255,0),
        (255,0,255),(255,0,0),(0,0,255),(0,0,0)]
BARW = 40
W_PAT, H_PAT = 320, 240

def main():
    if len(sys.argv) != 2:
        print('usage: find_wl_bars.py <ppm>')
        return 2
    with open(sys.argv[1], 'rb') as f:
        if f.readline().strip() != b'P6':
            print('pattern NOT found: not a P6 PPM')
            return 1
        dims = f.readline().split()
        maxv = int(f.readline())
        w, h = int(dims[0]), int(dims[1])
        data = f.read()
    if maxv != 255 or len(data) != w * h * 3:
        print('pattern NOT found: bad PPM')
        return 1

    white = BARS[0]
    for y in range(0, h - H_PAT):
        rowoff = y * w * 3
        for x in range(0, w - W_PAT):
            o = rowoff + x * 3
            if (data[o], data[o+1], data[o+2]) != white:
                continue
            # the 8 bar colours at y and near the bottom of the window
            ok = True
            for yy in (y, y + H_PAT - 1):
                base = yy * w * 3
                for k in range(1, 8):
                    oo = base + (x + k * BARW) * 3
                    if (data[oo], data[oo+1], data[oo+2]) != BARS[k]:
                        ok = False
                        break
                if not ok:
                    break
            if not ok:
                continue
            # the checkerboard at (64,64): 4 samples of each parity
            for (i, j) in ((0, 0), (1, 0), (0, 1), (1, 1), (8, 8), (9, 8)):
                oo = (y + 64 + j) * w * 3 + (x + 64 + i) * 3
                want = white if ((i ^ j) & 1) else BARS[7]
                if (data[oo], data[oo+1], data[oo+2]) != want:
                    ok = False
                    break
            if ok:
                print('pattern found at %d,%d' % (x, y))
                return 0
    print('pattern NOT found (%dx%d)' % (w, h))
    return 1

if __name__ == '__main__':
    sys.exit(main())

# end

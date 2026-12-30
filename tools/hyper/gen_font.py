#!/usr/bin/env python3
# src/hyper/ask_font.h: the letters of the hypervisor's tiles, 32..126, drawn from the Inter
# files kurono ships, four bits a pixel, twice the size in points. usage: gen_font.py > ask_font.h
import os
from PIL import Image, ImageDraw, ImageFont
here = os.path.dirname(os.path.abspath(__file__)) + '/../../src/assets/fonts/'
print('#pragma once\n#include <stdint.h>\n// made by tools/hyper/gen_font.py from Inter (OFL), do not edit.')
print('struct HvGlyph { uint32_t at; uint8_t w, h, adv; int8_t x, y; };')
print('struct HvFont { const HvGlyph* g; const uint8_t* bits; uint8_t base; };')
names = []
for tag, file, px in (('small', 'Inter-Regular.otf', 34), ('mid', 'Inter-SemiBold.otf', 46), ('big', 'Inter-SemiBold.otf', 66), ('p18', 'Inter-SemiBold.otf', 36), ('p14', 'Inter-Regular.otf', 28),
                      ('p14b', 'Inter-SemiBold.otf', 28), ('p13', 'Inter-Regular.otf', 26), ('p12b', 'Inter-SemiBold.otf', 25), ('p12', 'Inter-Regular.otf', 24)):
    f = ImageFont.truetype(here + file, px)
    up, _ = f.getmetrics()
    bits, rows = bytearray(), []
    for c in map(chr, range(32, 127)):
        x0, y0, x1, y1 = f.getbbox(c, anchor='ls')
        w, h = max(0, x1 - x0), max(0, y1 - y0)
        im = Image.new('L', (max(w, 1), max(h, 1)))
        ImageDraw.Draw(im).text((-x0, -y0), c, 255, font=f, anchor='ls')
        rows.append('{%d,%d,%d,%d,%d,%d}' % (len(bits), w, h, round(f.getlength(c)), x0, y0))
        for y in range(h):
            v = [(im.getpixel((x, y)) * 15 + 127) // 255 for x in range(w)] + [0]
            bits += bytes(v[i] | v[i + 1] << 4 for i in range(0, w, 2))
    print('static const HvGlyph hv_g_%s[] = {%s};' % (tag, ','.join(rows)))
    print('static const uint8_t hv_p_%s[] = {%s};' % (tag, ','.join(map(str, bits))))
    names.append('{hv_g_%s,hv_p_%s,%d}' % (tag, tag, up))
print('static const HvFont hv_fonts[9] = {%s};' % ','.join(names))

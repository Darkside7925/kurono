#!/usr/bin/env python3
# make_font.py LETTERS_DIR FACE : the drafted type as a grey atlas, font.bin (one json line,
# then the zlib packed picture). needs numpy and pillow; only after a change of the font.
import json, os, sys, zlib, numpy as np
sys.path.insert(0, sys.argv[1]); import letters as T
f = T.FACES[int(sys.argv[2]) - 1]; E = 48; glyphs = []; cells = []; x = y = row = 0; W = 1024
for c in map(chr, range(32, 127)):
    if c == ' ': glyphs.append([32, 0, 0, round(f.space * E / 1000 * 16), 0, 0, 0, 0]); continue
    try: ps, off, adv = f.polys(c); m, ox, up = T.mask(f, c, E)
    except Exception as e: print('no', c, e); continue
    m = np.round(m * 255).astype(np.uint8); ys, xs = np.where(m > 2)
    if not len(ys): print('empty', c); continue
    y0, y1, x0, x1 = ys.min(), ys.max() + 1, xs.min(), xs.max() + 1; g = m[y0:y1, x0:x1]
    if x + g.shape[1] + 1 > W: x, y, row = 0, y + row + 1, 0
    glyphs.append([ord(c), int(round(x0 - ox)), int(round(up - y0)), round(adv * E / 1000 * 16), x, y, g.shape[1], g.shape[0]]); cells.append((x, y, g)); x += g.shape[1] + 1; row = max(row, g.shape[0])
H = y + row + 1; a = np.zeros((H, W), np.uint8)
for x, y, g in cells: a[y:y + g.shape[0], x:x + g.shape[1]] = g
head = json.dumps(dict(size=E, up=round(E * .80), w=W, h=H, glyphs=glyphs), separators=(',', ':')).encode()
open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'font.bin'), 'wb').write(head + b'\n' + zlib.compress(a.tobytes(), 9)); print(len(glyphs), 'letters', a.shape)

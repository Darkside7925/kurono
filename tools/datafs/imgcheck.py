#!/usr/bin/env python3
# imgcheck.py PNG RGB_R RGB_G RGB_B [MIN_FRAC] [MAX_UNIFORM_FRAC]
# Checks a screenshot for painting: prints "IMGCHECK: PASS|FAIL ..." with the
# fraction of pixels near the given colour (the page's background) and the
# fraction that is the single most common colour (a blank/uniform screen fails).
import sys
from PIL import Image

path = sys.argv[1]
tr, tg, tb = int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
min_frac = float(sys.argv[5]) if len(sys.argv) > 5 else 0.05
max_uniform = float(sys.argv[6]) if len(sys.argv) > 6 else 0.98

im = Image.open(path).convert("RGB")
im.thumbnail((480, 270))
w, h = im.size
px = list(im.getdata())
n = len(px)
if n == 0:
    print("IMGCHECK: FAIL empty image")
    sys.exit(1)

near = 0
counts = {}
for (r, g, b) in px:
    if abs(r - tr) <= 24 and abs(g - tg) <= 24 and abs(b - tb) <= 24:
        near += 1
    key = (r >> 3, g >> 3, b >> 3)
    counts[key] = counts.get(key, 0) + 1
top = max(counts.values())
near_frac = near / n
uniform_frac = top / n
ok = (near_frac >= min_frac) and (uniform_frac <= max_uniform)
print("IMGCHECK: %s %s %dx%d target=%d,%d,%d near=%.3f uniform=%.3f"
      % ("PASS" if ok else "FAIL", path, w, h, tr, tg, tb, near_frac, uniform_frac))
sys.exit(0 if ok else 1)

#!/usr/bin/env python3
# an.py cap.wav : find tone segments (440 Hz), report duration, freq, gaps, clicks
import sys, wave, numpy as np
d = open(sys.argv[1],'rb').read()
import struct
ch, r = struct.unpack('<HI', d[22:28])
raw = np.frombuffer(d[44:len(d)-((len(d)-44)%2)], dtype='<i2').astype(np.float64)
x = raw.reshape(-1, ch)[:, 0] / 32768.0
n = len(x)
print(f"file: {n/r:.2f}s rate {r} ch {ch}")
# energy per 5 ms window
win = int(r * 0.005)
e = np.array([np.abs(x[i:i+win]).max() for i in range(0, n - win, win)])
on = e > 0.02
# segments of sound separated by > 400 ms silence
segs = []; i = 0; m = len(on)
while i < m:
    if on[i]:
        j = i; last = i
        while j < m and (j - last) * 0.005 < 0.4:
            if on[j]: last = j
            j += 1
        segs.append((i, last + 1)); i = last + 1
    else:
        i += 1
for (a, b) in segs:
    s = x[a*win:b*win]
    dur = len(s) / r
    if dur < 1: continue
    # inner part for freq
    inner = s[int(r*0.3):-int(r*0.3)]
    # zero crossing frequency (rising)
    zc = np.where((inner[:-1] < 0) & (inner[1:] >= 0))[0]
    f = (len(zc) - 1) / ((zc[-1] - zc[0]) / r) if len(zc) > 2 else 0
    # dropouts: 5ms windows inside the segment with peak < 0.5*typical
    ee = e[a:b]
    typ = np.median(ee)
    drop = np.where(ee < typ * 0.5)[0]
    # skip fade edges (first/last 60 ms)
    drop = [d for d in drop if 12 < d < len(ee) - 12]
    # clicks: sample-to-sample step bigger than ideal sine step * 1.5
    d = np.abs(np.diff(inner))
    ideal = 2 * np.pi * 440 / r * typ
    clicks = np.where(d > ideal * 1.6)[0]
    # group clicks within 1 ms
    cg = []
    for c in clicks:
        if not cg or c - cg[-1] > r // 1000: cg.append(c)
    print(f"seg t={a*win/r:7.2f}s dur={dur:6.2f}s f={f:8.3f}Hz peak={typ:.3f} dropout_windows={len(drop)} clicks={len(cg)}")
    if drop:
        # report runs
        runs = []; st = drop[0]; pv = drop[0]
        for q in drop[1:]:
            if q != pv + 1: runs.append((st, pv)); st = q
            pv = q
        runs.append((st, pv))
        print("   dropout runs (t_in_seg s, ms):", [(round(p*0.005, 3), (q-p+1)*5) for p, q in runs][:12])
    if cg:
        print("   click times in seg (s):", [round((c + int(r*0.3)) / r, 3) for c in cg[:12]])

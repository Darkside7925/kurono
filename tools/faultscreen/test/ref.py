#!/usr/bin/env python3
# ref.py PLAYER.PY SCENE_DIR FRAMES_DIR script OUT : writes run*.txt for play.cpp, its pictures go to OUT.
# ref.py PLAYER.PY SCENE_DIR FRAMES_DIR check  : draws the same moments with the artist's own
# player in floating point and compares. needs numpy and pillow.
import importlib.util, sys, numpy as np
from PIL import Image
player, scene, frames, what = sys.argv[1:5]
# runs of (time in ms, what happens). a word alone = keep a picture of this moment
RUNS = [
    [(3000, 'calm'), (7050, 'flicker')],
    [(8000, dict(sel=1)), (8100, 'move'), (8120, dict(sel=2)), (8200, 'fast'), (9000, dict(state='what')), (9180, 'what-early'), (9550, 'what-mid'), (11500, 'what-late'), (11600, dict(state='calm')), (11700, 'what-back')],
    [(8000, dict(sel=1)), (8200, dict(sel=2)), (8400, dict(sel=3)), (9000, dict(state='shutdown')), (9150, 'off-early'), (10200, 'off'), (11000, 'off-late'), (11800, 'black')],
    [(8000, dict(state='restore')), (8300, 'restore-early'), (8400, dict(state='calm')), (8500, 'escape'), (9500, dict(state='restore')), (10700, 'restore'), (12200, 'end')],
    [(8000, dict(sel=1)), (9000, dict(state='rebuild')), (9500, 'intro'), (13000, dict(n=1)), (13150, 'lamp'), (15000, 'breath'), (15500, dict(n=2)), (17000, dict(n=3)), (17200, 'lamp3')],
]
import json; STEPS = json.load(open(scene + '/scene.json'))['rebuild']['steps']
if what == 'script':
    for i, run in enumerate(RUNS):
        f = open(f'{frames}/run{i}.txt', 'w', newline='\n'); sel = 0; act = 'calm'
        for t, e in run:
            if isinstance(e, str): print(f'frame {sys.argv[5]}/{e}.ppm 2560 1600 4 {t}', file=f)
            elif 'sel' in e: print(f"key {'down' if e['sel'] > sel else 'up'} {t}", file=f); sel = e['sel']
            elif 'n' in e: print(f'progress {4096 * e["n"] // (len(STEPS) + 1) + 1} {t}', file=f)
            else: print(f"key {'back' if e['state'] == 'calm' else 'enter'} {t}", file=f)
    sys.exit()
spec = importlib.util.spec_from_file_location('artist', player); A = importlib.util.module_from_spec(spec); spec.loader.exec_module(A)
sc = A.Scene('x', scene); bad = 0
for run in RUNS:
    L = A.Live(sc); now = 0
    for t, e in run:
        while now < t: d = min(5, t - now); now += d; L.step(d / 1000)
        if not isinstance(e, str): L.change(**e); continue
        r = sc.draw(L.v, L.clock, dither=False, pos=L.pos).astype(float); g = np.asarray(Image.open(f'{frames}/{e}.ppm'), float); d = np.abs(g - r); far = (d.max(2) > 3).mean(); ok = d.mean() < 1 and far < .003; bad += not ok
        print(f"{'ok  ' if ok else 'BAD '}{e:14} mean {d.mean():.3f} max {d.max():.0f} further than 3: {far * 100:.3f} %")
        Image.fromarray(np.hstack([g[::2, ::2], r[::2, ::2]]).astype(np.uint8)).save(f'{frames}/{e}.png')
sys.exit(bad > 0)

#!/usr/bin/env python3
# sample.py DIR : a made-up place in the artist's format, with everything the format has.
# needs numpy and pillow.
import json, os, sys, numpy as np
from PIL import Image
D = sys.argv[1]; os.makedirs(D, exist_ok=True); W, H = 1280, 800; rng = np.random.default_rng(1)
y, x = np.mgrid[0:H, 0:W].astype(np.float32); E7 = np.exp(7) - 1
def save(n, a, m, q=92): Image.fromarray(np.clip(np.log(np.clip(a / m, 0, 1) * E7 + 1) / 7 * 255 + .5, 0, 255).astype(np.uint8)).save(f'{D}/{n}', quality=q, subsampling=2)
C = lambda *c: np.float32(c)
def spot(cx, cy, r): return 1 / (1 + ((x - cx) ** 2 + (y - cy) ** 2) / r ** 2)
wall = 1 + .15 * np.sin(x / 9) * np.sin(y / 7)
save('rest.jpg', (.02 + .03 * y / H * wall)[..., None] * C(.7, .8, 1.3), 2); save('lamp.jpg', (3 * spot(980, 220, 60) ** 1.5 * wall + 12 * spot(980, 220, 6) ** 2)[..., None] * C(1, .8, .5), 14)
layers = [dict(name='rest', file='rest.jpg', max=2), dict(name='lamp', file='lamp.jpg', max=14)]
for i in range(4):
    a = np.zeros((60, 300, 3), np.float32); a[18:42, 10:40 + 60 * (i + 1)] = C(1.2, .9, .6); save(f'sel{i+1}.jpg', a, 2); layers.append(dict(name=f'sel{i+1}', file=f'sel{i+1}.jpg', max=2, rect=[80, 420 + 80 * i, 300, 60]))
f = np.zeros((2 * 200, 4 * 160, 3), np.float32)
for i in range(8): r, c = divmod(i, 4); f[r * 200 + 10:r * 200 + 190, c * 160 + 5:c * 160 + 25 + i * 18] = C(.3, .5, .9)
save('door.jpg', f, 1)
f = np.zeros((2 * 100, 3 * 160, 3), np.float32)
for i in range(6): r, c = divmod(i, 3); f[r * 100:r * 100 + 100, c * 160:c * 160 + 160] = (.3 + .2 * np.sin(x[:100, :160] / 9 + y[:100, :160] / 5 + i * np.pi / 3))[..., None] * C(.5, 1, .8)
save('ripple.jpg', f, 1)
Image.fromarray(np.clip((60 - np.hypot(x[:100, :120] - 60, y[:100, :120] - 50)) * 12, 0, 255).astype(np.uint8)).save(f'{D}/matte.jpg', quality=95)
g = np.zeros((3 * 100, 120, 3), np.uint8)
for i in range(3): g[i * 100:i * 100 + 100, :, 1] = 90 + 30 * np.sin(x[:100, :120] / 8 + i * 2.1); g[i * 100:i * 100 + 100, :, 2] = 60
Image.fromarray(g).save(f'{D}/wind.jpg', quality=92, subsampling=2)
d = 128 + 14 * rng.standard_normal((1600, 2560)); d[300:340, 200:900] = 200; Image.fromarray(np.clip(d, 0, 255).astype(np.uint8)).save(f'{D}/detail.jpg', quality=88)
d = 128 + 30 * np.sin(np.arange(600) / 5) * np.ones((640, 1)); Image.fromarray(np.clip(d, 0, 255).astype(np.uint8)).save(f'{D}/letters.jpg', quality=88)
z = [0, 0, 0]; o = [1, 1, 1]; cool = lambda t0: [[0, *o], [t0, *o], [t0 + .3, .5, .3, .15], [t0 + .9, *z]]
sel = [dict(name=n, layers={f'sel{i+1}': dict(on=o, off=[.15, .12, .10])}) for i, n in enumerate(('Restore', 'Rebuild', 'What happened', 'Shut down'))]
json.dump(dict(format=1, place='sample', state='draft', size=[2560, 1600], develop=dict(shadow=.5, tint=[.80, .94, 1.70], lift=[.0040, .0046, .0084]),
    layers=layers, strips=[dict(name='door', file='door.jpg', max=1, rect=[600, 400, 160, 200], count=8, cols=4), dict(name='ripple', file='ripple.jpg', max=1, rect=[300, 600, 160, 100], count=6, cols=3, loop=True)], detail='detail.jpg', detail_with=[dict(file='letters.jpg', rect=[160, 848, 600, 640], **{'with': ['sel1', 'sel2']})],
    idle=dict(blend_in=.25, text=dict(rect=[200, 1500, 1400, 60], size=40, color=[.8, .75, .7]), gains=dict(rest=o, lamp=o), strips=dict(door=[0, 1], ripple=[2, 1]),
        loop=dict(period=6, tracks=dict(lamp=[[0, .97, .97, .97], [1.0, .95, .95, .95], [1.05, .45, .40, .35], [1.3, .96, .95, .94], [6, .97, .97, .97]]), strips=dict(ripple=[[0, 1], [3, .8], [6, 1]])),
        film=dict(file='wind.jpg', rect=[1000, 500, 120, 100], count=3, cols=1, period=3, feather=40, dim='lamp', share=.5, matte='matte.jpg')),
    select=dict(rise=[[0, 0], [.08, .6], [.2, 1]], fall=[[0, 0], [.1, .3], [.26, 1]], items=sel),
    restore=dict(duration=2.6, blend_in=.25, tracks=dict(lamp=[[0, *o], [2.0, 3, 3, 3]]), strips=dict(door=[[0, 0, 1], [1.8, 7, 1]], ripple=[[0, 2, 1], [.5, 9, 1.4], [2, 1, 1]]), flood=[[0, .9, .85, .8, 0], [1.2, .9, .85, .8, 0], [2.4, .9, .85, .8, 1]], end=[.9, .85, .8], plain={}),
    rebuild=dict(intro=dict(duration=.8, tracks=dict(lamp=cool(0), sel2=cool(.2), rest=[[0, *o], [.8, .3, .3, .3]])), steps=[dict(strips=dict(ripple=[[0, 8, .2 + .2 * i], [.6, 8, .4 + .2 * i]]), tracks={'rest': [[0, .3 + .1 * i] + [.3 + .1 * i] * 2, [.6, .4 + .1 * i] + [.4 + .1 * i] * 2], f'sel{i+1}': [[0, *z], [.05, .8, .7, .6], [.12, .1, .1, .1], [.3, *o]]}) for i in range(4)],
        breath=dict(low=.06, depth=.10, period=2.4), outro=dict(duration=1.2, tracks={f'sel{i+1}': [[0, *o]] for i in range(4)}, flood=[[0, .9, .85, .8, 0], [1.2, .9, .85, .8, 1]]), plain={}),
    what=dict(duration=1.2, tracks=dict(rest=[[0, *o], [.8, .4, .4, .4]], lamp=[[0, *o], [.8, .35, .3, .2]]), text=dict(rect=[200, 500, 1000, 700], size=44, color=[.85, .8, .72], **{'from': .7}, lines=8), plain={}),
    shutdown=dict(duration=2.6, tracks=dict(lamp=cool(.1), sel4=cool(1.2), rest=[[0, *o], [1.2, *o], [2.4, *z]]), flood=[[0, 0, 0, 0, 0], [2.0, 0, 0, 0, 0], [2.6, 0, 0, 0, 1]], plain={})),
    open(f'{D}/scene.json', 'w'), indent=1)

#!/usr/bin/env python3
# pack.py FOLDER OUT.KFS : one place of the fault screens (scene.json and its jpegs, see
# src/faultscreen/format.h) into the one file the player reads. only the standard library; the
# jpegs go through kfspic, built here with g++ on first use, so the player needs no jpeg.
import hashlib, json, math, os, struct, subprocess, sys, tempfile, zlib
ONE, SHARE, LOG, LOG_ONE, LAYERS, STRIPS = 4096, 20, 5632, 3584, 16, 4
STRIP = LAYERS * 3; FILM = STRIP + STRIPS * 2; FLOOD = FILM + 1; TEXT = FLOOD + 4; CHANNELS = TEXT + 1
def ms(t): return int(round(t * 1000))
def one(v): return int(round(v * ONE))

HERE = os.path.dirname(os.path.abspath(__file__)); TMP = tempfile.mkdtemp()
def picture(path, w, h, ch, count=1, cols=1):
    tool = os.path.join(TMP, 'kfspic')
    if not os.path.exists(tool): subprocess.run(['g++', '-std=c++17', '-O2', '-o', tool, HERE + '/kfspic.cpp', HERE + '/jpeg.cpp', HERE + '/../../src/faultscreen/pic.cpp'], check=True)
    subprocess.run([tool, path, TMP + '/p'] + ([str(count), str(cols)] if count > 1 else []), check=True); d = open(TMP + '/p', 'rb').read(); size = struct.unpack('<3H', d[:6])
    assert size == (w, h, ch), f'{path} is {size}, scene.json says {(w, h, ch)}'
    print(f'  {os.path.basename(path)}: {len(d) / 1e6:.2f} mb'); return d[8:]

class Out:
    def __init__(s): s.b = bytearray()
    def add(s, d):
        while len(s.b) & 15: s.b.append(0)
        o = len(s.b); s.b += d; return o

def curves(dev):
    # the index of a table is the size of the light: 8 bits after the leading one. each entry is worked out for the middle of its range
    def mid(i):
        if i < 512: return i / (1 << SHARE)
        e = i // 256 - 1; return ((i - e * 256 + .5) * 2 ** e) / (1 << SHARE)
    T = lambda x: 1 - math.exp(-x * (1 + .35 * x) / (1 + .25 * x))
    srgb = lambda v: v * 12.92 if v <= .0031308 else 1.055 * v ** (1 / 2.4) - .055
    t = [min(1 << SHARE, round(.55 * T(mid(i)) * (1 << SHARE))) for i in range(LOG)]
    u = [round(.45 * (T(mid(i)) / mid(i) if i else 1) * (1 << SHARE)) for i in range(LOG)]
    dark = [round(65535 * dev['shadow'] * max(0, 1 - 10 * mid(i)) ** 1.5) for i in range(LOG_ONE)]
    out = [[min(65535, round(65535 * srgb(l + (1 - l) * min(1, mid(i))))) for i in range(LOG_ONE)] for l in dev['lift']]
    curve = [round((1 << 24) * (math.exp(7 * v / 255) - 1) / (math.exp(7) - 1)) for v in range(256)]
    detail = [min(65535, round(2 ** ((i - 1024 + .5) / 256) * (1 << 12))) for i in range(2048)]
    wave = [round(ONE * (.5 - .5 * math.cos(2 * math.pi * i / 256))) for i in range(256)]
    return (struct.pack('<256I', *curve) + struct.pack(f'<{LOG}I', *t) + struct.pack(f'<{LOG}I', *u) + struct.pack(f'<{LOG_ONE}H', *dark)
            + b''.join(struct.pack(f'<{LOG_ONE}H', *o) for o in out) + struct.pack('<2048H', *detail) + struct.pack('<256H', *wave))

def pack(folder, out_path, font_path):
    S = json.load(open(os.path.join(folder, 'scene.json'), encoding='utf-8'))
    W, H = S['size']; at_ = lambda n: os.path.join(folder, n)
    layers, strips = S['layers'], S.get('strips', []); idle = S['idle']; film = idle.get('film')
    assert len(layers) <= LAYERS and len(strips) <= STRIPS, 'too many layers or strips'
    L = {l['name']: i for i, l in enumerate(layers)}; P = {s['name']: i for i, s in enumerate(strips)}
    out = Out(); HEAD = 1024; out.b += bytes(HEAD)
    keys, tracks, anims = [], [], []
    def track(ch, n, rows, scale=one):
        if len(rows) > 48: print(f'  note: {len(rows)} keys in one track (more than 48)')
        tracks.append((ch, n, len(keys), len(rows)))
        for r in rows:
            assert len(r) == n + 1, f'a key needs a time and {n} numbers: {r}'
            keys.append((ms(r[0]), *[scale(v) for v in r[1:]], *[0] * (4 - n)))
        return len(tracks) - 1
    def tracks_of(a):
        first = len(tracks)
        for k, rows in (a.get('tracks') or {}).items(): track(L[k] * 3, 3, rows)
        for k, rows in (a.get('strips') or {}).items(): track(STRIP + P[k] * 2, 2, rows)
        if a.get('flood'): track(FLOOD, 4, a['flood'])
        if a.get('film'): track(FILM, 1, [[0, a['film']]])
        return first, len(tracks) - first
    def anim(a, length=None):
        f, c = tracks_of(a); d = a.get('duration', length)
        if d is None: d = max((keys[k][0] for t in tracks[f:] for k in range(t[2], t[2] + t[3])), default=0) / 1000
        anims.append((max(1, ms(d)), max(1, ms(a.get('blend_in', .25))), f, c)); return len(anims) - 1
    def fade(rgb): return {'duration': .6, 'flood': [[0, *rgb, 0], [.6, *rgb, 1]]}
    # restore, rebuild's start, what happened, shut down, rebuild's end; then the same for a calm screen
    rb = S.get('rebuild', {}); rp = rb.get('plain') or {}; end = S.get('restore', {}).get('end', [0, 0, 0])
    normal = [S.get('restore'), rb.get('intro'), S.get('what'), S.get('shutdown'), rb.get('outro')]
    still = [(S.get('restore') or {}).get('plain') or fade(end), rp.get('intro') or (rp if rp.get('tracks') else None), (S.get('what') or {}).get('plain'), (S.get('shutdown') or {}).get('plain') or fade([0, 0, 0]), rp.get('outro') or fade(end)]
    act = [[anim(a) if a else -1 for a in v] for v in (normal, still)]
    if act[0][3] >= 0: assert anims[act[0][3]][0] <= 2800, 'shut down is longer than 2.8 s'
    steps = rb.get('steps', []); st = [len(anims)]
    # every lamp comes in the time rebuild itself blends in
    soft = lambda a, b: {'blend_in': (b or {}).get('blend_in', .25), **a}
    for s in steps: anim(soft(s, rb.get('intro')))
    st.append(len(anims)); ps = rp.get('steps') or steps
    assert len(ps) == len(steps), 'the calm version of rebuild has another number of steps'
    for s in ps: anim(soft(s, rp if 'tracks' in rp else rb.get('intro')))
    rest = [0] * CHANNELS
    for i, l in enumerate(layers): rest[i * 3:i * 3 + 3] = [one(v) for v in idle['gains'].get(l['name'], [0, 0, 0])]
    for k, v in (idle.get('strips') or {}).items(): rest[STRIP + P[k] * 2:STRIP + P[k] * 2 + 2] = [one(x) for x in v]
    rest[FILM] = ONE if film else 0
    loop = idle.get('loop') or {}; lf, lc = tracks_of({'tracks': loop.get('tracks')})
    for k, rows in (loop.get('strips') or {}).items(): track(STRIP + P[k] * 2 + 1, 1, rows); lc += 1
    sel = S['select']; rise, fall = track(0, 1, sel['rise']), track(0, 1, sel['fall'])
    assert len(sel['items']) == 4, 'four choices'
    base = lambda k: idle['gains'].get(k, [1, 1, 1])
    picks = [struct.pack('<BBH3i3i', i, L[k], 0, *[one(v * b) for v, b in zip(g['on'], base(k))], *[one(v * b) for v, b in zip(g['off'], base(k))]) for i, it in enumerate(sel['items']) for k, g in it['layers'].items()]
    sheets = b''
    for s in layers + strips + ([film] if film else []):
        x, y, w, h = s.get('rect') or (0, 0, W // 2, H // 2); n = s.get('count', 1); c = s.get('cols', n); d = picture(at_(s['file']), w * c, h * -(-n // c), 3, n, c); o = out.add(d)
        sheets += struct.pack('<2h4H3I', x, y, w, h, n, 1, o, len(d), round(s.get('max', 1) * (1 << SHARE)))
    d = picture(at_(S['detail']), W, H, 1) if S.get('detail') else b''; detail = (out.add(d) if d else 0, len(d))
    edges = b''
    for e in S.get('detail_with', []):
        x, y, w, h = e['rect']; d = picture(at_(e['file']), w, h, 1); edges += struct.pack('<2h2H3I', x, y, w, h, out.add(d), len(d), sum(1 << (31 if n == 'film' and n not in L else L[n]) for n in e['with']))
    edges_at = out.add(edges)
    d = picture(at_(film['matte']), *film['rect'][2:], 1) if film and film.get('matte') else b''; matte = (out.add(d) if d else 0, len(d))
    runs = sum(1 << i for i, x in enumerate(strips) if x.get('loop'))
    head, body = open(font_path, 'rb').read().split(b'\n', 1); F = json.loads(head); atlas = zlib.decompress(body)
    glyphs = b''.join(struct.pack('<H3h4H', *g) for g in F['glyphs'])
    def write(t, start=0):
        if not t or not t.get('rect'): return struct.pack('<4h2H2I', 0, 0, 0, 0, 1, 1, 0, 0)
        c = t.get('color') or [.8, .8, .8]; c = [round(v * 255) if max(c) <= 1 else round(v) for v in c]; z = t.get('size', 40)
        return struct.pack('<4h2H2I', *[int(round(v)) for v in t['rect']], round(z * .72), round(z), c[0] << 16 | c[1] << 8 | c[2], ms(t.get('from', start)))
    texts = write((S.get('what') or {}).get('text'), .9) + write(idle.get('text'))
    so = out.add(sheets); po = out.add(b''.join(picks)); ko = out.add(b''.join(struct.pack('<I4i', *k) for k in keys)); to = out.add(b''.join(struct.pack('<2H2I', *t) for t in tracks))
    ao = out.add(b''.join(struct.pack('<4I', *a) for a in anims)); tab = out.add(curves(S['develop'])); go = out.add(glyphs); at = out.add(atlas)
    br = rb.get('breath') or {}
    while len(out.b) & 3: out.b.append(0)
    h = struct.pack('<2H4B12s', W, H, len(layers), len(strips), 1 if film else 0, len(picks), S['place'].encode()[:11])
    h += struct.pack('<15I', so, *detail, edges_at, len(edges) // 20, *matte, runs, po, ko, len(keys), to, len(tracks), ao, len(anims))
    h += struct.pack('<10h2h2H', *act[0], *act[1], *st, len(steps), (film or {}).get('feather', 0))
    h += struct.pack('<4I', max(1, ms(loop.get('period', 1))), lf, lc, ms(film['period']) if film else 0)
    h += struct.pack(f'<{CHANNELS}i', *rest) + struct.pack('<3I4iI', rise, fall, max(1, ms(idle.get('blend_in', .25))), L.get((film or {}).get('dim'), -1), one((film or {}).get('share', 1)), one(br.get('low', .06)), one(br.get('depth', .10)), max(1, ms(br.get('period', 2.4))))
    h += texts + struct.pack('<3i', *[one(v) for v in S['develop']['tint']]) + struct.pack('<4I4H', tab, go, len(F['glyphs']), at, F['w'], F['h'], F['size'], F['up'])
    assert 44 + len(h) <= HEAD
    out.b[44:44 + len(h)] = h
    out.b[0:12] = struct.pack('<4sII', b'KFS1', 6, len(out.b)); out.b[12:44] = hashlib.sha256(bytes(out.b[44:])).digest()
    open(out_path, 'wb').write(out.b); print(f"{S['place']}: {len(out.b) / 1e6:.2f} mb, {len(layers)} layers, {len(strips)} strips, {len(keys)} keys")

if __name__ == '__main__':
    if len(sys.argv) != 3: sys.exit('pack.py FOLDER OUT')
    pack(sys.argv[1], sys.argv[2], os.path.join(HERE, 'font.bin'))

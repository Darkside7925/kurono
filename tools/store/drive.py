# drive.py TAG ACTIONS: wait for the guest's "test: keep" line, then run the actions
# (shot N | key qcode[-qcode].. | type text | click X Y | drag X1 Y1 X2 Y2 | sleep N), then picture the reopen.
import json, socket, sys, time, os
tag, acts = sys.argv[1], sys.argv[2]
R = os.environ.get('RUNS', '$HOME/kw/runs')
log, shots = f'{R}/{tag}.log', f'{R}/qtshots'
def has(s):
    try: return s in open(log, 'rb').read()
    except OSError: return False
def wait(s, t):
    end = time.time() + t
    while time.time() < end:
        if has(s): return True
        if has(b'[storetest] native PASS') or has(b'[storetest] native FAIL'): return False
        time.sleep(1)
    return False
if not wait(b'[store] test: keep', 900): sys.exit()
q = socket.socket(socket.AF_UNIX); q.connect(f'{R}/{tag}.qmp'); f = q.makefile('rw')
def cmd(e, a=None):
    f.write(json.dumps({'execute': e, **({'arguments': a} if a else {})}) + '\n'); f.flush()
    while True:
        r = json.loads(f.readline() or '{"error":1}')
        if 'return' in r or 'error' in r: return r
f.readline(); cmd('qmp_capabilities')
W, H = 1280, 800
def shot(n):
    global W, H
    p = f'{shots}/{tag}_{n}.png'
    cmd('screendump', {'filename': p, 'format': 'png'})
    d = open(p, 'rb').read(24); W = int.from_bytes(d[16:20], 'big'); H = int.from_bytes(d[20:24], 'big')
def keys(k):
    cmd('send-key', {'keys': [{'type': 'qcode', 'data': x} for x in k.split('-') if x]}); time.sleep(0.15)
M = {' ': 'spc', '.': 'dot', '/': 'slash', '-': 'minus', ',': 'comma',
     '\'': 'apostrophe', '"': 'shift-apostrophe', '\\': 'backslash',
     ']': 'bracket_right', '[': 'bracket_left', ';': 'semicolon', '=': 'equal',
     '_': 'shift-minus', ':': 'shift-semicolon', '!': 'shift-1', '|': 'shift-backslash',
     '$': 'shift-4', '(': 'shift-9', ')': 'shift-0'}
for a in open(acts).read().split('\n'):
    w = a.split(None, 1)
    if not w: continue
    if w[0] == 'sleep': time.sleep(float(w[1]))
    elif w[0] == 'shot': shot(w[1])
    elif w[0] == 'key':
        for k in w[1].split(): keys(k)
    elif w[0] == 'type':
        for c in w[1]:
            keys(('shift-' + c.lower()) if c.isupper() else M.get(c, c))
    elif w[0] == 'click':
        x, y = map(int, w[1].split())
        ev = lambda t, d: {'type': t, 'data': d}
        cmd('input-send-event', {'events': [ev('abs', {'axis': 'x', 'value': x * 32767 // W}), ev('abs', {'axis': 'y', 'value': y * 32767 // H})]})
        time.sleep(0.3)
        for down in (True, False):
            cmd('input-send-event', {'events': [ev('btn', {'down': down, 'button': 'left'})]}); time.sleep(0.15)
    elif w[0] == 'drag':   # drag X1 Y1 X2 Y2
        x, y, x2, y2 = map(int, w[1].split())
        ev = lambda t, d: {'type': t, 'data': d}
        at = lambda px, py: cmd('input-send-event', {'events': [ev('abs', {'axis': 'x', 'value': px * 32767 // W}), ev('abs', {'axis': 'y', 'value': py * 32767 // H})]})
        at(x, y); time.sleep(0.3)
        cmd('input-send-event', {'events': [ev('btn', {'down': True, 'button': 'left'})]}); time.sleep(0.2)
        for i in range(1, 11): at(x + (x2 - x) * i // 10, y + (y2 - y) * i // 10); time.sleep(0.08)
        cmd('input-send-event', {'events': [ev('btn', {'down': False, 'button': 'left'})]}); time.sleep(0.2)
if wait(b'[store] test: reopen pid', 120):
    time.sleep(5); shot('reopen')

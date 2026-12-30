import re
from klib import Bad
STATE = 'ffrtc'
BUDGET = 60


def test(t):
    """a call between two tabs, every frame encrypted and decrypted by RTCRtpScriptTransform"""
    m = t.m
    mark = m.mark()
    m.click(640, 400)
    last, end = None, 45
    for _ in range(end * 2):
        m.wait(r'never', 0.5)
        for r in re.finditer(r'krtc b st=(\w+) xf=(\w+) decv=(\d+) deca=(\d+) frames=(\d+) sound=(\d) err=(\w+)', m.text()[mark:]):
            last = r
        if last and int(last[5]) > 10 and last[6] == '1' and int(last[4]) > 20:
            break
    if not last:
        raise Bad('the second tab said nothing')
    cand = re.findall(r'cand=(\w*)', m.text()[mark:])
    st, xf, dv, da, fr, snd, err = last.groups()
    t.note = 'candidates %s, ' % (cand[-1] if cand else '') + 'state %s, transform %s, decrypted video %s audio %s, frames decoded %s, sound %s, err %s' % last.groups()
    if st != 'connected' or xf != 'script' or int(dv) < 5 or int(da) < 20 or int(fr) <= 5 or snd != '1':
        raise Bad(t.note)

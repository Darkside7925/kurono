import re
from klib import Bad
STATE = 'ffdave'
BUDGET = 75


def test(t):
    """a call both ways, encrypted per frame like Discord's DAVE, keys that change and one that comes late"""
    m = t.m
    mark = m.mark()
    m.click(640, 400)
    rx = r'kdave (\w) st=(\w+) xf=(\w+) da=(\d+) dv=(\d+) frames=(\d+) sound=(\d) epoch=(\d+) bad=(\d+) err=(\w+)'
    last = {}
    for _ in range(120):
        m.wait(r'never', 0.5)
        for r in re.finditer(rx, m.text()[mark:]):
            last[r[1]] = r.groups()[1:]
        if len(last) == 2 and all(int(x[4]) > 60 and x[5] == '1' and int(x[6]) >= 2 for x in last.values()):
            break
    t.note = '; '.join('%s: %s, transform %s, opened audio %s video %s, decoded %s, sound %s, key changes %s, bad %s, err %s' % ((k,) + v) for k, v in sorted(last.items()))
    if len(last) < 2:
        raise Bad('a side said nothing: ' + t.note)
    for k, (st, xf, da, dv, fr, snd, ep, bad, err) in last.items():
        if st != 'connected' or xf != 'script' or int(da) < 100 or int(fr) < 60 or snd != '1' or int(ep) < 2 or int(bad) or err != 'none':
            raise Bad(t.note)

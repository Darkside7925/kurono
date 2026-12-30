from klib import Bad
STATE = 'share'
BUDGET = 8


def test(t):
    """screen sharing: pick a source in the picker, frames arrive (kcasttest)"""
    m = t.m
    m.wait(r'never', 0.3)
    m.key('left', hold=0.08)          # Enter alone is not taken by a picker nobody touched
    m.wait(r'never', 0.4)
    m.key('ret', hold=0.08)
    r = m.expect(r'\[kcasttest\] runner finished rc=(\d+)', 30, 'kcasttest did not finish')
    if r.group(1) != '0':
        tail = [l for l in m.text().split('\n') if 'kcasttest]' in l][-6:]
        raise Bad('kcasttest rc=%s: %s' % (r.group(1), ' | '.join(x[-80:] for x in tail)))

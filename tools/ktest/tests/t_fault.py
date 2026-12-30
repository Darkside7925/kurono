from klib import Bad
STATE = 'term'
BUDGET = 16          # the drill itself runs about 6 s of animation


def test(t):
    """hacked: the fault screen comes up, takes a key and gives the desktop back"""
    m = t.m
    desk = m.region(0, 0, 1280, 800)
    m.type('hacked door\n')
    m.expect(r'\[faultscreen\] place door', 10, 'the fault screen did not come')
    if not m.changed((0, 0, 1280, 800), desk, 4, 0.5):
        raise Bad('the screen did not change')
    for _ in range(8):
        m.key('ret', hold=0.05)
        if m.wait(r'\[faultscreen\] choice', 1):
            break
    m.expect(r'\[faultscreen\] choice', 2, 'Enter was not taken')
    m.expect(r'\[faultscreen\] drill over', 12, 'the drill did not end')

import time
from klib import Bad
STATE = 'r3off'
BUDGET = 35
BOX = (300, 160, 980, 620)


def diffpct(a, b):
    n = len(a) // 3
    c = 0
    for i in range(0, len(a), 3):
        if a[i] != b[i]:
            c += 1
    return c * 100.0 / max(1, n)


# what is pressed before the question is on the screen must not answer it: kurono throws those keys away. the
# first line in the log comes before that, the second one when it takes answers
def up(m, mark):
    m.expect(r'KSA: prompt up', 20, 'the question did not come up', after=mark)
    time.sleep(0.3)


def test(t):
    """in-kernel Files asks before running a .kcl; No, Esc and Approve"""
    m = t.m
    m.click(51, 185, 2)
    time.sleep(1.5)
    mark = m.mark()
    m.key('ctrl', 'l', hold=0.05); time.sleep(0.3)
    m.type('/home/user\n'); time.sleep(0.8)
    m.key('slash', hold=0.05); time.sleep(0.3)
    m.type('hello.kcl'); time.sleep(0.4)
    m.key('ret', hold=0.05); time.sleep(0.4)
    m.key('down', hold=0.05); time.sleep(0.2)
    before = m.region(*BOX)

    m.key('ret', hold=0.05)
    m.expect(r'\[admin\] prompt: run script: /home/user/hello\.kcl', 6, 'no prompt', after=mark)
    up(m, mark)
    m.click(486, 501)
    m.expect(r'\[admin\] denied: run script: /home/user/hello\.kcl', 6, 'no deny', after=mark)
    time.sleep(1.0)
    pct = diffpct(before, m.region(*BOX))
    t.note = 'deny %.1f%%' % pct
    if pct > 5.0:
        raise Bad('screen changed %.1f%% after No' % pct)

    mark2 = m.mark()
    m.key('ret', hold=0.05)
    m.expect(r'\[admin\] prompt: run script: /home/user/hello\.kcl', 6, 'no second prompt', after=mark2)
    up(m, mark2)
    m.key('esc', hold=0.05)
    m.expect(r'\[admin\] denied: run script: /home/user/hello\.kcl', 6, 'no deny on esc', after=mark2)
    time.sleep(1.0)
    pct = diffpct(before, m.region(*BOX))
    t.note += ' esc %.1f%%' % pct
    if pct > 5.0:
        raise Bad('screen changed %.1f%% after Esc' % pct)

    mark3 = m.mark()
    m.key('ret', hold=0.05)
    m.expect(r'\[admin\] prompt: run script: /home/user/hello\.kcl', 6, 'no third prompt', after=mark3)
    up(m, mark3)
    m.click(794, 501)
    m.expect(r'\[admin\] approved: run script: /home/user/hello\.kcl', 6, 'no approve', after=mark3)
    time.sleep(2.0)
    pct = diffpct(before, m.region(*BOX))
    t.note += ' approve %.1f%%' % pct
    if pct < 5.0:
        raise Bad('no terminal after Approve (%.1f%%)' % pct)

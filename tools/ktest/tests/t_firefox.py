import os, re, time
from klib import Bad, NotRun
STATE = 'ff'
ALONE = {'firefox_fps'}      # judges speed or timing: runs when nothing else does
BUDGET = {'firefox_fps': 6, 'firefox_reopen': 45}


def judge(t, rate, drawn, what):
    load = os.getloadavg()[0]
    t.note = '%.0f new pictures a second on screen, the page committed %d (%s, host load %.0f)' % (rate, drawn, what, load)
    # the old bug showed 4 a second; the bar is well above that and below what a quiet pc does.
    if rate >= 15 and rate >= drawn * 0.4:
        return
    if load > os.cpu_count() * 0.7:
        raise NotRun('host too loaded to judge: ' + t.note)
    if drawn and rate < drawn * 0.4:
        raise Bad('frames are lost between the page and the screen: ' + t.note)
    raise Bad('slow animation: ' + t.note)


def centre(m):
    w, h, rgb = m.screen()
    return rgb[(h * 6 // 10 * w + w // 2) * 3:][:3], rgb[(h * 6 // 10 * w + 20) * 3]


def firefox_fps(t):
    """the page's animation reaches the screen (a bug once showed 4 pictures a second)"""
    m = t.m
    mark = m.mark()
    m.wait(r'never', 3.5)        # nobody looks meanwhile: hundreds of screen dumps a second held the machine up
    # pictures with something new in them: firefox commits two or three times for each, 153 more often than 140
    rows = [r for r in re.findall(r'\[wlrate\] sd=\d+ ms=(\d+) frames=\d+ shown=(\d+) commits=\d+ changed=(\d+) [^\n]*title=[^\n]*(?:Firefox|kanim)', m.text()[mark:])]
    if rows:
        med = lambda a: sorted(a)[len(a) // 2]
        rate = med([int(s) * 1000 / max(1, int(ms)) for ms, s, c in rows])
        drawn = med([int(c) * 1000 / max(1, int(ms)) for ms, s, c in rows])
        seen = set()
        for _ in range(3):
            seen.add(centre(m)[0])
            m.wait(r'never', 0.37)
        if len(seen) < 2:
            raise Bad('the counter says %d pictures a second but the screen does not change' % rate)
        return judge(t, rate, drawn, "kurono's [wlrate]")
    # a kernel without the counter: look at the screen, which slows what it measures
    seen, last, t0, page = 0, None, time.time(), []
    while time.time() - t0 < 2.5:
        v, p = centre(m)
        if last is not None and v != last:
            seen += 1
        last = v
        page.append(p)
    judge(t, seen / (time.time() - t0), sorted(page)[len(page) // 2], 'by screen dumps, no counter in this kernel')


def firefox_reopen(t):
    """closing Firefox keeps its install: it opens again without installing"""
    m = t.m
    mark = m.mark()
    m.key('alt', 'f4', hold=0.05)
    m.wait(r'never', 3)
    t0 = time.time()
    while time.time() - t0 < 35:
        m.click(148, 485, 2)
        if m.wait(r'\[wl\] title', 5, mark):
            break
    else:
        refused = len(re.findall(r'already running', m.text()[mark:]))
        raise Bad('Firefox did not open again in 35 s (%d times "already running")' % refused)
    t.note = 'opened again after %.0f s' % (time.time() - t0 + 3)
    if m.wait(r'installing firefox|\[ffinstall\] download', 0.5, mark):
        raise Bad('Firefox installed itself again')


TESTS = {'firefox_fps': firefox_fps, 'firefox_reopen': firefox_reopen}

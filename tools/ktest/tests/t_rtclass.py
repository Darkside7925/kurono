import os, re, subprocess
from klib import Bad
from states import PORT
HERE = os.path.dirname(os.path.realpath(__file__))
STATE, BUDGET = 'term', 200
ALONE = True      # judges speed or timing: runs when nothing else does


def test(t):
    """threads with the sound class: on time under load, and a runaway one leaves the others their share"""
    m = t.m
    subprocess.check_call(['musl-gcc', '-static', '-O2', '-o', HERE + '/../web/rtstress', HERE + '/../data/rtstress.c'])
    secs = int(os.environ.get('KTEST_RTSECS', '6'))
    mark = m.mark()
    m.type('curl -so /tmp/rs http://10.0.2.100:%d/rtstress; chmod +x /tmp/rs; for x in class beat ping run fork; do k /tmp/rs $x %d; done; k echo rts done\n' % (PORT, secs))
    m.expect(r'@@rts done', 12 * secs + 60, 'the stress run did not finish', after=mark)
    out = [l.split('@@', 1)[1].strip() for l in m.text()[mark:].split('\n') if '@@rts ' in l]
    t.note = ' / '.join(x[4:] for x in out)
    g = lambda rx: [int(x) for x in re.search(rx, t.note).groups()]
    busy = g(r'busy beats=(\d+) p50=\d+ p99=(\d+)')
    share, longest = g(r'plain_share=(\d+)% longest_without=(\d+)')
    if busy[0] < secs * 90 or busy[1] > 10000:
        raise Bad('a sound thread comes late under load: ' + t.note)
    if share < 10 or longest > 300:
        raise Bad('runaway sound threads take everything: ' + t.note)
    if g(r'hands=(\d+)')[0] < secs * 5000:
        raise Bad('a sound thread and an ordinary one hand over work too slowly: ' + t.note)
    if g(r'stuck_halfseconds=(\d+)')[0] or g(r'bad=(\d+)')[0]:
        raise Bad('a wake or a child was lost: ' + t.note)

import abi
from klib import Bad
STATE = 'term'
ALONE = True      # speed: runs when nothing else does
BUDGET = 60
abi.build('epbench')
# ns. a scan of all fd tables for each new watch cost 1 to 2 ms
LIMIT = {'socketpair+add+close': 400000, 'ctl add+del': 60000, 'dup+close': 60000}


def test(t):
    """epoll_ctl, dup and close cost no walk over the tables of all processes"""
    got = {}
    for l in abi.run(t, 'epbench', 'epbench'):
        w = l.split(': ', 1)[-1].rsplit(' ', 2)
        if len(w) == 3 and w[2] == 'ns':
            got[w[0]] = int(w[1])
    t.note = ', '.join('%s %d' % x for x in got.items())
    slow = [k for k, v in LIMIT.items() if got.get(k, 1 << 40) > v]
    if slow:
        raise Bad('slow: %s | %s' % (slow, t.note))

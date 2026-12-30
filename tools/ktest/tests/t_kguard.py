# self tests inside the kernel that disturb it (shell command kguard, kernel/guard_test.cpp).
import re
from klib import Bad
STATE = 'noask'
BUDGET = {'diskclose': 40, 'btlist': 15, 'borrowed': 15, 'rmtree': 20}


def make(name, doc):
    def f(t):
        mark = t.m.mark()
        t.m.type('k kcmd kguard %s\n' % name)
        r = t.m.wait(r'@@%s (PASS|FAILED)[^\n]*|KeBugCheckEx: entered' % name, 40, mark)
        if not r:
            raise Bad('no answer')
        if 'PASS' not in r.group(0):
            t.m.last_words()
            raise Bad(r.group(0).lstrip('@'))
    f.__doc__ = doc
    return f


TESTS = {'diskclose': make('diskclose', 'the KURONO volume is closed and opened again under a reader'),
         'borrowed': make('borrowed', 'a write into a file whose bytes are in the kernel image changes those bytes only'),
         'rmtree': make('rmtree', 'a tree goes with all its memory, links leave their targets, open files stay their own'),
         'btlist': make('btlist', 'the 40th bluetooth device around still gets into the list, a paired one stays')}

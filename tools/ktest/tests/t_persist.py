import time
from klib import Bad
STATE = 'desk'
BUDGET = 15


def test(t):
    """save a file, hard kill, start again from the disk: the file is still there"""
    m = t.m
    m.open_terminal(t)
    time.sleep(1.0)
    mark = m.mark()
    m.type('echo keep-$((6*7)) > keep.txt; echo wrote > /dev/kmsg\n')
    m.expect(r'\[kmsg\][^\n]*wrote', 4, after=mark)
    # a store that saved nothing ("0 files") did not save this one
    m.expect(r'\[persist\] saved (?!0 files)', 20, 'the store was not saved', after=mark)
    time.sleep(0.5)
    t0 = time.time()
    n = t.cold()
    n.expect(r'\[GUIProcess\] online', 60, 'no desktop after the restart')
    t.note += ' start after the kill to desktop %.1f s' % (time.time() - t0)
    time.sleep(0.5)
    n.open_terminal(t)
    time.sleep(1.0)
    n.type('cat keep.txt > /dev/kmsg\n')
    n.expect(r'keep-42', 8, 'the file is gone after a hard kill')

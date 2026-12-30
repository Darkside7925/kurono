import time
from klib import Bad
STATE = 'hvunmapfail'
BUDGET = 190


def hvunmapfail(t):
    """a refused unmap on kurono's side keeps the guest's memory and the guest keeps running"""
    m = t.m
    mark = m.mark()
    m.type('k kcmd vm start alpine\n')
    m.expect(r'\[vmhost\] guest agent up', 240, 'the guest agent did not come up', after=mark)
    m.expect(r'test: unmap refused', 120, 'no unmap refusal was forced', after=mark)
    m.expect(r'\[vmmem\][^\n]*balloon [0-9]+/128 MB, took 0 MB', 120, 'a refused unmap freed pages anyway', after=mark)
    time.sleep(0.2)
    if 'unmap refused' not in m.text() and 'test: unmap refused' not in m.text():
        raise Bad('no refusal in the log')
    mark = m.mark()
    m.type('k kcmd vm exec uname -a\n')
    m.expect(r'@@Linux', 30, 'the guest stopped answering after the refused unmaps', after=mark)
    m.expect(r'@@guest exit 0', 10, after=mark)
    m.expect(r'@@end', 10, after=mark)


TESTS = {'hvunmapfail': hvunmapfail}

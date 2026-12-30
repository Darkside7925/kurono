import time
from klib import Bad
STATE = 'hvalp'
BUDGET = 240


def hvxprep(t):
    """the guest tools are laid into a guest that is already running beside the hypervisor"""
    m = t.m
    mark = m.mark()
    m.type('k kcmd vm xprep\n')
    m.expect(r'@@guest tools', 180, 'xprep failed', after=mark)
    m.expect(r'@@end', 10, 'xprep did not come back', after=mark)
    mark = m.mark()
    m.type('k kcmd vm exec uname -a\n')
    m.expect(r'guest \$ uname -a', 5, 'vm exec did not run', after=mark)
    m.expect(r'Linux', 90, 'no uname from the guest', after=mark)
    m.expect(r'guest exit 0', 10, after=mark)


TESTS = {'hvxprep': hvxprep}

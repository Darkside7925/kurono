from klib import Bad
STATE = 'hvalp'
BUDGET = 120


def hvalp(t):
    """restored with Alpine already running under the hypervisor: agent answers"""
    m = t.m
    mark = m.mark()
    m.type('k kcmd vm state\n')
    m.expect(r'@@alpine vm: running', 30, 'guest state is not running', after=mark)
    m.expect(r'@@end', 10, after=mark)
    mark = m.mark()
    m.type('k kcmd vm exec uname -a\n')
    m.expect(r'guest \$ uname -a', 5, 'vm exec did not run', after=mark)
    m.expect(r'Linux', 90, 'no uname from the guest', after=mark)
    m.expect(r'guest exit 0', 10, after=mark)


TESTS = {'hvalp': hvalp}

from klib import Bad
STATE = 'hvterm'
BUDGET = 180


def alpine(t):
    """Alpine starts and reaches its shell while the hypervisor is on"""
    m = t.m
    mark = m.mark()
    m.type('k kguest start alpine\n')
    m.expect(r'\[vmhost\] guest running', 300, 'the guest did not start', after=mark)
    m.expect(r'@@', 300, 'no output from kguest start', after=mark)
    mark = m.mark()
    m.type('k kguest exec uname -a\n')
    m.expect(r'@@Linux', 60, 'no shell answer from Alpine', after=mark)
    m.expect(r'@@end', 10, after=mark)
    txt = m.text()[mark:]
    if 'Linux' not in txt or 'alpine' not in txt.lower():
        raise Bad('unexpected uname: ' + txt[:400])


TESTS = {'hvguest': alpine}

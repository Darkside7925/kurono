# Debug Mode: the list, one whole test with every kind of step, the result file on the KURONO partition
import os, shutil
from klib import Bad
STATE = 'term'
BUDGET = 120

SELF = ('title  Self test\nby     ktest\ngroup  Self test\nwhy    Runs every kind of step once.\nwatch  [dbgself]\nneed   [dbgself] hello\n'
        'bad    [dbgself] trouble\nsay    This one is short\nrun    uname\ndo     Do nothing | 2s\nwait   1s\nscene  drag | 2s\nask    Good? | Fine, Bad\n'
        'rate   How good?\nwrite  Why?\n')


def debugmode(t):
    """every kind of step runs, the test is judged by its log line and saved to DEBUG/R0001.TXT"""
    m = t.m

    def step(kind, wait=20):
        m.expect(r'\[dbg\] step %s begins' % kind, wait, 'the step "%s" did not begin' % kind)
        m.wait(r'never', 0.6)
        keep(t, kind)

    m.type("mkdir -p /home/user/Debug; printf '%s' > /home/user/Debug/KTSELF.TXT\n" % SELF.replace('\n', '\\n'))
    m.wait(r'never', 0.8)
    m.type('kos app launch debugmode\n')
    m.expect(r'\[dbg\] tests found: \d+', 15, 'Debug Mode did not read its folder')
    m.wait(r'never', 1.2)
    keep(t, 'list')
    m.click(685, 208)                       # its group
    m.wait(r'never', 0.6)
    m.click(700, 290)                       # the card, not its button: the page of the test
    m.wait(r'never', 0.9)
    keep(t, 'page')
    m.key('ret')
    m.expect(r'\[dbg\] start Self test', 5, 'the test did not start')
    step('say'); m.key('ret')
    step('run')
    step('do')
    step('wait')
    step('scene')
    step('ask', 40); m.key('1')
    step('rate'); m.key('4')
    step('write'); m.type('because'); keep(t, 'write2')
    os_line = m.mark()
    m.key('ret')
    m.expect(r'\[dbg\] result (PASS|FAIL|DONE|STOPPED)', 20, 'no result')
    m.wait(r'never', 1.5)
    keep(t, 'result')
    if not m.wait(r'\[dbg\] result FAIL', 0.1):
        raise Bad('the log has no [dbgself] line, the test had to fail')
    if not m.wait(r'\[dbg\] Self test -> R\d{4}\.TXT', 0.1):
        raise Bad('no result file')


def keep(t, n):
    p = t.m.snap(n)
    d = os.environ.get('DBG_SHOTS')
    if d:
        shutil.copyfile(p, '%s/%s.png' % (d, n))


TESTS = {'debugmode': debugmode}

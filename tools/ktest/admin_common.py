# shared by the two administrator prompt tests
import os, subprocess, time
from klib import Bad

HERE = os.path.dirname(os.path.realpath(__file__))
TOP = os.path.realpath(os.path.join(HERE, '..', '..'))
WEB = os.path.join(HERE, 'web')
PORT = int(os.environ.get('KTEST_WEBPORT', '8317'))
PROMPT = r'\[admin\] prompt:|KSA: prompt|KSA: no hypervisor|KSA: switched off - plain'


def client(t):
    """build the test client on the host and fetch it into the guest as /tmp/s"""
    exe = os.path.join(WEB, '_kssend.elf')
    subprocess.check_call(['g++', '-static', '-O1', '-x', 'c++', '-I' + TOP + '/src/system', os.path.join(HERE, 'data', 'kssend.c'), '-o', exe])
    m = t.m
    mark = m.mark()
    m.type('wget -qO /tmp/s http://10.0.2.100:%d/_kssend.elf; chmod +x /tmp/s; echo got $(id -u) >/dev/kmsg; clear\n' % PORT)
    got = m.expect(r"\[kmsg\][^\n]*got (\d+)", 20, "no test client in the guest", after=mark)
    return int(got.group(1))


def send(m, line):
    """type a command that reports with @@R, do not wait"""
    mark = m.mark()
    m.type(line + '\n')
    return mark


def free(t, line, rx, what):
    """it runs through without a question"""
    m = t.m
    mark = send(m, line)
    m.expect(rx, 20, what + ': no answer', after=mark)
    if m.wait(PROMPT, 0.3, mark):
        raise Bad(what + ': asked')
    time.sleep(0.3)
    return mark


def asks(t, line, what, rx=None):
    """a question comes up; Esc says no"""
    m = t.m
    mark = send(m, line)
    m.expect(r'\[admin\] prompt: ', 10, what + ': did not ask', after=mark)
    time.sleep(1.0)
    m.key('esc', hold=0.05)
    m.expect(r'\[admin\] denied: ', 8, what + ': Esc did not deny', after=mark)
    if rx:
        m.expect(rx, 10, what + ': no refusal', after=mark)
    time.sleep(1.0)
    return mark

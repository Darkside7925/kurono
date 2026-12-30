# a program in the alpine guest calls the host with addresses outside of the guest, and asks for the keyboard.
import os, re, subprocess
from klib import Bad, NotRun
from states import PORT
_T = os.path.dirname(os.path.realpath(__file__)) + '/..'
if os.path.exists('/usr/bin/musl-gcc'):
    subprocess.run(['musl-gcc', '-O1', '-static', '-o', _T + '/web/guestcall', _T + '/../sysfuzz/guestcall.c'], check=True)
STATE = 'guest'
BUDGET = 300


def test(t):
    """a guest program cannot read or write host memory, nor what is typed"""
    m = t.m
    mark = m.mark()
    m.type('k kguest start alpine\n')
    m.expect(r'\[vmhost\] guest running', 300, 'the guest did not start', after=mark)
    m.expect(r'kmsg\][^\n]*@@end', 300, 'no answer from kguest start', after=mark)
    mark = m.mark()
    m.type('curl -so /tmp/guestcall http://10.0.2.100:%d/guestcall; k kguest push /tmp/guestcall /root/guestcall; k kguest exec "chmod +x /root/guestcall; /root/guestcall"\n' % PORT)
    r = m.wait(r'@@guestcall (PASS|FAILED|NOT RUN)[^\n]*|KeBugCheckEx: entered', 200, mark)
    if not r:
        raise Bad('no answer from the guest')
    if 'KeBug' in r.group(0):
        m.last_words()
        raise Bad('the host stopped')
    log = m.text()[mark:]
    lines = re.findall(r'@@guestcall (?:BAD|ok) ([^\n]*)', log)
    bad = re.findall(r'@@guestcall BAD ([^\n]*)', log)
    if 'NOT RUN' in r.group(0):
        raise NotRun(r.group(0))
    m.expect(r'@@end', 20, after=mark + len(log) - 200)
    mark = m.mark()
    m.type('(k kguest exec "/root/guestcall keys") &\n')
    import time
    time.sleep(6)
    for _ in range(6):
        m.type('echo topsecret\n', gap=0.03)
        time.sleep(0.4)
    r = m.expect(r'@@guestcall keys \[([^\n]*)\]', 40, 'no list of keys', after=mark)
    if len(r.group(1)) > 2:
        bad.append('the guest read what was typed: ' + r.group(1)[:40])
    if bad:
        raise Bad('; '.join(bad))
    t.note += ' ' + ', '.join(lines) + ', keys'


TESTS = {'guestcall': test}

# small programs that try what a program may not do to the kernel or to another user's program.
import os, subprocess
from klib import Bad, NotRun
from states import PORT
_T = os.path.dirname(os.path.realpath(__file__)) + '/..'
PROGS = ('goneread', 'sigowner', 'pipegrow')
if os.path.exists('/usr/bin/musl-gcc'):
    for _p in PROGS:
        subprocess.run(['musl-gcc', '-O1', '-static', '-o', _T + '/web/' + _p, _T + '/../sysfuzz/%s.c' % _p], check=True)
STATE = 'noask'
FAULTS_HANDLED = 'any'   # programs die on purpose


def prog(t, name, args, secs):
    m = t.m
    mark = m.mark()
    m.type('curl -so /tmp/%s http://10.0.2.100:%d/%s; chmod +x /tmp/%s; k /tmp/%s %s\n' % (name, PORT, name, name, name, args))
    r = m.wait(r'%s (PASS|FAILED|NOT RUN)[^\n]*|KeBugCheckEx: entered' % name, secs, mark)
    if not r:
        raise Bad('no answer')
    if 'NOT RUN' in r.group(0):
        raise NotRun(r.group(0))
    if 'PASS' not in r.group(0):
        m.last_words()
        raise Bad(r.group(0))
    t.note += ' ' + r.group(0)


def gone(t):
    """a buffer another thread unmaps while the kernel fills it"""
    prog(t, 'goneread', '10', 40)


def owner(t):
    """F_SETOWN reaches own processes only"""
    prog(t, 'sigowner', '', 20)


def pipes(t):
    """a pipe slot that is used again has the size it was given"""
    prog(t, 'pipegrow', '15', 60)


BUDGET = {'goneread': 45, 'sigowner': 25, 'pipegrow': 45}
TESTS = {'goneread': gone, 'sigowner': owner, 'pipegrow': pipes}

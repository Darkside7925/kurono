# every system call with bad pointers and huge numbers (tools/sysfuzz/badptr.c): errors, never a stopped kernel.
import os, re, subprocess
from klib import Bad
from states import PORT
_T = os.path.dirname(os.path.realpath(__file__)) + '/..'
if os.path.exists('/usr/bin/musl-gcc'):   # built next to the pages the guest can fetch
    subprocess.run(['musl-gcc', '-O1', '-static', '-o', _T + '/web/badptr', _T + '/../sysfuzz/badptr.c'], check=True)
STATE = 'noask'      # nobody is there to answer an administrator prompt
FAULTS_HANDLED = 'any'   # programs die on purpose
VICTIM = 0x5000         # as in badptr.c


def page(m, name):
    """a page of low memory that belongs to the kernel, read from outside"""
    p = '%s/%s' % (m.d, name)
    m.cmd('pmemsave', {'val': VICTIM, 'size': 4096, 'filename': p})
    return open(p, 'rb').read()


def run(t, args, secs):
    m = t.m
    mark = m.mark()
    before = page(m, 'page0')
    m.type('curl -so /tmp/badptr http://10.0.2.100:%d/badptr; chmod +x /tmp/badptr; /tmp/badptr %s >/dev/null\n' % (PORT, args))
    r = m.wait(r'badptr PASS[^\n]*|KERNEL PANIC|KeBugCheckEx: entered', secs, mark)
    if r and 'PASS' not in r.group(0):
        m.last_words()
    log = m.text()[mark:]
    at = re.findall(r'badptr (?:row|call|int80) [^\n]*', log)
    if page(m, 'page1') != before:
        raise Bad('a page of the kernel was written, last at ' + (at[-1] if at else '?'))
    if not r or 'PASS' not in r.group(0):
        raise Bad('%s at %s' % ('the kernel stopped' if r else 'no end', at[-1] if at else 'the start'))
    t.note += ' ' + r.group(0)
    notes = re.findall(r'badptr note ([^\n]*)', log)
    if notes:
        t.note += '; slow: ' + ' | '.join(notes[:3])


def part(args, what):
    def f(t):
        run(t, args, 300)
    f.__doc__ = what
    return f


# all of it, every call with every kind of open file: 15 minutes, tools/sysfuzz/badptr by hand
TESTS = {
    'badptr_rows': part('0 200 3', 'bad pointers where a number says what the argument is, and the private calls'),
    'badptr_a': part('0 110 0 8', 'syscalls 0 to 110 with bad values in each argument'),
    'badptr_b': part('111 280 0 8', 'syscalls 111 to 280 with bad values in each argument'),
    'badptr_c': part('281 470 0 8', 'syscalls 281 to 470 with bad values in each argument'),
    'badptr_int80': part('0 470 1 8', 'the same through int 0x80'),
    'badptr_gone': part('0 470 4 16', 'every syscall while another thread takes the memory away'),
}
BUDGET = {n: 150 for n in TESTS}

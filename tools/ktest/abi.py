# one C program of tools/abi in the terminal: it says "NAME: PASS" or "NAME: FAILED"
import os, subprocess
from klib import Bad
from states import PORT
T = os.path.dirname(os.path.realpath(__file__))


def build(src, libc='musl'):
    out = '%s/web/%s.%s' % (T, src, libc)
    c = '%s/../abi/%s.c' % (T, src)
    cc = {'musl': 'musl-gcc', 'glibc': 'gcc'}[libc]
    if os.path.exists('/usr/bin/' + cc) and (not os.path.exists(out) or os.path.getmtime(out) < max(os.path.getmtime(c), os.path.getmtime(T + '/../abi/abi_test.h'))):
        subprocess.run([cc, '-w', '-O1', '-static', '-o', out, c, '-lpthread'], check=True)


def run(t, src, tag, libc='musl', secs=30):
    m = t.m
    mark = m.mark()
    f = '%s.%s' % (src, libc)
    m.type('curl -so /tmp/%s http://10.0.2.100:%d/%s; chmod +x /tmp/%s; k /tmp/%s\n' % (f, PORT, f, f, f))
    r = m.wait(tag + r': (PASS|FAILED)[^\n]*', secs, mark)
    lines = [l.strip() for l in m.text()[mark:].replace('@@', '\n').split('\n') if l.startswith(tag + ': ')]   # /dev/kmsg puts several on one
    if not r or r.group(1) != 'PASS':
        raise Bad('; '.join(l for l in lines if 'FAIL' in l)[:600] or 'no answer')
    return lines

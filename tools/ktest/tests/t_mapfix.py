import os, subprocess
from klib import Bad
_T = os.path.dirname(os.path.realpath(__file__)) + '/..'
if os.path.exists('/usr/bin/musl-gcc'):   # built next to the pages the guest can fetch
    subprocess.run(['musl-gcc', '-O1', '-o', _T + '/web/mapfix', _T + '/../mmfix/mapfix.c'], check=True)
STATE = 'term'
FAULTS_HANDLED = True   # the program faults on purpose and catches it
BUDGET = 60


def test(t):
    """mmap(MAP_FIXED) over a reservation behaves as on linux, after MADV_DONTNEED too (tools/mmfix)"""
    m = t.m
    mark = m.mark()
    m.type('curl -so /tmp/mapfix http://10.0.2.100:%d/mapfix; chmod +x /tmp/mapfix; /tmp/mapfix >/tmp/mf.txt; k grep -v "mapfix ok" /tmp/mf.txt\n' % PORT)
    r = m.wait(r'mapfix (PASS|FAILED) \(\d+\)', 45, mark)
    lines = [l.split('@@', 1)[-1] for l in m.text()[mark:].split('\n') if 'mapfix ' in l and 'FAIL' in l]
    if not r or r.group(1) != 'PASS':
        raise Bad('; '.join(lines)[:400] or 'no answer')


from states import PORT

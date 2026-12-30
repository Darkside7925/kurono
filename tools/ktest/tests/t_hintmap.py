import os, re, subprocess
from klib import Bad
from states import PORT
_T = os.path.dirname(os.path.realpath(__file__)) + '/..'
if os.path.exists('/usr/bin/musl-gcc'):   # built next to the pages the guest can fetch
    subprocess.run(['musl-gcc', '-O1', '-static', '-o', _T + '/web/hintmap', _T + '/../mmtest/hintmap.c'], check=True)
STATE = 'term'
BUDGET = 45


def test(t):
    """a map with a far hint does not send the maps after it to the other end (tools/mmtest/hintmap.c)"""
    m = t.m
    mark = m.mark()
    m.type('curl -so /tmp/hintmap http://10.0.2.100:%d/hintmap; chmod +x /tmp/hintmap; k /tmp/hintmap\n' % PORT)
    r = m.wait(r'hintmap (PASS|FAILED)[^\n]*', 40, mark)
    if not r or r.group(1) != 'PASS':
        raise Bad('; '.join(re.findall(r'hintmap FAIL [^\n]*', m.text()[mark:]))[:400] or 'no answer')

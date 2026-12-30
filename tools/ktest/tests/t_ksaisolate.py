import re
from klib import Bad, NotRun
STATE = 'ksec'
BUDGET = 10


def test(t):
    """while a password prompt is set aside its memory has no address the kernel can use"""
    log = open(t.state + '/boot.log', errors='replace').read()
    if 'hypervisor unavailable' in log:
        raise NotRun('no hardware virtualization here')
    bad = re.findall(r'KSA-SELFTEST: (FAIL[^\r\n]*|after re-isolate[^\r\n]*YES[^\r\n]*)', log)
    if bad:
        raise Bad('; '.join(bad))
    if 'PASS isolation' not in log:
        raise Bad('the self test did not run')

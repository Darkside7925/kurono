import re
from klib import Bad
STATE = 'pcitest'
BUDGET = 10


def test(t):
    """two cpus reading different pci config dwords never see the other's value"""
    try:
        log = open(t.state + '/boot.log', errors='replace').read()
    except OSError:
        log = t.m.text()
    m = re.search(r'\[pcitest\] (PASS|FAIL)[^\n]*', log)
    if not m:
        raise Bad('no [pcitest] result in the boot log')
    t.note += ' ' + m.group(0)
    if m.group(1) != 'PASS':
        raise Bad(m.group(0))

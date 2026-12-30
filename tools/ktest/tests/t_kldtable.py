# a build on kurono itself takes the driver table of the running system: it has to be the one this kernel was built with
import hashlib, re
from klib import Bad


def test(t):
    """`kld table` writes the driver table this kernel was built with, and kwork build stops when there is none"""
    m = t.m
    src = open(t.tree + '/kld/build/kld_match_table.cpp').read()
    rows = [l for l in src.split('\n') if l.startswith('    {')]
    nums = ''.join('0x%xu\n' % int(x, 0) for l in rows for x in re.findall(r'\b(0x[0-9a-fA-F]+|\d+)u\b', re.sub(r'"[^"]*"', '', l)))
    want = hashlib.md5(nums.encode()).hexdigest()
    mark = m.mark()
    m.type('k sh -c "kcmd kld table /tmp/tab.cpp; grep \'^    {\' /tmp/tab.cpp | grep -oE \'0x[0-9a-f]+u\' | md5sum; grep -c nullptr /tmp/tab.cpp"\n')
    r = m.expect(r'@@([0-9a-f]{32})[\s\S]*?@@end', 40, 'no table: kld table does not work', after=mark)
    if r.group(1) != want:
        raise Bad('the table differs: %s, wanted %s' % (r.group(1), want))
    t.note = '%d rows' % len(rows)
    # a tree without a table and a system that has none to give (here: no kcmd): nothing is built
    mark = m.mark()
    m.type('mkdir -p /tmp/tr/src/kernel /tmp/tr/build; echo x: > /tmp/tr/src/Makefile; sed "s/kcmd kld table/false/" $(readlink -f $(command -v kwork)) > /tmp/tr/kwork; k bash /tmp/tr/kwork build /tmp/tr; ls /tmp/tr/kld/build\n')
    r = m.expect(r'@@([\s\S]*?)@@end', 60, 'kwork did not end', after=mark)
    if 'no driver table' not in r.group(1):
        raise Bad('kwork built without a table: ' + r.group(1)[:300])


STATE, BUDGET = 'noask', 60

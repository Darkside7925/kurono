# a large file mapped or a large piece of a disk read must not stop everybody else
import os, re, subprocess
from klib import Bad

HERE = os.path.dirname(os.path.abspath(__file__))


def build(t):
    exe = os.path.join(os.path.dirname(HERE), 'web', 'maplag')
    new = '%s.%s' % (exe, os.path.basename(t.dir))       # several at once
    subprocess.check_call(['musl-gcc', '-static', '-O2', '-pthread', '-o', new, os.path.join(HERE, '..', 'data', 'maplag.c')])
    os.replace(new, exe)


def _run(t, args, limit):       # limit: the longest wait allowed, ms
    m = t.m
    build(t)
    mark = m.mark()
    m.type('k sh -c "wget -qO /tmp/ml http://10.0.2.100:%s/maplag; chmod +x /tmp/ml; /tmp/ml %s"\n' % (os.environ.get('KTEST_WEBPORT', '8500'), args))
    r = m.expect(r'@@maplag \w+ worst_ms=([\d.]+) over20=(\d+) of (\d+)', 90, 'no result', after=mark)
    text = m.text()[mark:]
    if 'WRONG' in text:
        raise Bad('wrong bytes in the mapping')
    t.note = r.group(0)[2:] + '; ' + ', '.join(re.findall(r'maplag (?:map \d+ ms|read -?\d+)', text)[:4])
    print(t.note)
    if float(r.group(1)) > limit:
        raise Bad(t.note)


def maplag_map(t):
    """mapping a 200 MB file does not hold up the other threads of the program"""
    _run(t, 'map 200', 45)


def maplag_disk(t):
    """reading 100 MB of a disk in one call does not hold up other programs"""
    _run(t, 'disk 100', 150)


STATE, BUDGET = 'noask', 120
ALONE = True      # measures waits: runs when nothing else does
TESTS = {'maplag_map': maplag_map, 'maplag_disk': maplag_disk}

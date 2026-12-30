# helpers for the kos driver tests: short output through /dev/kmsg (400 bytes per write)
import re, time
from klib import Bad


def run(m, line, timeout=40):
    mark = m.mark()
    m.type('%s 2>&1 | sed s/^/@@/ > /dev/kmsg; echo @@end > /dev/kmsg\n' % line, 0.008)
    m.expect(r'\[kmsg\] pid=\d+: @@end', timeout, 'no end of: ' + line, after=mark)
    txt = m.text()[mark:]
    out = []
    for ln in txt.split('\n'):
        # the log repeats what a program last wrote, the typed line with its @@ among it
        if '[kmsg]' not in ln:
            continue
        if '@@end' in ln:
            ln = ln.split('@@end')[0]
        for x in re.findall(r'@@(?!end)([^\n]*)', ln):
            out.append(x.strip())
    return '\n'.join(out)


def run_t(t, line, timeout=40):
    return run(t.m, line, timeout)


def stats(m):
    out = run(m, 'kos driver stats')
    d = {}
    for key in ('containers', 'grants', 'vectors', 'aliases', 'free', 'used', 'total'):
        r = re.search(key + r'=(\d+)', out)
        if r:
            d[key] = int(r.group(1))
    return d


def row(m, family):
    return run(m, 'kos driver list | grep -E "^%s | %s " | head -1' % (family, family))

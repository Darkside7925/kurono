# kos driver list / restart smoke
import time
from klib import Bad, term_cold


def run(t, line, timeout=30):
    m = t.m
    mark = m.mark()
    m.type('%s 2>&1 | sed s/^/@@/ > /dev/kmsg; echo @@end > /dev/kmsg\n' % line, 0.008)
    m.expect(r'@@end', timeout, 'no end of: ' + line, after=mark)
    import re
    return '\n'.join(x.strip() for x in re.findall(r'@@(?!end)([^\n]*)', m.text()[mark:], re.M))


def test(t):
    """kos driver list shows the families and hwsim restarts with no approval"""
    term_cold(t)
    time.sleep(0.8)
    out = run(t, "kos driver list | grep hwsim")
    if 'hwsim' not in out or 'running' not in out:
        raise Bad('hwsim not listed as running: ' + out[:300])
    out = run(t, "kos driver list | grep i2chid")
    if 'i2chid' not in out or 'touchpad' not in out:
        raise Bad('touchpad row missing: ' + out[:300])
    out = run(t, "kos driver list | grep -E 'nvme|nic '")
    if 'storage' not in out or 'network' not in out:
        raise Bad('native rows missing: ' + out[:300])
    out = run(t, "kos driver list --json | tr ',' '\n' | grep -c '\"family\":'")
    if not out.strip().isdigit() or int(out.strip()) < 30:
        raise Bad('json rows missing: ' + out[:200])
    mark = t.m.mark()
    out = run(t, "kos driver restart hwsim --wait 10")
    if 'restarted' not in out:
        raise Bad('hwsim did not restart: ' + out[:300])
    if t.m.wait(r'\[admin\] prompt', 0.2, mark):
        raise Bad('restart asked for an administrator')
    out = run(t, "kos driver restart no-such-driver")
    if 'no such driver' not in out:
        raise Bad('wrong name not refused: ' + out[:200])
    out = run(t, "kos driver restart nvme")
    if 'REFUSED' not in out or 'disk' not in out:
        raise Bad('nvme disk driver not refused: ' + out[:200])
    out = run(t, "kos driver log hwsim | tail -5")
    if 'hwsim' not in out and 'kdriver' not in out:
        raise Bad('no hwsim log lines: ' + out[:200])


STATE, BUDGET = 'wificmd', 120

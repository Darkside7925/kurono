import re
from klib import Bad
STATE = 'wifitorture'
BUDGET = 1500
# what may be said about a join that failed in a step, and what must not
NEVER = {'router-answers-late': 'auth', 'wpa3-twin-on-6ghz': 'auth', 'router-full': 'auth', 'router-without-message': 'auth', 'router-does-not-hear': 'auth'}


def test(t):
    """a bad router (late, full, silent, moving, away, wpa3 twin, key changes) and a card that closes or locks up: wi-fi is back each time, and never blames the password"""
    m = t.m
    done = m.wait(r'\[wiauto\] torture (PASS|FAIL[^\n]*)', 1480)
    log = m.text()
    steps = [l.split(' step=', 1)[1].strip() for l in log.split('\n') if '[wiauto] torture step=' in l]
    t.note += ' ' + ' | '.join(steps)
    blamed = []
    for part in log.split('[wiauto] torture begin=')[1:]:
        name = part.split()[0]
        why = re.findall(r'join failed: why=(\w+)', part.split('[wiauto] torture begin=')[0])
        if why:
            t.note += ' {%s: %s}' % (name, ','.join(why))
        if NEVER.get(name) in why:
            blamed.append(name)
    if not done:
        raise Bad('no verdict')
    if done.group(1) != 'PASS':
        raise Bad(done.group(1))
    if blamed:
        raise Bad('the password was blamed in: ' + ', '.join(blamed))

from klib import Bad
STATE = 'wifiheal'
BUDGET = 900


def test(t):
    """wi-fi comes back by itself after every way it ended on my laptop (kld hwsim)"""
    m = t.m
    done = m.wait(r'\[wiauto\] heal (PASS|FAIL[^\n]*)', 880)
    steps = [l.split(' step=', 1)[1].strip() for l in m.text().split('\n') if '[wiauto] heal step=' in l]
    t.note += ' ' + ' | '.join(steps)
    if not done:
        raise Bad('no verdict')
    if done.group(1) != 'PASS':
        raise Bad(done.group(1))

from klib import Bad
STATE = 'wifi'
ALONE = True      # its notice times grew from 0.8 s to 20 s under load and a round failed
BUDGET = 560


def test(t):
    """a stuck wi-fi link comes back by itself, an idle one is left alone (kld hwsim)"""
    m = t.m
    done = m.wait(r'\[wiauto\] stall (PASS|FAIL[^\n]*)', 540)
    rounds = [l.split('] stall ', 1)[1] for l in m.text().split('\n') if '[wiauto] stall round=' in l]
    t.note += ' ' + ' | '.join(rounds)
    if not done:
        raise Bad('no verdict')
    if done.group(1) != 'PASS':
        raise Bad(done.group(1))

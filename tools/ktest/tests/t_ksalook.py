# pictures of the administrator prompt: every kind of question, for a look by eye, and what no
# program may do to it: a false name, a false icon, hidden characters.
import os, sys, time
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
from klib import Bad
from t_secprompt import helper, prompt, deny

STATE, BUDGET = 'term', 120
OUT = os.environ.get('KSA_SHOTS', '')


def test(t):
    """the words come from the kernel, a program in /tmp called bash is not the terminal"""
    helper(t)
    m = t.m
    m.type('cp /tmp/secsend /tmp/bash\n')
    time.sleep(0.6)
    for name, line in (('packages', 'kpkg remove firefox'), ('admin', 'amdo kos kill 123456'), ('unknown', 'kos kill 999999'),
                       ('hold', 'kos set set security.ask_admin 0'), ('long', 'kos kill 999999 ' + 'word ' * 70 + 'the-end')):
        mark, nxt, r = prompt(t, line, 20)
        time.sleep(1.1)
        if OUT:
            w, h, rgb = m.screen()
            open(os.path.join(OUT, name + '.ppm'), 'wb').write(b'P6\n%d %d\n255\n' % (w, h) + rgb)
        m.key('esc', hold=0.05)
        m.expect(r'\[admin\] denied: |KSA: torn down isolated context', 8, 'Esc did not deny: ' + name, after=nxt)
        time.sleep(0.6)

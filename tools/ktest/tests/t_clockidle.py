import time
from klib import Bad
STATE = 'desk'
BUDGET = 205


def test(t):
    """an idle desktop does not write the clock state / store over and over"""
    m = t.m
    time.sleep(20.0)
    mark = m.mark()
    time.sleep(181.0)
    n = m.text()[mark:].count('[persist] saved')
    t.note += ' %d saves in 181 idle seconds' % n
    if n > 0:
        raise Bad('%d store saves on an idle desktop in 181 s' % n)

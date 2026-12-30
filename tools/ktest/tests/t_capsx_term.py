# caps lock beyond the first test: with shift, and in firefox (xkb locked modifiers)
STATE = 'term'


def caps_shift(t):
    """caps on: shift gives the small letter; digits and signs are not touched; ctrl+c still interrupts"""
    t.m.type('k echo ')
    t.m.key('caps_lock')
    t.m.type('ab')
    t.m.key('shift', 'c')
    t.m.type('1-')
    t.m.key('caps_lock')
    t.m.type(' d\n')
    t.m.expect(r'@@ABc1- d', 4, 'caps with shift typed the wrong letters')
    t.m.type('sleep 60\n')
    t.m.key('caps_lock')
    t.m.key('ctrl', 'c')
    t.m.key('caps_lock')
    t.m.type('k echo back\n')
    t.m.expect(r'@@back', 5, 'ctrl+c with caps lock on did not interrupt')


TESTS = {'caps_shift': caps_shift}

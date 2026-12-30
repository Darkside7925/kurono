# caps lock in firefox: xkb locked modifiers
STATE = 'ffin'
BUDGET = 20          # firefox answers slowly on a loaded PC


def caps_ff(t):
    """a firefox text box: caps, shift+caps, and off again"""
    t.m.click(640, 500)
    t.m.type('a')
    t.m.key('caps_lock')
    t.m.type('bc')
    t.m.key('shift', 'd')
    t.m.key('caps_lock')
    t.m.type('e')
    t.m.expect(r'title [^\n]*val_aBCde', 8, 'firefox did not get the caps lock state')


TESTS = {'caps_ff': caps_ff}

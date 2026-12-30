from klib import Bad
STATE = 'term'


def terminal(t):
    """the terminal takes typed text, runs it and prints"""
    before = t.m.screen()[2]
    t.m.type('k echo typed-$((6*7))\n')
    t.m.expect(r'@@typed-42', 4, 'no answer from the shell')
    if t.m.screen()[2] == before:
        raise Bad('nothing changed on the screen')


def keyboard_caps(t):
    """caps lock capitalises, and stops when pressed again"""
    t.m.type('k echo ')
    t.m.key('caps_lock')
    t.m.type('up')
    t.m.key('caps_lock')
    t.m.type('low ')
    t.m.key('shift', 'a')
    t.m.type('b\n')
    t.m.expect(r'@@UPlow Ab', 4, 'caps lock or shift typed the wrong letters')


TESTS = {'terminal': terminal, 'keyboard_caps': keyboard_caps}

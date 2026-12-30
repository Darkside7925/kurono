import time
from klib import Bad
STATE = 'desk'
BUDGET = 25
WHOLE = (180, 40, 1100, 720)


def quick_double_click(t):
    """eight quick double clicks on an icon, both presses inside one or two frames: every one opens"""
    m = t.m

    def press(down):
        m.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': 'left', 'down': down}}]})
    missed = 0
    m.move(51, 185)
    for k in range(8):
        time.sleep(0.7)              # further apart than a double click, so each try stands alone
        desk = m.region(*WHOLE)
        for down, gap in ((True, 0.012), (False, 0.012), (True, 0.012), (False, 0)):
            press(down)
            time.sleep(gap)
        if not m.changed(WHOLE, desk, 6.0, 0.3):          # a first launch reads the app from disk
            missed += 1
            continue
        m.wait(r'never', 0.4)
        opened = m.region(*WHOLE)          # before the keys: a quick close must not look like none
        m.key('alt', 'f4', hold=0.05)
        if not m.changed(WHOLE, opened, 3.0, 0.3):
            raise Bad('the Files window did not close')
        m.wait(r'never', 0.4)
    if missed:
        raise Bad('%d of 8 quick double clicks opened nothing' % missed)


TESTS = {'quick_double_click': quick_double_click}

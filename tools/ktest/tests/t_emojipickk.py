# the emoji picker into kurono's in-kernel terminal (kurono.r3apps=0).
import os, shutil, time
from klib import Bad
STATE = 'r3off'
BUDGET = 90


def picker_kernel(t):
    """super+. puts the emoji into the kernel terminal's line"""
    m = t.m
    m.click(51, 85, 2)
    time.sleep(3)
    m.type('echo a', gap=0.02)
    m.key('meta_l', 'dot', hold=0.08)
    time.sleep(1.5)
    m.type('rocket', gap=0.03)
    time.sleep(1.0)
    m.key('ret')
    time.sleep(1.5)
    m.type('b\n', gap=0.02)
    time.sleep(2)
    os.makedirs('$HOME/kw/semoji/proof', exist_ok=True)
    shutil.copyfile(m.snap('k'), '$HOME/kw/semoji/proof/pick_kernel.png')
    m.note = 'look at pick_kernel.png'


TESTS = {'emoji_pick_kernel': picker_kernel}

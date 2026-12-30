# Files (in-kernel build, kurono.r3apps=terminal): the same failing-middle and link checks.
import fmtest
STATE = 'termkf'
BUDGET = 120


def test(t):
    """in-kernel Files copy/move with a failing middle file and folder links"""
    fmtest.run(t, 'kernel Files')

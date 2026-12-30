# Files (ring-3 build): a failing copy in the middle keeps the source, links stay links.
import fmtest
STATE = 'term'
BUDGET = 120


def test(t):
    """Files copy/move with a failing middle file and folder links"""
    fmtest.run(t, 'ring-3 Files')

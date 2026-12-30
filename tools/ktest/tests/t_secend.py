# a prompt asked during a shutdown with the screen off must not wait for ever
from klib import Bad

STATE = 'secend'
BUDGET = 80


def test(t):
    """Ending() ends the screen wait of a prompt asked during a shutdown"""
    m = t.m
    mark = m.mark()
    m.expect(r'\[screen\] off: test', 40, 'the test screen did not go off', after=mark)
    m.expect(r'\[power\] queued restart', 10, 'the restart was not queued', after=mark)
    m.expect(r'\[ksa\] prompt look=\w+[^\n]*detail=ending prompt', 8,
             'the prompt kept waiting while the shutdown was ending', after=mark)

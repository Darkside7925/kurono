# no KBOOT.CFG on the partition (state nokboot checks the flags and the new file while it boots):
# the boot watch then confirms the start like any other
STATE = 'nokboot'
BUDGET = 150


def test(t):
    """without KBOOT.CFG: flags arrive, the file is created, the start is confirmed"""
    t.m.expect(r'\[bootcfg\] desktop confirmed', 100, 'the start was not confirmed')
    t.note = 'KBOOT.CFG created, KFLAGS.TXT read without it, start confirmed'


TESTS = {'kboot_missing': test}

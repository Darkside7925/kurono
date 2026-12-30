STATE = 'term'
BUDGET = 8


def test(t):
    """claude --version prints a version"""
    t.m.type('k claude --version\n')
    m = t.m.expect(r'@@(\d+\.\d+\.\d+)[^\n]*Claude', 20, 'claude printed no version')
    t.note = m.group(1)

# the touchpad's start is checked and mended


def test(t):
    """the touchpad driver's job got lost at the start: the check starts it three seconds after the desktop"""
    t.m.expect(r'\[tp-start\] .*START-ANEW .*job=none', 30, 'nobody noticed that the driver was never started')
    t.m.expect(r'\[tp-start\] .*TOUCHED .*new_starts=1 because=no-job', 40, 'the pad did not come back')


STATE, BUDGET = 'padlost', 90

# the touchpad's start is checked and mended


def test(t):
    """no touch brings an interrupt in the first two starts of the touchpad driver: the third one is made and works"""
    t.m.expect(r'\[tp-start\] .*TOUCHED .*new_starts=2 because=no-interrupts,no-interrupts', 90, 'the pad did not come back')


STATE, BUDGET = 'paddead', 120

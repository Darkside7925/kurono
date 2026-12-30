from hvmeas_core import measure
STATE = 'moff'
BUDGET = 420


def meas(t):
    measure(t.m, 'off', alpine=False, hyper=False)


TESTS = {'meas_off': meas}

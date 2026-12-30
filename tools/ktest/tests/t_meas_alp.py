from hvmeas_core import measure
STATE = 'malpon'
BUDGET = 420


def meas(t):
    measure(t.m, 'alp', alpine=True, hyper=True)


TESTS = {'meas_alp': meas}

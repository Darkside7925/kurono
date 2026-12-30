from hvmeas_core import measure
STATE = 'malpoff'
BUDGET = 420


def meas(t):
    measure(t.m, 'alpoff', alpine=True, hyper=False)


TESTS = {'meas_alpoff': meas}

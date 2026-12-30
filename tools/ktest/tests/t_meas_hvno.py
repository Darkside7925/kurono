from hvmeas_core import measure
STATE = 'mhvno'
BUDGET = 420


def meas(t):
    measure(t.m, 'hvno', alpine=False, hyper=True)


TESTS = {'meas_hvno': meas}

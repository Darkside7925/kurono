# a kernel worker that ended gives its place back; a full table says no
from klib import selftest


def test(t):
    """450 short kernel workers all run, on two cpus; one too many at once is refused, not lost"""
    selftest(t, 'kexitmany')


STATE, BUDGET = 'kworkers', 60

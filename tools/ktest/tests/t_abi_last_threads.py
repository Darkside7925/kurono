import abi
STATE = 'term'
BUDGET = 40
for _l in ('musl', 'glibc'):
    abi.build('last_threads', _l)


def musl(t):
    """two last threads leave at once, and the lock table runs full (musl)"""
    abi.run(t, 'last_threads', 'lastth')


def glibc(t):
    """two last threads leave at once, and the lock table runs full (glibc)"""
    abi.run(t, 'last_threads', 'lastth', 'glibc')


TESTS = {'abi_last_threads': musl, 'abi_last_threads_glibc': glibc}

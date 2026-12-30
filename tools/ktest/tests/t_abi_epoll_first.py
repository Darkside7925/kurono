import abi
STATE = 'term'
BUDGET = 40
for _l in ('musl', 'glibc'):
    abi.build('epoll_first', _l)


def musl(t):
    """epoll_wait sleeps before the event comes and is woken by the open file (musl)"""
    abi.run(t, 'epoll_first', 'epfirst')


def glibc(t):
    """epoll_wait sleeps before the event comes and is woken by the open file (glibc)"""
    abi.run(t, 'epoll_first', 'epfirst', 'glibc')


TESTS = {'abi_epoll_first': musl, 'abi_epoll_first_glibc': glibc}

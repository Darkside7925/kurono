import abi
STATE = 'term'
BUDGET = 40
for _l in ('musl', 'glibc'):
    abi.build('peek_fds', _l)


def musl(t):
    """MSG_PEEK with fds, and datagrams against the room of the ring (musl)"""
    abi.run(t, 'peek_fds', 'peekfd')


def glibc(t):
    """MSG_PEEK with fds, and datagrams against the room of the ring (glibc)"""
    abi.run(t, 'peek_fds', 'peekfd', 'glibc')


TESTS = {'abi_peek_fds': musl, 'abi_peek_fds_glibc': glibc}

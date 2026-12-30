import abi
STATE = 'term'
BUDGET = 40
for _l in ('musl', 'glibc'):
    abi.build('spawn_exec', _l)


def musl(t):
    """posix_spawn, system, popen and exec with threads alive (musl)"""
    abi.run(t, 'spawn_exec', 'spawnx')


def glibc(t):
    """posix_spawn, system, popen and exec with threads alive (glibc)"""
    abi.run(t, 'spawn_exec', 'spawnx', 'glibc')


TESTS = {'abi_spawn_exec': musl, 'abi_spawn_exec_glibc': glibc}

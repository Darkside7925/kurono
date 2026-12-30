# host test: tools/lkl/pack_klkl.sh must fail loudly and not leave a stale klkl.
import os, subprocess
from klib import Bad
STATE = None
BUDGET = 20
HERE = os.path.dirname(os.path.realpath(__file__))
TREE = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))


def test(t):
    """a failed klkl build exits nonzero and removes the old output"""
    out = t.dir + '/klkl.elf'
    open(out, 'wb').write(b'old stale server')
    env = dict(os.environ)
    env['KURONO_LKL_DIR'] = '/nonexistent-klkl-tree'
    r = subprocess.run(['sh', TREE + '/tools/lkl/pack_klkl.sh', out], env=env,
                       capture_output=True, text=True)
    if r.returncode == 0:
        raise Bad('pack_klkl.sh exited 0 on a failed build: ' + (r.stdout + r.stderr)[-300:])
    if os.path.exists(out):
        raise Bad('the old klkl output was left behind')
    if 'FAILED' not in (r.stdout + r.stderr):
        raise Bad('no loud failure message: ' + (r.stdout + r.stderr)[-300:])
    t.note = 'rc=%d, old output removed' % r.returncode

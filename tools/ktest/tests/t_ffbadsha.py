import os, re, shutil
import states
from klib import Bad, NotRun


def _badsha():
    src, dst = states.NEXT, states.NEXT_BADSHA
    if os.path.exists(dst) or not os.path.exists(src):
        return
    shutil.copyfile(src, dst)
    with open(src, 'rb') as f:
        off, flip = 0, None
        while True:
            h = f.read(512)
            if len(h) < 512 or not any(h):
                break
            name = h[:100].split(b'\0', 1)[0].decode('latin1')
            size = int(h[124:136].rstrip(b'\0 ').decode() or '0', 8)
            pad = (-size) % 512
            if size > 0 and pad >= 16 and name.startswith('firefox/'):
                flip = off + 512 + size + pad - 1
                break
            off += 512 + ((size + 511) & ~511)
    if flip is None:
        return
    with open(dst, 'r+b') as f:
        f.seek(flip)
        b = f.read(1)
        f.seek(flip)
        f.write(bytes([b[0] ^ 0x55]))


_badsha()
STATE = 'ffbadsha'
BUDGET = 25


def test(t):
    """FFNEXT.TAR of the pinned size with one byte changed is refused by its sha256, 140 starts"""
    p = t.state + '/boot.log'
    if not os.path.exists(p):
        raise NotRun('no boot log')
    log = open(p, errors='replace').read()
    v = re.search(r'\[fftl\] firefox (\d+) profile (\S+)', log)
    if not v:
        raise Bad('no firefox version line')
    t.note = 'firefox %s, profile %s' % v.groups()
    if v.group(1) != '140' or v.group(2) != 'kurono.default':
        raise Bad('the package with a bad sha256 was used: ' + t.note)
    if 'FFNEXT.TAR does not match its pinned' not in log:
        raise Bad('no reason in the log: ' + t.note)

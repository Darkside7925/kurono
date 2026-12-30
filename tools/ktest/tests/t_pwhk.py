# Account: the password tests judge by themselves. The message row must match the reference crop of
# its own text (tools/ktest/data/pwhk), and the search box must stay as it was: keys typed for the password
# fields never land in the search. PWHK_WRITE_REF=1 writes the reference crops from a run you trust.
import os, shutil, time
from klib import Bad
STATE = 'desk'
ALONE = True      # judges speed or timing: runs when nothing else does
BUDGET = 150
HERE = os.path.dirname(os.path.realpath(__file__))
REF = os.path.join(HERE, '..', 'data', 'pwhk')
PROOF = os.environ.get('PWHK_PROOF', '/tmp/kurono/hk_pw/proof')
PROMPT = (384, 240, 896, 560)
SWITCH = (1030, 386, 1078, 410)
SEARCH = (136, 144, 336, 172)
MSG_X = (560, 1122)            # the answer row ("Problem"/"Done" and its text): x span
MSG_Y = (588, 618)             # and the rows of the fixed build; the search looks in MSG_BAND
MSG_BAND = (360, 730)


def snapto(t, name):
    os.makedirs(PROOF, exist_ok=True)
    shutil.copyfile(t.m.snap(name), '%s/%s_%s.png' % (PROOF, name, time.strftime('%H%M%S')))


def same(a, b, share=0.02):
    if len(a) != len(b):
        return False
    n = sum(1 for i in range(0, len(a), 7) if a[i] != b[i])
    return n <= share * len(range(0, len(a), 7))


def crop(rgb, w, x0, y0, x1, y1):
    return b''.join(rgb[(y * w + x0) * 3:(y * w + x1) * 3] for y in range(y0, y1))


def find_message(rgb, w, ref, x0, x1, h, band):
    """where the reference text is in the band of rows: the layout differs between builds. returns the
    worst share of sampled bytes that differ at the best row (0 = identical)."""
    rows = [ref[r * (x1 - x0) * 3:(r + 1) * (x1 - x0) * 3] for r in range(0, h, 3)]
    best = (1.0, -1)
    for y in range(band[0], band[1]):
        diff = total = 0
        for k, row in enumerate(rows):
            off = ((y + k * 3) * w + x0) * 3
            cur = rgb[off:off + len(row)]
            for a, b in zip(cur[::5], row[::5]):
                total += 1
                diff += a != b
        share = diff / max(total, 1)
        if share < best[0]:
            best = (share, y)
    return best


def ref_check(t, name, ref_name):
    """the answer text must be on screen in the band below the password fields. with PWHK_WRITE_REF=1 the
    crop is written instead (from a run you trust)"""
    w, h, rgb = t.m.screen()
    x0, x1, y0, y1 = MSG_X[0], MSG_X[1], MSG_Y[0], MSG_Y[1]
    path = os.path.join(REF, ref_name)
    if os.environ.get('PWHK_WRITE_REF'):
        os.makedirs(REF, exist_ok=True)
        open(path, 'wb').write(crop(rgb, w, x0, y0, x1, y1))
        return
    if not os.path.exists(path):
        raise Bad('no reference crop %s (make one with PWHK_WRITE_REF=1)' % ref_name)
    share, y = find_message(rgb, w, open(path, 'rb').read(), x0, x1, y1 - y0, MSG_BAND)
    if share > 0.03:
        snapto(t, name)
        raise Bad('the answer is not the expected text (%s): best match %.3f at row %s' % (ref_name, share, y))


def open_users(m):
    m.click(51, 485, 2)
    m.wait(r'never', 3.0)
    m.click(200, 100)              # the person at the top of the sidebar
    m.wait(r'never', 1.0)
    m.move(760, 400)
    m.scroll(True, 20)
    m.wait(r'never', 1.5)


def fill_and_send(m, old, new, again):
    m.click(1088, 556)             # Change
    m.wait(r'never', 1.2)
    m.click(900, 556); m.type(old)
    m.click(900, 602); m.type(new)
    m.click(900, 648); m.type(again)
    m.click(1040, 692)             # Change password


def password_case(t, old, new, again, msg_ref, name):
    m = t.m
    open_users(m)
    search0 = m.region(*SEARCH)
    fill_and_send(m, old, new, again)
    m.wait(r'never', 3.0)
    snapto(t, name)
    if not same(m.region(*SEARCH), search0):
        raise Bad('keys typed for the password fields went into the search box')
    ref_check(t, name, msg_ref)


def pw_wrong(t):
    """a wrong current password: the answer is 'not right', the search box stays empty"""
    password_case(t, 'wrongpass', 'newpass1', 'newpass1', 'msg_wrong.bin', 'wrong_fail')


def pw_right(t):
    """the right current password: the answer is 'Password changed', the search box stays empty"""
    password_case(t, 'user', 'newpass1', 'newpass1', 'msg_right.bin', 'right_fail')


TESTS = {'pw_wrong': pw_wrong, 'pw_right': pw_right}

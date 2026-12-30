# firefox plays h.264 + aac, what tiktok and most video sites send.
import re, time
from klib import Bad
STATE = 'ffvideo'
ALONE = True      # judges speed or timing: runs when nothing else does
BUDGET = 45


def firefox_video(t):
    """an h.264 + aac video plays in Firefox, picture and clock, to its end"""
    m = t.m
    m.key('f5')                       # from the start, while the test looks
    mark = m.mark()
    end = time.time() + 35
    last = None
    while time.time() < end:
        m.wait(r'never', 1)
        for r in re.finditer(r'kvideo can=(\d+) mse=(\d) t=([\d.]+) shown=(\d+) of=(\d+) size=(\d+) end=(\d) err=(\d) note=(\w+)', m.text()[mark:]):
            last = r
        if last and last[7] == '1' and float(last[3]) > 7:
            break
    if not last:
        raise Bad('the page said nothing')
    can, mse, at, shown, of, size, ended, err, note = last.groups()
    t.note = 'h264 %s aac %s hevc %s mp3 %s, played %s s, %s of %s pictures shown' % (*can, at, shown, of)
    if can[:2] != '11' or mse != '1':
        raise Bad('Firefox has no h.264 or aac: ' + t.note)
    if ended != '1' or err != '0' or size != '640':
        raise Bad('the video did not play to its end: %s, err %s %s' % (t.note, err, note))
    if int(shown) < 120:
        raise Bad('too few pictures: ' + t.note)


TESTS = {'firefox_video': firefox_video}

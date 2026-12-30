import os, re, shutil, time
import callrig
from klib import Bad
STATE = None
ALONE = True      # judges speed or timing: runs when nothing else does
SECS = int(os.environ.get('KTEST_CALLSECS', '600'))
BUDGET = SECS + 300
HUNT_ONLY = True      # run by name, it lasts ten minutes


def _pick_screen(c, seen, m):
    """answer the questions; in Kurono's picker take the whole screen. returns when local tracks are up"""
    end = time.time() + 90
    while time.time() < end:
        time.sleep(1.5)
        if m.text().count('kcal got '):
            return True
        if callrig.blue(m, 806, 737) and callrig.blue(m, 852, 737):
            time.sleep(1.0)
            m.click(256, 365)
            time.sleep(0.8)
            m.click(829, 737)
            continue
        callrig.answer(c, seen)
    return False


def call_long(t):
    """two windows call each other: voice both ways, 720p camera and the shared screen, ten minutes"""
    c = callrig.Call(t, 'call.html')
    try:
        m = t.m = c.m
        m.expect(r'kcal ready', 150, 'firefox did not open the page')
        time.sleep(3)
        m.click(640, 500)
        seen = {}
        if not _pick_screen(c, seen, m):
            raise Bad('no local media: ' + ' | '.join(c.titles(r'kcal [^\n]*'))[:300])
        time.sleep(2)
        m.click(640, 560)                        # opens the second window
        end = time.time() + 60
        while time.time() < end and not re.search(r'kcal t\d+ A\d', m.text()):
            callrig.answer(c, seen)
            time.sleep(1.5)
        start = m.mark()
        t0 = time.time()
        while time.time() - t0 < SECS:
            time.sleep(10)
            callrig.answer(c, seen)
            if m.panics():
                break
        log = m.text()[start:]
        lines = [l for l in c.titles(r'kcal t\d+ [^\n]*')]
        gaps = log.count('[pulsegap]')
        free = [int(x) for x in re.findall(r'pmm_free_mb=(\d+)', log)]
        busy = [sum(map(int, r)) / 4.0 for r in re.findall(r'\[cpuload\] c0=(\d+) c1=(\d+) c2=(\d+) c3=(\d+)', log)]
        t.note = 'last: %s | first: %s | pulsegap %d, free MB %s..%s, cpu busy %% avg %.0f max %.0f' % (
            lines[-1][5:] if lines else 'none', lines[0][5:] if lines else 'none', gaps,
            free[0] if free else '?', free[-1] if free else '?', sum(busy) / len(busy) if busy else -1, max(busy) if busy else -1)
        r, words = callrig.sound_numbers(log)
        t.note = words + ' | ' + t.note
        print(words)
        if os.environ.get('KTEST_SHOTS'):
            shutil.copy(m.log, os.environ['KTEST_SHOTS'] + '/call.log')
            m.snap('end')
        if m.panics():
            raise Bad('panic: ' + m.panics()[0])
        # A vids,frames,dropped,audio_s,concealed_ms,lost,sentMB,state  then B the same
        last = lines and re.search(r'A[\d]+,[\d]+,[\d]+,(\d+),(\d+),\d+,\d+,(\w+) B(\d+),(\d+),(\d+),(\d+),(\d+),\d+,\d+,(\w+)', lines[-1])
        if not last or last[3] != 'con' or int(last[4]) < 2 or int(last[5]) < SECS:
            raise Bad('the call did not hold: ' + t.note)
        if (r['played'] < 99 or r['dry_min'] > 1) and not os.environ.get('KTEST_MEASURE'):
            raise Bad('the voices have holes: ' + t.note)
    finally:
        c.done()


TESTS = {'call_long': call_long}

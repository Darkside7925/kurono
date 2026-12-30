import os, subprocess, re
from klib import Bad

HERE = os.path.dirname(os.path.abspath(__file__))
# they compare the sound card's clock with the machine's: on a starved host the latter falls behind (127 % of
# real time on work/w-bugs alone), so nothing runs beside them
ALONE = True


def _run(t, args, secs):
    m = t.m
    exe = os.path.join(os.path.dirname(HERE), 'web', 'pulseplay')
    new = '%s.%s' % (exe, os.path.basename(t.dir))       # several at once
    subprocess.check_call(['musl-gcc', '-static', '-O2', '-o', new, os.path.join(HERE, '..', 'data', 'pulseplay.c'), '-lm'])
    os.replace(new, exe)
    mark = m.mark()
    m.type('k sh -c "wget -qO /tmp/pp http://10.0.2.100:%s/pulseplay; chmod +x /tmp/pp; /tmp/pp %d %s"\n'
           % (os.environ.get('KTEST_WEBPORT', '8500'), secs, args))
    m.expect(r'Pulse: stream open', 30, 'the player did not start', after=mark)
    m.expect(r'@@pplay wall=', secs + 40, 'the player did not finish', after=mark)
    m.wait(r'second_half_pct=[\d.]+ queued_ms=', 5, mark)
    m.wait(r'never', 1)
    text = m.text()[mark:]
    cuts = [int(x) for x in re.findall(r'\[pulsetrim\] ch=\d+ ms=(\d+)', text)]
    whole = float(re.search(r'played_pct=([\d.]+)', text).group(1))
    half = float(re.search(r'second_half_pct=([\d.]+)', text).group(1))
    queued = int(re.search(r'queued_ms=(-?\d+)', text).group(1))
    t.note = 'cuts %s, %.1f%% of real time, %.1f%% in the second half, %d ms queued at the end' % (cuts, whole, half, queued)
    print(t.note)
    return cuts, whole, half, queued


SOCK = '/system/run/user/1000/pulse/native'


def keep_unnamed(t):
    """a player that names no buffer size and keeps 450 ms queued loses no sound"""
    cuts, whole, half, queued = _run(t, '0 %s 450' % SOCK, 20)
    if cuts or not 98 <= whole <= 102:
        raise Bad(t.note)


def keep_refill(t):
    """a program that asked for 50 ms but fills up to 450 ms again after every cut is left alone after two"""
    cuts, whole, half, queued = _run(t, '50 %s 450' % SOCK, 30)
    if len(cuts) > 2 or not 98 <= half <= 102:
        raise Bad(t.note)


def keep_call(t):
    """what piles up in a call (50 ms, writes at the clock's pace, 300 ms at once after 8 s) is still cut out"""
    cuts, whole, half, queued = _run(t, '50 %s 40 300' % SOCK, 20)
    if not cuts or queued > 150:
        raise Bad(t.note)


STATE, BUDGET = 'noask', 80
TESTS = {'keep_unnamed': keep_unnamed, 'keep_refill': keep_refill, 'keep_call': keep_call}

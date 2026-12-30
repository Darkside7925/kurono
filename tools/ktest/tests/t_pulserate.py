import array, os, shutil, subprocess, time
import klib
from klib import Bad

HERE = os.path.dirname(os.path.abspath(__file__))


def sink(path):
    """what the emulated card gave its sink: (seconds from the first sound to the last,
    seconds of sound in it, dry spots of 3 ms or more) of a 16 bit stereo wav"""
    data = open(path, 'rb').read()[44:]
    left = array.array('h', data[:len(data) & ~3])[::2]
    step = 48                                    # 1 ms at 48 kHz
    quiet = [max(map(abs, left[i:i + step]), default=0) < 300 for i in range(0, len(left) - step, step)]
    if False not in quiet:
        return 0.0, 0.0, 0
    first = quiet.index(False)
    last = len(quiet) - 1 - quiet[::-1].index(False)
    body = quiet[first:last + 1]
    n, run = 0, 0
    for q in body:
        run = run + 1 if q else 0
        n += run == 3
    return len(body) / 1000.0, body.count(False) / 1000.0, n


def test(t):
    """a player with a 50 ms stream (the shape of a call's) gets real time played"""
    m = t.m
    exe = os.path.join(os.path.dirname(HERE), 'web', 'pulseplay')
    subprocess.check_call(['musl-gcc', '-static', '-O2', '-o', exe, os.path.join(HERE, '..', 'data', 'pulseplay.c'), '-lm'])
    secs, tl = int(os.environ.get('KTEST_PPSECS', 30)), int(os.environ.get('KTEST_PPTL', 50))
    mark = m.mark()
    m.type('k sh -c "wget -qO /tmp/pp http://10.0.2.100:%s/pulseplay; chmod +x /tmp/pp; /tmp/pp %d %d"\n'
           % (klib.WEB, secs, tl))
    m.expect(r'Pulse: stream open', 30, 'the player did not start', after=mark)     # sed holds its own lines back to the end
    t0 = time.time()
    m.expect(r'@@pplay wall=', secs + 40, 'the player did not finish', after=mark)
    host = time.time() - t0
    m.wait(r'never', 2)
    lines = [l[l.index('@@') + 2:].strip() for l in m.text()[mark:].split('\n') if '@@pplay' in l]
    span, sound, dry = sink(m.d + '/sound.wav')
    pct = 100 * sound / span if span else 0
    t.note = 'sink: %.1f s span, %.1f%% sound, %d dry; host %.1f s; %d [pulsegap]; %s' % (
        span, pct, dry, host, m.text()[mark:].count('[pulsegap]'), ' / '.join(lines))
    print(t.note)
    if os.environ.get('KTEST_KEEPWAV'):
        shutil.copyfile(m.d + '/sound.wav', os.environ['KTEST_KEEPWAV'] + '/pulserate.wav')
        shutil.copyfile(m.log, os.environ['KTEST_KEEPWAV'] + '/pulserate.log')
    if os.environ.get('KTEST_MEASURE'):
        return
    played = float(t.note.split('played_pct=')[1].split()[0])
    if span < secs - 5 or played < 99 or pct < 99 or dry > max(1, secs // 60):
        raise Bad(t.note)


STATE, WAV, BUDGET = 'noask', True, 150
SOLO = True      # a second machine beside it cost it a gap in the sound
ALONE = True      # judges speed or timing: runs when nothing else does

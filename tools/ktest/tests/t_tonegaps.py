import array, os, shutil
from klib import Bad


def _gaps(path):
    """(seconds of tone, gaps of 8 ms or more inside it, silent ms) of a 16 bit stereo wav"""
    data = open(path, 'rb').read()[44:]
    a = array.array('h', data[:len(data) & ~3])
    left = a[::2]
    step = 48                                    # 1 ms at 48 kHz
    quiet = [max(map(abs, left[i:i + step]), default=0) < 300 for i in range(0, len(left) - step, step)]
    if False not in quiet:
        return 0.0, 0, 0
    first = quiet.index(False)
    last = len(quiet) - 1 - quiet[::-1].index(False)
    n, ms, run = 0, 0, 0
    for q in quiet[first:last + 1]:
        if q:
            run += 1
            continue
        if run >= 8:
            n, ms = n + 1, ms + run
        run = 0
    return (last - first) / 1000.0, n, ms


def _play(t, strict):
    """firefox plays a tone while the sound pacing comes 200 ms late every 5 s: the stream must not run dry"""
    m = t.m
    mark = m.mark()
    m.click(640, 500)
    m.expect(r'ktone t=[1-9][^\n]*note=playing', 20, 'the tone did not start', after=mark)
    m.wait(r'never', 32)
    secs, n, ms = _gaps(m.d + '/sound.wav')
    if os.environ.get('KTEST_KEEPWAV'):
        shutil.copyfile(m.d + '/sound.wav', '%s/%s.wav' % (os.environ['KTEST_KEEPWAV'], os.path.basename(t.state).rsplit('-', 1)[0]))
        shutil.copyfile(m.log, '%s/%s.log' % (os.environ['KTEST_KEEPWAV'], os.path.basename(t.state).rsplit('-', 1)[0]))
    opened = [l.split('Pulse: ', 1)[1] for l in m.text().split('\n') if 'Pulse: stream open' in l]
    t.note = '%.0f s of tone, %d gaps, %d ms silent, %d [pulsegap] lines; %s' % (
        secs, n, ms, m.text().count('[pulsegap]'), opened[-1:])
    if secs < 20:
        raise Bad('no tone: ' + t.note)
    # judged by the mixer's own count (the recording also shows 10 to 30 ms of
    # silence from the emulated card either way). the client's own buffer gives
    # 6 to 8 lines in this time, the floor 0 to 2 on a loaded pc.
    if strict and m.text()[mark:].count('[pulsegap]') > 3:
        raise Bad('the stream ran dry: ' + t.note)


def test(t):
    _play(t, True)


STATE, WAV, BUDGET = 'fftone', True, 70
ALONE = True      # judges speed or timing: runs when nothing else does

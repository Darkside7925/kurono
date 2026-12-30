import array
from klib import Bad
STATE = 'player'
WAV = True
BUDGET = 14


def sound(t):
    """playing a song puts sound out of the machine"""
    m = t.m
    m.key('ret', hold=0.05)
    m.expect(r'\[media\] play [^\n]*a1\.mp3', 4, 'the song did not start')
    loud = 0
    for _ in range(40):
        m.wait(r'never', 0.1)
        try:
            data = open(m.d + '/sound.wav', 'rb').read()[44:]
        except OSError:
            continue
        a = array.array('h', data[:len(data) & ~1])
        loud = sum(1 for v in a[::16] if abs(v) > 500)
        if loud > 200:
            break
    if loud <= 200:
        raise Bad('silence: %d loud samples' % loud)


def player_next(t):
    """next, next, next walks the list"""
    m = t.m
    m.key('ret', hold=0.05)
    m.expect(r'\[media\] play [^\n]*a1\.mp3', 4, 'the song did not start')
    for n in (2, 3, 4):
        mark = m.mark()
        m.key('n', hold=0.05)
        m.expect(r'\[media\] play [^\n]*a%d\.mp3' % n, 3, 'next did not reach song %d' % n, after=mark)


def player_whole(t):
    """nothing of a song is cut out: the player keeps 450 ms queued, which is not a call's delay"""
    m = t.m
    m.key('ret', hold=0.05)
    m.expect(r'\[media\] play [^\n]*a1\.mp3', 4, 'the song did not start')
    if m.wait(r'\[pulsetrim\] ch=\d+ ms=\d+', 9):
        raise Bad('the sound server cut sound out of the song: ' + m.text().split('[pulsetrim]', 1)[1].split('\n')[0])
    if 'Pulse: stream open' not in m.text():
        raise Bad('no stream was opened')


TESTS = {'sound': sound, 'player_next': player_next, 'player_whole': player_whole}

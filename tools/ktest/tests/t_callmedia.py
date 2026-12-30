import os, re, shutil, time
import callrig
from klib import Bad
STATE = None
BUDGET = {'call_devices': 420, 'call_nocamera': 320}
HUNT_ONLY = True      # they boot from nothing with another qemu: run them by name


def _drive(t, c, shots):
    m = t.m = c.m
    m.expect(r'kmed ready', 150, 'firefox did not open the page')
    time.sleep(3)
    m.click(640, 400)
    seen, asked, end = {}, [], time.time() + 150
    while time.time() < end and not m.text().count('kmed done'):
        asked += callrig.answer(c, seen)
        time.sleep(1.0)
    if os.environ.get('KTEST_SHOTS'):
        import glob
        m.snap('end')
        for f in glob.glob(m.d + '/click*') + glob.glob(m.d + '/end*'):
            shutil.copy(f, os.environ['KTEST_SHOTS'] + '/' + shots + '_' + os.path.basename(f))
        shutil.copy(m.log, os.environ['KTEST_SHOTS'] + '/' + shots + '.log')
    return list(dict.fromkeys(c.titles())), asked


def _one(lines, key):
    return next((l for l in lines if l.startswith('kmed ' + key + ' ') or l == 'kmed ' + key), None)


def call_devices(t):
    """microphone and 720p camera through getUserMedia, with firefox's and Kurono's questions"""
    c = callrig.Call(t, 'media.html', tone=True)
    try:
        lines, asked = _drive(t, c, 'devices')
        t.note = ' | '.join(l[5:] for l in lines) + ' | asked: ' + ', '.join(asked)
        if not _one(lines, 'done'):
            raise Bad(t.note)
        for name in ('raw', 'call'):
            lv = _one(lines, name + '-level')
            # pitch and breaks are not judged: the rig's microphone is not clocked
            got = lv and re.search(r'rms=([\d.]+) peak=([\d.]+) hz=(\d+)', lv)
            if not got or float(got[1]) < 0.02:
                raise Bad('no sound from the microphone (%s): %s' % (name, t.note))
            if 'ended' not in (_one(lines, name + '-stopped') or ''):
                raise Bad('not released: ' + t.note)
        v = _one(lines, 'cam-video')
        got = v and re.search(r'size=(\d+)x(\d+) fps=([\d.]+)', v)
        if not got or (got[1], got[2]) != ('1280', '720') or float(got[3]) < 15:
            raise Bad('camera: ' + t.note)
        log = c.m.text()
        if '[AudioServer] capture close' not in log or '[camera] in use' in log.split('cam-stopped')[-1]:
            raise Bad('a device was not let go: ' + t.note)
        if 'kurono microphone' not in asked or 'kurono camera' not in asked or 'firefox' not in asked:
            raise Bad('a question did not come: ' + t.note)
    finally:
        c.done()


def call_nocamera(t):
    """a page asking for a camera on a machine with none gets NotFoundError, at once"""
    c = callrig.Call(t, 'media.html?nocam', camera=None)
    try:
        lines, asked = _drive(t, c, 'nocam')
        t.note = ' | '.join(l[5:] for l in lines) + ' | asked: ' + ', '.join(asked)
        err = _one(lines, 'nocam-err')
        if not err or 'NotFoundError' not in err:
            raise Bad(t.note)
    finally:
        pass


TESTS = {'call_devices': call_devices, 'call_nocamera': call_nocamera}

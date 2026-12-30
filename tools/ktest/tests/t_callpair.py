import json, os, re, shutil, time
import callrig, lan
from klib import Bad
STATE = None
SECS = int(os.environ.get('KTEST_PAIRSECS', '90'))
BUDGET = 2 * SECS + 500
HUNT_ONLY = True      # two machines and a bridge on this pc: run it by name, as root


def _join(c, m):
    """click, answer the questions (and the screen picker on a) until the page has its tracks"""
    seen, end = {}, time.time() + 90
    m.click(640, 400)
    while time.time() < end:
        time.sleep(1.5)
        if m.text().count('kc2 got '):
            return True
        if callrig.blue(m, 806, 737) and callrig.blue(m, 852, 737):
            time.sleep(1.0)
            m.click(256, 365)
            time.sleep(0.8)
            m.click(829, 737)
            continue
        callrig.answer(c, seen)
    return False


def _sum(sig, who, since):
    r = [json.loads(b) for t, w, b in sig.reports if w == who and t >= since]
    return r[0] if r else None, r[-1] if r else None


def _phase(t, net, name, secs):
    time.sleep(8)
    t0 = time.time()
    time.sleep(secs)
    out = []
    for who in ('a', 'b'):
        a, z = _sum(net.sig, who, t0)
        if not z:
            raise Bad('%s: machine %s stopped reporting' % (name, who))
        d = z['audio_s'] - a['audio_s']
        out.append('%s hears %d s, made up %d ms, sees %d pictures (%.1f/s, %d dropped, %d freezes), lost %d, rtt %d ms, %s' % (
            who, d, z['concealed_ms'] - a['concealed_ms'], z['frames'] - a['frames'], (z['frames'] - a['frames']) / secs,
            z['dropped'] - a['dropped'], z['freezes'] - a['freezes'], z['lost'] - a['lost'], z['rtt_ms'], z['state']))
        if z['state'] != 'connected' or d < secs // 2 or z['frames'] - a['frames'] < secs:
            raise Bad('%s: %s' % (name, out[-1]))
    return '%s: %s' % (name, '; '.join(out))


def call_pair(t):
    """two Kurono machines call each other over a bridge, once clean and once with loss and delay"""
    net = lan.Lan()
    machines = []
    try:
        for i, who in enumerate(('a', 'b')):
            c = callrig.Call(t, 'call2.html?me=' + who, disk_name=who, net=net, nicno=i)
            machines.append(c)
        for c, who in zip(machines, ('a', 'b')):
            c.m.expect(r'kc2 ready', 150, 'machine %s did not open the page' % who)
        time.sleep(3)
        t.m = machines[0].m
        for c, who in zip(machines, ('a', 'b')):
            if not _join(c, c.m):
                raise Bad('machine %s got no media: %s' % (who, ' | '.join(c.titles(r'kc2 [^\n]*'))[:200]))
        end = time.time() + 60
        while time.time() < end and not any('connected' in b for _, _, b in net.sig.reports):
            time.sleep(2)
        if not any('"connected"' in b for _, _, b in net.sig.reports):
            raise Bad('not connected: ' + ' '.join(x for x in net.sig.log if '/s?' not in x)[:600])
        notes = [_phase(t, net, 'clean', SECS)]
        lan.netem(60, 15, 3)
        notes.append(_phase(t, net, 'loss 3 %% delay 60+-15 ms', SECS))
        t.note = ' | '.join(notes)
    finally:
        if os.environ.get('KTEST_SHOTS'):
            for c, who in zip(machines, ('a', 'b')):
                shutil.copy(c.m.log, os.environ['KTEST_SHOTS'] + '/pair_%s.log' % who)
                try:
                    c.m.snap('end')
                    shutil.copy(c.m.d + '/end.png', os.environ['KTEST_SHOTS'] + '/pair_%s.png' % who)
                except Exception:
                    pass
        for c in machines:
            c.close()
        t.m = None
        net.close()


TESTS = {'call_pair': call_pair}

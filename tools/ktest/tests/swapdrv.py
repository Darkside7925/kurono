# t_swapdrv: kos swap for kld driver containers, with the device in use: a wired card (e1000), the
# simulated wi-fi radio (hwsim) and the simulated touchpad (i2chidsim).
import time, re, os, sys
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
from klib import Bad, NotRun
from states import PORT
from t_swap import G, put, pack, program, expect_in, restart


def fetch(g, name):
    out = g.sh('sh -c "wget -q -O /tmp/n.txt http://10.0.2.100:%d/swap/%s && echo got-it"' % (PORT, name), 40)
    expect_in(out, 'got-it', 'the network does not work')


def net(t):
    """the wired card's driver is swapped while it carries the network; broken ones fall back; keep survives a restart"""
    g = G(t)
    img = pack('KLD1000.ELF')
    put('e1000.same', img)
    put('small.txt', b'here\n')
    program('e1000.crash', 'abort();', 'KURONO-KLDABI:', 'kld')
    program('e1000.mute', 'for (;;) pause();', 'KURONO-KLDABI:', 'kld')
    put('e1000.junk', os.urandom(5000))
    end = time.time() + 40
    while True:
        out = g.swap('list')
        if re.search(r'e1000: running', out):
            break
        if time.time() > end:
            raise NotRun('no e1000 container: ' + out.replace('\n', ' | '))
        time.sleep(2)
    fetch(g, 'small.txt')
    for n in ('e1000.same', 'e1000.crash', 'e1000.mute', 'e1000.junk'):
        g.get(n)
    expect_in(g.swap('driver e1000 /home/user/e1000.junk'), r'not swapped.*not a program', 'junk was taken as a driver')
    t0 = time.time()
    expect_in(g.swap('driver e1000 /home/user/e1000.same'), r'swapped the e1000 driver', 'the driver swap failed')
    t.note += ' swap %.1f s;' % (time.time() - t0)
    time.sleep(3)
    fetch(g, 'small.txt')
    for n in ('e1000.crash', 'e1000.mute'):
        t0 = time.time()
        expect_in(g.swap('driver e1000 /home/user/' + n), r'not swapped.*previous driver is back', n + ' did not fall back')
        t.note += ' %s back after %.0f s;' % (n, time.time() - t0)
        time.sleep(3)
        fetch(g, 'small.txt')
    expect_in(g.swap('keep e1000'), r'kept: e1000', 'keep failed')
    restart(t, g)
    time.sleep(6)
    fetch(g, 'small.txt')
    expect_in(g.swap('back e1000'), r'back: e1000', 'going back after the restart failed')
    time.sleep(3)
    fetch(g, 'small.txt')


def join(g):
    g.sh('sh -c "printf \'kurono-hwsim-wpa2\\nkurono-hwsim-psk\\n\' > /home/user/w.txt"')
    g.sh('kos wifi connect --file /home/user/w.txt', 60)
    end = time.time() + 40
    while True:
        out = g.sh('kos wifi status')
        if 'wifi: Connected, associated: yes' in out:
            return
        if time.time() > end:
            raise Bad('not joined to the simulated access point: ' + out.replace('\n', ' | ')[:300])
        time.sleep(3)


def wifi(t):
    """the wi-fi driver is swapped while joined to a network, and the network can be joined again"""
    g = G(t)
    put('hwsim.same', pack('KLDSIM.ELF'))
    program('hwsim.mute', 'for (;;) pause();', 'KURONO-KLDABI:', 'kld')
    join(g)
    g.get('hwsim.same')
    g.get('hwsim.mute')
    t0 = time.time()
    expect_in(g.swap('driver hwsim /home/user/hwsim.same'), r'swapped the hwsim driver', 'the wi-fi driver swap failed')
    t.note += ' swap %.1f s;' % (time.time() - t0)
    join(g)
    expect_in(g.swap('driver hwsim /home/user/hwsim.mute'), r'not swapped.*previous driver is back', 'a silent wi-fi driver did not fall back')
    join(g)


def touch(t):
    """the touchpad driver is swapped while it moves the pointer; a silent one falls back"""
    g = G(t)
    put('touch.same', open(TREE + '/kld/build/i2chidsim/kld-i2chidsim.elf', 'rb').read())
    program('touch.mute', 'for (;;) pause();', 'KURONO-KLDABI:', 'kld')
    expect_in(g.swap('list'), r'i2chid: running', 'no touchpad driver')
    moved(t, g, 'before any swap')
    g.get('touch.same')
    g.get('touch.mute')
    t0 = time.time()
    expect_in(g.swap('driver i2chid /home/user/touch.same'), r'swapped the i2chid driver', 'the touchpad driver swap failed')
    t.note += ' swap %.1f s;' % (time.time() - t0)
    moved(t, g, 'after the swap')
    expect_in(g.swap('driver i2chid /home/user/touch.mute'), r'not swapped.*previous driver is back', 'a silent touchpad driver did not fall back')
    moved(t, g, 'after the fallback')


def moved(t, g, when):
    """the pointer moves by itself: the driver's finger"""
    # down to the last row: the pointer often stood in the 80 rows below 720 and "moved nothing"
    before = t.m.region(0, 40, 1280, 800)
    end = time.time() + 6
    while time.time() < end:
        time.sleep(1.0)
        if t.m.region(0, 40, 1280, 800) != before:
            return
    raise Bad('the touchpad moves nothing ' + when)


TREE = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.realpath(__file__)))))

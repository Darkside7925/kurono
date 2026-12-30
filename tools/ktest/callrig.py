# callrig.py: machines for the call tests. the system qemu (it has usb-redir for the emulated camera
# and alsa for a microphone fed from a file), booted from nothing on this build's disk.
import array, math, os, shutil, subprocess, time
import klib
from klib import Bad
from states import PORT, next_into
HERE = os.path.dirname(os.path.realpath(__file__))
WORK = os.environ.get('KTEST_HOME', '$HOME/kw/fast') + '/callrig'
QEMU = '/usr/bin/qemu-system-x86_64'
# the test pages are on http: getDisplayMedia is only there in a secure context
PREFS = 'dom.securecontext.allowlist:10.0.2.100'
CAMERA = '1234:5678'


def tone_config(hz=440):
    """an alsa setup whose capture is a steady tone read from a file, 10 minutes of it"""
    os.makedirs(WORK, exist_ok=True)
    raw = '%s/tone%d%s.raw' % (WORK, hz, 'ramp' if os.environ.get('KTEST_RAMP') else '')
    if not os.path.exists(raw):
        one = array.array('h', [int(9000 * math.sin(2 * math.pi * hz * i / 48000.0)) for i in range(48000) for _ in (0, 1)])
        if os.environ.get('KTEST_RAMP'):
            one = array.array('h', [(i % 16000) - 8000 for i in range(48000) for _ in (0, 1)])
        with open(raw, 'wb') as f:
            for _ in range(600):
                f.write(one.tobytes())
    conf = '%s/asound%d.conf' % (WORK, hz)
    open(conf, 'w').write('pcm.null { type null }\npcm.!default { type file slave.pcm "null" file "/dev/null" '
                          'infile "%s" format "raw" }\n' % raw)
    return conf


class Sound:
    """a private pulseaudio on this pc with a clock of its own: a card that plays 48,000 frames a second into a
    recording and a microphone that hears a steady tone. the alsa null device this rig had before takes and gives
    sound as fast as it is asked, several times real time, so a stream in Kurono ran dry in front of it for no
    fault of its own."""
    def __init__(self, d, hz=440):
        self.d, self.sock, self.wav = d, d + '/pulse.sock', d + '/sound.raw'
        env = dict(os.environ, HOME=d, XDG_RUNTIME_DIR=d, PULSE_RUNTIME_PATH=d, PULSE_STATE_PATH=d)
        self.env = dict(env, PULSE_SERVER='unix:' + self.sock)
        self.p = subprocess.Popen(['pulseaudio', '-n', '--daemonize=no', '--exit-idle-time=-1', '--disable-shm=yes', '--use-pid-file=no',
                                   '-L', 'module-native-protocol-unix socket=%s auth-anonymous=1' % self.sock,
                                   '-L', 'module-null-sink sink_name=card rate=48000 format=s16le channels=2',
                                   '-L', 'module-sine-source source_name=mic rate=48000 frequency=%d' % hz],
                                  env=env, stdout=subprocess.DEVNULL, stderr=open(d + '/pulse.log', 'w'))
        for _ in range(100):
            if os.path.exists(self.sock):
                break
            time.sleep(0.05)
        self.rec = subprocess.Popen(['parec', '-d', 'card.monitor', '--rate=48000', '--format=s16le', '--channels=2', '--raw', self.wav],
                                    env=self.env, stderr=subprocess.DEVNULL)

    def audiodev(self):
        return 'pa,id=a0,server=unix:%s,out.name=card,in.name=mic,out.frequency=48000,in.frequency=48000%s' % (self.sock, os.environ.get('KTEST_PAOPT', ''))

    def close(self):
        self.rec.terminate()
        self.rec.wait()
        self.p.terminate()
        self.p.wait()


def tools(tree):
    """the emulated camera and its pictures, built once"""
    emu, jpg = WORK + '/uvc_emul', WORK + '/jpg'
    src = tree + '/tools/camera/uvc_emul.c'
    os.makedirs(jpg, exist_ok=True)
    if not os.path.exists(emu) or os.path.getmtime(emu) < os.path.getmtime(src):
        subprocess.run(['sh', tree + '/tools/camera/build.sh', emu], check=True, capture_output=True)
    if not os.path.exists(jpg + '/29.jpg'):
        subprocess.run(['python3', HERE + '/camframes.py', jpg], check=True)
    return emu, jpg


def lan_host(net):
    return net.url.split('//')[1].split(':')[0]


class Call:
    """one machine with firefox on a page. camera: 'mjpeg' (720p) or None"""
    def __init__(self, t, page, camera='mjpeg', flags='', disk_name='call', extra=None, hz=440, net=None, nicno=0, tone=False):
        sig = klib.build_signature(t.tree)
        klib.use(sig)
        base = klib.roomy_disk(t.tree, sig)
        d = '%s/%s' % (t.dir, disk_name)
        os.makedirs(d, exist_ok=True)
        klib.overlay(d + '/disk.qcow2', base)
        base_url = net.url if net else 'http://10.0.2.100:%d/' % PORT
        prefs = 'dom.securecontext.allowlist:' + (lan_host(net) if net else '10.0.2.100')
        f = 'kurono.fftrace=1 kurono.ffpref=%s kurono.gui.run=firefox+%s%s %s %s' % (prefs, base_url, page, flags, os.environ.get('KTEST_CALLFLAGS', ''))
        args = ['-device', 'ich9-intel-hda', '-device', 'hda-duplex,audiodev=a0']
        self.emu, self.nicno = None, nicno
        if camera:
            emu, jpg = tools(t.tree)
            port = 17900 + os.getpid() % 90 + nicno
            self.emu = subprocess.Popen([emu, str(port)], env=dict(os.environ, CAM_MJPEG=jpg), stderr=open(d + '/uvc.log', 'w'))
            args += ['-chardev', 'socket,id=uvc,host=127.0.0.1,port=%d' % port, '-device', 'usb-redir,chardev=uvc,bus=xhci.0']
            f += ' kurono.cam.usb=' + CAMERA
        with klib.fatmount(d + '/disk.qcow2') as mnt:
            klib.put_flags(mnt, t.tree, f, d)
            next_into(mnt)
        shutil.copyfile(klib.GOLD + '/laptop.vars', d + '/vars')
        klib.path5(d + '/vars')
        t.state = '%s/%s/' % (klib.CACHE, sig)
        self.slot = klib.vm_slot()
        self.slot.__enter__()
        time.sleep(0.3)
        # qemu's own silent card keeps exact time both ways. through pulseaudio the voices can be recorded and the
        # microphone hears a tone, but qemu then hands over only 87 % of it: for listening, not for judging
        self.sound = Sound(d, hz) if os.environ.get('KTEST_AUDIO') == 'pa' else None
        env = {} if self.sound else {'ALSA_CONFIG_PATH': tone_config(hz)}
        # a test of the microphone needs sound from it: unless KTEST_AUDIO says otherwise, the alsa file
        # microphone is the tone (the call timing tests keep the silent card that is clocked exactly).
        tone_audio = 'alsa,id=a0,in.frequency=48000,out.frequency=48000' if tone and not os.environ.get('KTEST_AUDIO') else None
        self.m = klib.Machine(d, d + '/disk.qcow2', d + '/vars', d + '/ram', share=True, qemu=QEMU,
                              audio=self.sound.audiodev() if self.sound else os.environ.get('KTEST_AUDIO') or tone_audio or 'none,id=a0', env=env, extra=args + (net.nic(nicno) if net else []) + (extra or []), nonic=bool(net))
        klib.boot_menu(self.m)

    def titles(self, rx=r'kmed [^\n]*'):
        import re
        return [x.split(' — ')[0] for x in re.findall(rx, self.m.text())]

    def done(self, name='sound'):
        """the camera and the sound card go; the machine is the caller's"""
        if self.emu:
            self.emu.kill()
        if self.sound:
            self.sound.close()
            if os.environ.get('KTEST_SHOTS'):
                shutil.copy(self.sound.wav, '%s/%s.raw' % (os.environ['KTEST_SHOTS'], name))
        self.emu = self.sound = None

    def close(self):
        self.done('sound%d' % self.nicno)
        self.m.kill()
        self.slot.__exit__(None, None, None)


def sound_numbers(log):
    """what the 10 s lines of the pulse server and the pump say about a stretch of log: a dict and a sentence"""
    import re
    play = [tuple(map(int, x)) for x in re.findall(r'\[pulserate\] ch=(\d+) play permille=(\d+) written=\d+ dry=(\d+) queued_ms=(\d+)\.\.(\d+)', log)]
    # the first line of a stream covers its start, the time before the page plays into it
    seen, use = set(), []
    for l in play:
        if l[0] in seen:
            use.append(l)
        seen.add(l[0])
    rec = [int(x) for x in re.findall(r'\[pulserate\] ch=\d+ rec permille=(\d+)', log)]
    pump = [tuple(map(int, x)) for x in re.findall(r'max_gap_ms=(\d+) pace_kls_wait_max_ms=(\d+) card_dry=\d+/(\d+)ms target_ms=(\d+) hz=(\d+)', log)]
    n = len(use) or 1
    r = {'played': sum(l[1] for l in use) / 10.0 / n, 'worst': min([l[1] for l in use] or [0]) / 10.0,
         'dry_min': sum(l[2] for l in use) * 6.0 / n, 'rec': sum(rec) / 10.0 / (len(rec) or 1),
         'card_dry_ms': sum(l[2] for l in pump), 'target': sum(l[3] for l in pump) / float(len(pump) or 1), 'hz': [l[4] for l in pump]}
    s = 'sound: %.1f %% played (worst 10 s %.1f), %.1f dry a minute and stream, microphone %.1f %%, card empty %d ms, card queue %.0f ms, longest pump gap %d ms, card %s Hz' % (
        r['played'], r['worst'], r['dry_min'], r['rec'], r['card_dry_ms'], r['target'], max([l[0] for l in pump] or [0]),
        '%d..%d' % (min(r['hz']), max(r['hz'])) if pump else '?')
    return r, s


def blue(m, x, y):
    """is there a primary (blue) button of firefox at x, y"""
    w, _, rgb = m.screen()
    r, g, b = rgb[(y * w + x) * 3:(y * w + x) * 3 + 3]
    return b > 170 and r < 110 and 90 < g < 180


def answer(c, seen):
    """say yes to whatever asks: firefox's own panel, then Kurono's question. returns what was answered"""
    m, got = c.m, []
    text = m.text()
    for kind in ('microphone', 'camera'):
        n = text.count('[%s] asking the user for' % kind)
        if n > seen.get(kind, 0):
            seen[kind] = n
            time.sleep(1.0)                       # the question locks its keys for 0.7 s
            for k in ('tab', 'tab', 'ret'):
                m.key(k, hold=0.05)
                time.sleep(0.3)
            got.append('kurono ' + kind)
    # the panel's Allow button: a filled blue bar. its place moves with the address bar's icons
    w, _, rgb = m.screen()
    for y in range(200, 360, 3):
        run, start = 0, 0
        for x in range(400, 960):
            r, g, b = rgb[(y * w + x) * 3:(y * w + x) * 3 + 3]
            if b > 170 and r < 110 and 90 < g < 180:
                if not run:
                    start = x
                run += 1
            else:
                if 40 <= run <= 110:
                    break
                run = 0
        if 40 <= run <= 110:
            time.sleep(0.7)                       # firefox ignores clicks on a panel just shown
            if os.environ.get('KTEST_SHOTS'):
                m.snap('click%d' % len(seen.setdefault('clicks', [])))
                seen['clicks'].append(y)
            m.click(start + 6, y + 6)
            got.append('firefox')
            time.sleep(0.5)
            break
    return got

# states.py: the boots that get frozen. A test names one.
import os, shutil, time
from klib import Bad
PORT = int(os.environ.get('KTEST_WEBPORT', '8317'))                       # ktest serves tools/ktest/web here; the guest sees it as 10.0.2.100 (nothing else is reachable)
NEXT = os.environ.get('KTEST_FFNEXT', '$HOME/kw/fast/media/FFNEXT.TAR')
HAVE_NEXT = os.path.exists(NEXT)
MEDIA = '$HOME/kw/fast/media'     # a few short clips for the player state
PACK = os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack'
DATA = os.path.dirname(os.path.realpath(__file__)) + '/data'
OWN = os.path.dirname(NEXT)
NEXT_PROVIDED = OWN + '/FFNEXT.ASPROVIDED.TAR'
NEXT_BADSHA = OWN + '/FFNEXT.BADSHA.TAR'



def _hvalp(m):
    m.expect(r'\[vmhost\] guest agent up', 300, 'the guest agent did not come up')
    time.sleep(4)
    _term(m)


def _hvalpdeb(m):
    m.expect(r'\[vmhost\] guest agent up', 600, 'the debian guest agent did not come up')
    time.sleep(6)
    _term(m)


def _term(m):
    m.expect(r'ring-3 terminal start', 40, 'no terminal')
    time.sleep(3)
    # k CMD: run it and send its output to the serial log, each line marked @@
    mark = m.mark()
    m.type('k(){ "$@" 2>&1|sed s/^/@@/ >/dev/kmsg; echo @@end >/dev/kmsg; }\nk echo ready; clear\n')
    m.expect(r'@@ready', 15, 'the shell did not answer', after=mark)


def _nokboot(m):
    # no KBOOT.CFG: the flags must still arrive and the kernel writes the file
    m.expect(r'Boot cmdline:[^\n]*kurono\.kboottest=1', 40, 'KFLAGS.TXT did not reach the command line')
    m.expect(r'\[bootwatch\] KBOOT\.CFG was missing, created', 40, 'the kernel did not create KBOOT.CFG')
    m.expect(r'\[bootcfg\] panic path ready', 10, 'the new file does not read back')
    _term(m)


def _swapwifi(m):
    # the hwsim rig first runs its own picker steps; swaps start after its verdict
    m.expect(r'\[kldtest\] hwsimsvc (PASS|FAIL)', 120, 'the simulated radio did not finish its own test')
    _term(m)


def _player(m):
    m.expect(r'\[GUIProcess\] online', 40)
    time.sleep(5)


def _ff(m):
    m.expect(r'\[wl\] title [^\n]*kanim', 90, 'firefox did not open the page')


def _ffin(m):
    m.expect(r'\[wl\] title [^\n]*kcaps', 120, 'firefox did not open the page')


def _ffc(m):
    m.expect(r'\[wl\] title [^\n]*kclip', 120, 'firefox did not open the page')


def _ffv(m):
    m.expect(r'\[wl\] title [^\n]*kvideo', 120, 'firefox did not open the page')


def _fft(m):
    m.expect(r'\[wl\] title [^\n]*ktone', 120, 'firefox did not open the page')


def _ffn(m):
    m.expect(r'\[wl\] title [^\n]*kanim', 240, 'the next firefox did not open the page')


def _rtc(m):
    m.expect(r'\[wl\] title [^\n]*krtc', 240, 'firefox did not open the page')


def _dave(m):
    m.expect(r'\[wl\] title [^\n]*kdave', 240, 'firefox did not open the page')


def _share(m):
    m.expect(r'kcasttest. asked id', 60, 'kcasttest did not ask')


def _pcitest(m):
    m.expect(r'\[pcitest\] (PASS|FAIL)', 40, 'pcitest did not finish')


def _usbtest(m):
    m.expect(r'\[usbtest2\] done', 40, 'usb thread self-test did not finish')


def _devself(m):
    m.expect(r'\[devself\] done (ok|FAIL)', 40, 'device self-tests did not finish')


def _ksec(m):
    m.expect(r'KSA-SELFTEST: (?:after re-isolate|PASS \(unavail)[^\n]*', 60, 'the ksa self test did not run')


def _ffe(m):
    m.expect(r'\[wl\] title [^\n]*kemoji', 120, 'firefox did not open the page')


def _priv(m):
    m.expect(r'\[privacytest\] (ALL PASS|FAILED)', 180, 'the privacy self-test did not finish')


STATES = {
    'emterm': {'flags': 'kurono.kui.open=terminal kurono.emojibench=1 kurono.fcprof=2', 'setup': _term, 'settle': 3},
    'ffemoji': {'flags': 'kurono.fftrace=1 kurono.gui.run=firefox+http://10.0.2.100:%d/emoji.html' % PORT, 'setup': _ffe, 'settle': 8, 'room': 1, 'prealloc': 1},
    'swap':   {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.swap.trace=1', 'setup': _term, 'settle': 10},
    'hot':    {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.hot.test=1 kurono.hot.test.wait=300', 'setup': _term, 'settle': 6},
    # nothing in one piece is left below 4 gb when the swap is asked for
    'hotlow': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.hot.test=1 kurono.hot.test.wait=300 kurono.hot.test.lowfull=1', 'setup': _term, 'settle': 6},
    # room for a second kernel file on the partition
    'slot':   {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0', 'setup': _term, 'settle': 3, 'room': 1},
    'hotwait': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0', 'setup': _term, 'settle': 6},
    'hotext4': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.hot.test=1 kurono.hot.test.wait=300 kurono.ownlinux=0', 'setup': _term, 'settle': 6,
                'files': [[DATA + '/datafs_p7.cfg', 'DATAFS.CFG']]},
    'swapnet':  {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld=auto kurono.kld.take=8086:100e', 'setup': _term, 'settle': 10},
    # the start of the touchpad goes wrong, and a slow restart of the pc
    'padlost': {'flags': 'kurono.ken.enforce=0 kurono.kld.i2chid.serve=1 kurono.tp.starttest=job', 'settle': 0, 'files': [[os.path.dirname(os.path.realpath(__file__)) + '/../../kld/build/i2chidsim/kld-i2chidsim.elf', 'KLDI2C.ELF']]},
    'paddead': {'flags': 'kurono.ken.enforce=0 kurono.kld.i2chid.serve=dead', 'settle': 0, 'files': [[os.path.dirname(os.path.realpath(__file__)) + '/../../kld/build/i2chidsim/kld-i2chidsim.elf', 'KLDI2C.ELF']]},
    'paddown': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld.i2chid.serve=1 kurono.power.testslow=1', 'setup': _term, 'settle': 5, 'files': [[os.path.dirname(os.path.realpath(__file__)) + '/../../kld/build/i2chidsim/kld-i2chidsim.elf', 'KLDI2C.ELF']]},
    # a touchpad that loses one interrupt eight seconds after it starts
    'deafpad': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld=i2chid kurono.kld.i2chid.serve=deaf', 'setup': _term, 'settle': 1,
                'files': [[os.path.dirname(os.path.realpath(__file__)) + '/../../kld/build/i2chidsim/kld-i2chidsim.elf', 'KLDI2C.ELF']]},
    'kworkers': {'flags': 'kurono.kui.open=terminal kurono.kexittest=many', 'setup': _term, 'settle': 0},
    # marks of runnable tasks that come late, as on an overloaded host
    'runslow': {'flags': 'kurono.kui.open=terminal kurono.runbits=slow', 'setup': _term, 'settle': 3},
    # the card's interrupt line is over its budget again and again
    'linebudget': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld=auto kurono.kld.take=8086:100e kurono.kld.linebudget=3', 'setup': _term, 'settle': 10},
    # a driver that starts after the touchpad's and the network card's, as a graphics card's does
    'latestop': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld=auto kurono.kld.sup=1 kurono.kld.take=8086:100e kurono.kld.latetest=stop kurono.kld.sup.wifigiveup=1', 'setup': _term, 'settle': 0,
                 'files': [[os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/KLDSIM.ELF', 'KLDSIM.ELF']]},
    'latecrash': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld=auto kurono.kld.sup=1 kurono.kld.take=8086:100e kurono.kld.latetest=crash kurono.kld.sup.wifigiveup=1 kurono.faultinject=kld:hwsim:segv-always', 'setup': _term, 'settle': 0,
                 'files': [[os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/KLDSIM.ELF', 'KLDSIM.ELF']]},
    'lateonce': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld=auto kurono.kld.sup=1 kurono.kld.take=8086:100e kurono.kld.latetest=once kurono.kld.sup.wifigiveup=1 kurono.faultinject=kld:nouveau:segv', 'setup': _term, 'settle': 0,
                 'files': [[os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/KLDSIM.ELF', 'KLDNVID.ELF']]},
    # a late driver that exits cleanly, a first load that fails, and a parked one stopped for good
    'lateexit': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld=auto kurono.kld.sup=1 kurono.kld.take=8086:100e kurono.kld.latetest=exit kurono.kld.sup.wifigiveup=1 kurono.faultinject=kld:hwsim:exit0', 'setup': _term, 'settle': 0,
                 'files': [[os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/KLDSIM.ELF', 'KLDSIM.ELF']]},
    'latefail': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld=auto kurono.kld.sup=1 kurono.kld.take=8086:100e kurono.kld.latetest=fail kurono.kld.sup.wifigiveup=1', 'setup': _term, 'settle': 0,
                 'files': [[DATA + '/clip.mp4', 'KLDSIM.ELF']]},
    'latepark': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld=auto kurono.kld.sup=1 kurono.kld.take=8086:100e kurono.kld.latetest=park kurono.kld.sup.wifigiveup=1 kurono.faultinject=kld:hwsim:exit0', 'setup': _term, 'settle': 0,
                 'files': [[os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/KLDSIM.ELF', 'KLDSIM.ELF']]},
    # driver restart tests: a family skipped at boot, a hanging pad, the sound container
    'drvskip': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld.auto=hwsim kurono.kld.skip=hwsim', 'nonic': 1, 'setup': _term, 'settle': 6},
    'drvhang': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld=i2chid kurono.kld.i2chid.serve=1 kurono.faultinject=kld:i2chid:hang kurono.kld.sup.hang=5', 'setup': _term, 'settle': 1,
                'files': [[os.path.dirname(os.path.realpath(__file__)) + '/../../kld/build/i2chidsim/kld-i2chidsim.elf', 'KLDI2C.ELF']]},
    # a card that loses its address registers in the reset, as real ones do
    'drvreset': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld=auto kurono.kld.take=8086:10d3 kurono.kld.resetwipe=1', 'nonic': 1, 'setup': _term, 'settle': 10,
                 'extra': ['-device', 'e1000e,netdev=n0,romfile=', '-netdev', 'NETDEV']},
    'drvsnd': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld=auto kurono.kld.take=8086:2668 kurono.kld.audio=1', 'setup': _term, 'settle': 10},
    'swapwifi': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kldtest=hwsimsvc', 'setup': _swapwifi, 'settle': 4,
                 'files': [[os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/KLDSIM.ELF', 'KLDSIM.ELF']]},
    'swaptouch': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld=i2chid kurono.kld.i2chid.serve=1', 'setup': _term, 'settle': 10,
                  'files': [[os.path.dirname(os.path.realpath(__file__)) + '/../../kld/build/i2chidsim/kld-i2chidsim.elf', 'KLDI2C.ELF']]},
    # an alpine guest can be started: its disk and its kernel are on the partition
    'guest':  {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 ' + os.environ.get('KTEST_GUESTFLAGS', ''), 'setup': _term, 'settle': 3,
               'files': [[os.environ.get('KTEST_ALPINE', '$HOME/kw/whv_fast/ALPINE.IMG'), 'ALPINE.IMG'],
                         [PACK + '/ALPKERN.BIN', 'ALPKERN.BIN'], [PACK + '/ALPINIT.BIN', 'ALPINIT.BIN']]},
    'ksec':   {'flags': 'kurono.ksectest=1', 'setup': _ksec, 'settle': 1},
    'desk':   {'flags': '', 'settle': 6},
    'usbtest': {'flags': 'kurono.usbtest=1 kurono.usbtest2=1', 'setup': _usbtest, 'settle': 2},
    'devself': {'flags': 'kurono.devself=1', 'setup': _devself, 'settle': 2},
    # an approval prompt asked while the screen is locked must wait, not time out
    'secwait': {'flags': 'kurono.kui.open=terminal kurono.ksa.timeout=4', 'setup': _term, 'settle': 3},
    # the gui itself asks directly while a lock is pending: it must not wait for it
    'secdirect': {'flags': 'kurono.kui.open=terminal kurono.ksa.prompt=nocred kurono.ksa.prompt.lock=1 kurono.ksa.prompt.delay=30 kurono.ksa.timeout=4', 'setup': _term, 'settle': 2},
    # a prompt asked during a shutdown with the screen off (lid closed): the wait must end
    'secend': {'flags': 'kurono.kui.open=terminal kurono.ksa.timeout=20 kurono.ksa.endtest=1', 'setup': _term, 'settle': 2},
    'kvfs':   {'flags': 'kurono.kvfstest=1', 'settle': 1},
    'kvfsmedia': {'flags': 'kurono.kvfstest=1', 'settle': 1,
                  'files': [[MEDIA + '/a5_song.mp3', 'MEDIA/My Long Clip.mp4'],
                            [MEDIA + '/a5_song.mp3', 'MEDIA/Sub Folder/Another Clip.mp4'],
                            [MEDIA + '/a5_song.mp3', 'MEDIA/Busy Folder/First Clip.mp4'],
                            [MEDIA + '/a5_song.mp3', 'MEDIA/Busy Folder/Second Clip.mp4'],
                            [MEDIA + '/a5_song.mp3', 'MEDIA/Busy Folder/Playing Clip.mp4']]},  #
    'gterm': {'flags': 'kurono.kui.open=terminal kurono.vmlog=1', 'setup': _term, 'settle': 3,
              'files': [['$HOME/kw/whv_fast/ALPINE.IMG', 'ALPINE.IMG'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPKERN.BIN', 'ALPKERN.BIN'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPINIT.BIN', 'ALPINIT.BIN']]},
    'hvalp': {'flags': 'kurono.kui.open=terminal kurono.hyper=1 kurono.vm.smp=1 kurono.vmlog=1 kurono.vmboot=1 kurono.vmdistro=alpine', 'setup': _hvalp, 'settle': 3,
              'files': [['$HOME/kw/whv_fast/ALPINE.IMG', 'ALPINE.IMG'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPKERN.BIN', 'ALPKERN.BIN'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPINIT.BIN', 'ALPINIT.BIN']]},
    'hvalp_pvoff': {'flags': 'kurono.kui.open=terminal kurono.hyper=1 kurono.vm.smp=1 kurono.vm.pv=0 kurono.vmlog=1 kurono.vmboot=1 kurono.vmdistro=alpine', 'setup': _hvalp, 'settle': 3,
              'files': [['$HOME/kw/whv_fast/ALPINE.IMG', 'ALPINE.IMG'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPKERN.BIN', 'ALPKERN.BIN'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPINIT.BIN', 'ALPINIT.BIN']]},
    'moff': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0', 'setup': _term, 'settle': 3},
    'mhvno': {'flags': 'kurono.kui.open=terminal kurono.hyper=1 kurono.ken.enforce=0', 'setup': _term, 'settle': 3},
    'malpoff': {'flags': 'kurono.kui.open=terminal kurono.vmlog=1 kurono.ken.enforce=0', 'setup': _term, 'settle': 3,
              'files': [['$HOME/kw/whv_fast/ALPINE.IMG', 'ALPINE.IMG'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPKERN.BIN', 'ALPKERN.BIN'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPINIT.BIN', 'ALPINIT.BIN']]},
    'malpon': {'flags': 'kurono.kui.open=terminal kurono.hyper=1 kurono.vmlog=1 kurono.ken.enforce=0', 'setup': _term, 'settle': 3,
              'files': [['$HOME/kw/whv_fast/ALPINE.IMG', 'ALPINE.IMG'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPKERN.BIN', 'ALPKERN.BIN'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPINIT.BIN', 'ALPINIT.BIN']]},
    'hvno': {'flags': 'kurono.kui.open=terminal kurono.hyper=1', 'setup': _term, 'settle': 3},
    'hvboth': {'flags': 'kurono.kui.open=terminal kurono.hyper=1 kurono.vmlog=1 kurono.vmboot=1 kurono.vmdistro=alpine', 'setup': _hvalp, 'settle': 3,
              'files': [['$HOME/kw/whv_fast/ALPINE.IMG', 'ALPINE.IMG'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPKERN.BIN', 'ALPKERN.BIN'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPINIT.BIN', 'ALPINIT.BIN'],
                        ['$HOME/kw/deb13/DEBIAN.IMG', 'DEBIAN.IMG'],
                        ['$HOME/kw/deb13/DEBKERN.BIN', 'DEBKERN.BIN'],
                        ['$HOME/kw/deb13/DEBINIT.BIN', 'DEBINIT.BIN']]},
    'hvballoon': {'flags': 'kurono.kui.open=terminal kurono.hyper=1 kurono.vm.balloon=128 kurono.vmlog=1 kurono.vmboot=1 kurono.vmdistro=alpine', 'setup': _hvalp, 'settle': 3,
              'files': [['$HOME/kw/whv_fast/ALPINE.IMG', 'ALPINE.IMG'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPKERN.BIN', 'ALPKERN.BIN'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPINIT.BIN', 'ALPINIT.BIN']]},
    'hvballoon4k': {'flags': 'kurono.kui.open=terminal kurono.hyper=1 kurono.vm.balloon=128 kurono.vm.largept=0 kurono.vmlog=1 kurono.vmboot=1 kurono.vmdistro=alpine', 'setup': _hvalp, 'settle': 3,
              'files': [['$HOME/kw/whv_fast/ALPINE.IMG', 'ALPINE.IMG'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPKERN.BIN', 'ALPKERN.BIN'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPINIT.BIN', 'ALPINIT.BIN']]},
    'hvdeb': {'flags': 'kurono.kui.open=terminal kurono.hyper=1 kurono.vmlog=1 kurono.vmboot=1 kurono.vmdistro=debian', 'setup': _hvalpdeb, 'settle': 3,
              'files': [['$HOME/kw/deb13/DEBIAN.IMG', 'DEBIAN.IMG'],
                        ['$HOME/kw/deb13/DEBKERN.BIN', 'DEBKERN.BIN'],
                        ['$HOME/kw/deb13/DEBINIT.BIN', 'DEBINIT.BIN']]},
    'hvalp2': {'flags': 'kurono.kui.open=terminal kurono.hyper=1 kurono.vmlog=1 kurono.vmboot=1 kurono.vmdistro=alpine', 'setup': _hvalp, 'settle': 3,
              'files': [['$HOME/kw/whv_fast/ALPINE.IMG', 'ALPINE.IMG'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPKERN.BIN', 'ALPKERN.BIN'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPINIT.BIN', 'ALPINIT.BIN']]},
    'hvgterm': {'flags': 'kurono.kui.open=terminal kurono.hyper=1 kurono.vmlog=1', 'setup': _term, 'settle': 3,
              'files': [['$HOME/kw/whv_fast/ALPINE.IMG', 'ALPINE.IMG'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPKERN.BIN', 'ALPKERN.BIN'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPINIT.BIN', 'ALPINIT.BIN']]},
    'hvterm': {'flags': 'kurono.kui.open=terminal kurono.hyper=1 kurono.vm.smp=1', 'setup': _term, 'settle': 3,
                'files': [['$HOME/kw/whv_fast/ALPINE.IMG', 'ALPINE.IMG'],
                         [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPKERN.BIN', 'ALPKERN.BIN'],
                         [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPINIT.BIN', 'ALPINIT.BIN']]},
    'hvx2': {'flags': 'kurono.kui.open=terminal kurono.hyper=1 kurono.x2apictest=1', 'setup': _term, 'settle': 3},
    'hvdwatch': {'flags': 'kurono.kui.open=terminal kurono.hyper=1 kurono.dbgwatch=0x2A0000000000', 'setup': _term, 'settle': 3},
    'hvtsc': {'flags': 'kurono.kui.open=terminal kurono.hyper=1 kurono.tscadjust.test=1 kurono.hypertest=1', 'setup': _term, 'settle': 3},
    'hvteardown': {'flags': 'kurono.kui.open=terminal kurono.hyper=1 kurono.vmlog=1 kurono.vmboot=1 kurono.vmdistro=alpine kurono.hv.failteardown=1', 'setup': _hvalp, 'settle': 3,
              'files': [['$HOME/kw/whv_fast/ALPINE.IMG', 'ALPINE.IMG'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPKERN.BIN', 'ALPKERN.BIN'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPINIT.BIN', 'ALPINIT.BIN']]},
    'hvunmapfail': {'flags': 'kurono.kui.open=terminal kurono.hyper=1 kurono.vm.balloon=128 kurono.hv.failunmap=1 kurono.vmlog=1 kurono.vmdistro=alpine', 'setup': _term, 'settle': 3,
              'files': [['$HOME/kw/whv_fast/ALPINE.IMG', 'ALPINE.IMG'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPKERN.BIN', 'ALPKERN.BIN'],
                        [os.path.dirname(os.path.realpath(__file__)) + '/../../build/pack/ALPINIT.BIN', 'ALPINIT.BIN']]},
    'term':   {'flags': 'kurono.kui.open=terminal', 'setup': _term, 'settle': 3},
    'termkf': {'flags': 'kurono.kui.open=terminal kurono.r3apps=terminal', 'setup': _term, 'settle': 3},
    # a partition without KBOOT.CFG: the loader still reads KFLAGS.TXT (the terminal opens only then)
    'nokboot': {'flags': 'kurono.kui.open=terminal kurono.kboottest=1', 'setup': _nokboot, 'settle': 3, 'remove': ['KBOOT.CFG']},
    'player': {'flags': 'kurono.kui.open=mediaplayer', 'setup': _player, 'settle': 3,
               'files': [[MEDIA + '/a5_song.mp3', 'MEDIA/a1.mp3'], [MEDIA + '/a5_song.mp3', 'MEDIA/a2.mp3'],
                         [MEDIA + '/a5_song.mp3', 'MEDIA/a3.mp3'], [MEDIA + '/a5_song.mp3', 'MEDIA/a4.mp3']]},
    'ff':     {'flags': 'kurono.fftrace=1 kurono.wl.rate=1 kurono.gui.run=firefox+http://10.0.2.100:%d/anim.html' % PORT, 'setup': _ff, 'settle': 6, 'room': 1, 'prealloc': 1, 'ver': 2},
    'ffin':   {'flags': 'kurono.fftrace=1 kurono.gui.run=firefox+http://10.0.2.100:%d/caps.html' % PORT, 'setup': _ffin, 'settle': 6, 'room': 1, 'prealloc': 1},
    'ffclip': {'flags': 'kurono.fftrace=1 kurono.gui.run=firefox+http://10.0.2.100:%d/clip.html' % PORT, 'setup': _ffc, 'settle': 8, 'room': 1, 'prealloc': 1},
    'ffvideo': {'flags': 'kurono.fftrace=1 kurono.gui.run=firefox+http://10.0.2.100:%d/video.html' % PORT, 'setup': _ffv, 'settle': 6, 'room': 1, 'prealloc': 1},
    'fftone': {'flags': 'kurono.fftrace=1 kurono.audiotest.pacelate=200 kurono.gui.run=firefox+http://10.0.2.100:%d/tone.html' % PORT, 'setup': _fft, 'settle': 6, 'room': 1, 'prealloc': 1},
    'fftone_old': {'flags': 'kurono.fftrace=1 kurono.audiotest.pacelate=200 kurono.pulse.mintl=0 kurono.gui.run=firefox+http://10.0.2.100:%d/tone.html' % PORT, 'setup': _fft, 'settle': 6, 'room': 1, 'prealloc': 1},
    # the second firefox package (tools/media-av/mkffnext.sh), if it was built on this pc
    'ffn':    {'flags': 'kurono.fftrace=1 kurono.firefox=next kurono.wl.rate=1 kurono.gui.run=firefox+http://10.0.2.100:%d/anim.html' % PORT, 'setup': _ffn, 'settle': 6, 'room': 1, 'prealloc': 1, 'remove': ['FILLER.BIN'], 'files': [[NEXT, 'FFNEXT.TAR']]},
    'ffbad':   {'flags': 'kurono.fftrace=1 kurono.gui.run=firefox+http://10.0.2.100:%d/anim.html' % PORT, 'setup': _ff, 'settle': 6, 'room': 1, 'prealloc': 1, 'remove': ['FILLER.BIN'], 'files': [[NEXT_PROVIDED, 'FFNEXT.TAR']]},
    'ffbadsha': {'flags': 'kurono.fftrace=1 kurono.gui.run=firefox+http://10.0.2.100:%d/anim.html' % PORT, 'setup': _ff, 'settle': 6, 'room': 1, 'prealloc': 1, 'remove': ['FILLER.BIN'], 'files': [[NEXT_BADSHA, 'FFNEXT.TAR']]},
    'ffrtc':  {'flags': 'kurono.fftrace=1 kurono.gui.run=firefox+http://10.0.2.100:%d/rtc.html' % PORT, 'setup': _rtc, 'settle': 6, 'room': 1, 'prealloc': 1},
    'ffnrtc': {'flags': 'kurono.fftrace=1 kurono.firefox=next kurono.gui.run=firefox+http://10.0.2.100:%d/rtc.html' % PORT, 'setup': _rtc, 'settle': 6, 'room': 1, 'prealloc': 1, 'remove': ['FILLER.BIN'], 'files': [[NEXT, 'FFNEXT.TAR']]},
    'ffdave': {'flags': 'kurono.fftrace=1 kurono.ffpref=dom.securecontext.allowlist:10.0.2.100,media.autoplay.default:0 kurono.gui.run=firefox+http://10.0.2.100:%d/dave.html' % PORT, 'setup': _dave, 'settle': 6, 'room': 1, 'prealloc': 1},
    'share':  {'flags': 'kurono.kcasttest=1 kurono.kui.open=terminal', 'setup': _share, 'settle': 3},
    'noask':  {'flags': 'kurono.ken.enforce=0 kurono.kui.open=terminal', 'setup': _term, 'settle': 3},
    'kldfw':  {'flags': 'kurono.ken.enforce=0 kurono.kui.open=terminal kurono.kldfw.test=iwlwifi-bz-b0-fm-c0-93.ucode', 'setup': _term, 'settle': 3},
    'privtest': {'flags': 'kurono.privacytest=1', 'setup': _priv, 'settle': 2},
    'ext4':   {'flags': 'kurono.ownlinux=0', 'files': [[DATA + '/datafs_p7.cfg', 'DATAFS.CFG']], 'settle': 6},
    'r3off':  {'flags': 'kurono.r3apps=0', 'settle': 6},
    'media5': {'flags': '', 'files': [[DATA + '/clip.mp4', 'MEDIA/My Long Clip.mp4'],
                                      [DATA + '/clip.mp4', 'MEDIA/Sub Folder/Another Clip.mp4']]},
    'wifi':   {'flags': 'kurono.kld.auto=hwsim kurono.kld.hwsim.arp=1 kurono.wiauto=stall', 'nonic': 1, 'settle': 1},
    'wifiheal': {'flags': 'kurono.kld.auto=hwsim kurono.wiauto=heal', 'nonic': 1, 'settle': 1},
    'wifitorture': {'flags': 'kurono.kld.auto=hwsim kurono.wiauto=torture', 'nonic': 1, 'settle': 1},
    'wificmd': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld.auto=hwsim', 'nonic': 1, 'setup': _term, 'settle': 12},
    # a driver whose buffers lie above 4 gb, and one that loses every 3rd piece
    'dmahigh': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld=auto kurono.kld.take=8086:10d3', 'nonic': 1, 'setup': _term, 'settle': 10,
                'extra': ['-device', 'e1000e,netdev=n0,romfile=', '-netdev', 'NETDEV']},
    # a card on a shared interrupt line that sends more of them than the kernel takes in 100 ms
    'linerate': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld=auto kurono.kld.take=8086:100e kurono.kld.linerate=8', 'setup': _term, 'settle': 10},
    'dmarefuse': {'flags': 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld=auto kurono.kld.take=8086:10d3 kurono.kld.dmarefuse=3', 'nonic': 1, 'setup': _term, 'settle': 10,
                  'extra': ['-device', 'e1000e,netdev=n0,romfile=', '-netdev', 'NETDEV']},
    # needs KTEST_MEM=6G or more
    'lowmem':  {'flags': 'kurono.kld.lowtest=1', 'settle': 1},
    'pcitest': {'flags': 'kurono.pcitest=1', 'setup': _pcitest, 'settle': 1},
    # the terminal boot with the old drag preview
    # a moving page beside a terminal, every partial frame checked against a full repaint
    'ffsnap': {'flags': 'kurono.fftrace=1 kurono.gfx.scissorverify=1 kurono.kui.open=terminal kurono.gui.run=firefox+http://10.0.2.100:%d/anim.html' % PORT, 'setup': _ff, 'settle': 8, 'room': 1, 'prealloc': 1},
    'term_nosnap': {'flags': 'kurono.kui.open=terminal kurono.wm.snapanim=0', 'setup': _term, 'settle': 3},
}

def next_into(mnt):
    """the newer firefox onto a mounted KURONO partition, for tests that make their own disk"""
    if HAVE_NEXT and not os.environ.get('KTEST_FF140'):
        if os.path.exists(mnt + '/FILLER.BIN'):
            os.unlink(mnt + '/FILLER.BIN')
        shutil.copyfile(NEXT, mnt + '/FFNEXT.TAR')


# KTEST_FFNEXT=path (or the package in its usual place): every firefox state gets the newer firefox too, which is
# then what starts. KTEST_FF140=1 leaves it out: the same tests on 140.
if HAVE_NEXT and not os.environ.get('KTEST_FF140'):
    for _s in STATES.values():
        if 'gui.run=firefox' in _s['flags'] and not any(d == 'FFNEXT.TAR' for _, d in _s.get('files', [])):
            _s['files'] = _s.get('files', []) + [[NEXT, 'FFNEXT.TAR']]
            _s['remove'] = _s.get('remove', []) + ['FILLER.BIN']

# shared file-manager copy/move checks for the ring-3 and in-kernel Files apps.
import time
from klib import Bad


def sh(m, script, tmo=30):
    mark = m.mark()
    m.type("k sh -c '" + script + "'\n")
    m.expect(r'@@end', tmo, 'no end for: ' + script[:60], after=mark)
    return m.text()[mark:]


def must(m, script, want, what):
    out = sh(m, script)
    if want not in out:
        raise Bad('%s: %s' % (what, out[-400:]))


def go(m, path):
    m.key('ctrl', 'l', hold=0.2)
    time.sleep(0.3)
    m.type(path + '\n')
    time.sleep(0.8)


def run(t, tag):
    """a failing copy in the middle keeps the folder, and a link inside stays a link"""
    m = t.m
    setup = ('rm -rf /home/user/fmwork /home/user/fmoutside /home/user/.fm_failcopy; '
             'mkdir -p /home/user/fmwork/out /home/user/fmwork/src/inner /home/user/fmwork/src2/inner /home/user/fmoutside; '
             'printf aaa > /home/user/fmwork/src/a.txt; printf bbb > /home/user/fmwork/src/fail.bin; '
             'printf ccc > /home/user/fmwork/src/c.txt; printf inner > /home/user/fmwork/src/inner/in.txt; '
             'printf keep > /home/user/fmoutside/keep.txt; '
             'ln -s /home/user/fmoutside /home/user/fmwork/src/linkdir; '
             'printf ddd > /home/user/fmwork/src2/a.txt; printf eee > /home/user/fmwork/src2/inner/in.txt; '
             'ln -s /home/user/fmoutside /home/user/fmwork/src2/linkdir; touch /home/user/.fm_failcopy; echo setupok')
    out = sh(m, setup)
    if '@@setupok' not in out:
        raise Bad('setup failed: ' + out[-400:])
    mk = sh(m, 'test -f /home/user/.fm_failcopy && test -f /home/user/fmwork/src/a.txt && '
               'test -f /home/user/fmwork/src/fail.bin && test -f /home/user/fmwork/src/c.txt && '
               'test -L /home/user/fmwork/src/linkdir && echo markok || echo nomark; ls -l /home/user/fmwork/src')
    if '@@markok' not in mk:
        raise Bad('the test files were not made: ' + mk[-400:])

    m.click(51, 185, 2)          # Files icon: ring-3 or in-kernel build by the state
    time.sleep(1.5)
    go(m, '/home/user/fmwork')
    m.key('down', hold=0.05); time.sleep(0.2)      # out
    m.key('down', hold=0.05); time.sleep(0.2)      # src
    m.key('ctrl', 'x', hold=0.2); time.sleep(0.3)
    go(m, '/home/user/fmwork/out')
    m.key('ctrl', 'v', hold=0.2)
    time.sleep(2.5)

    m.key('alt', 'tab', hold=0.08)                  # back to the terminal
    time.sleep(0.8)
    must(m, 'test -f /home/user/fmwork/src/fail.bin && test -f /home/user/fmwork/src/a.txt && '
            'test -f /home/user/fmwork/src/c.txt && test -f /home/user/fmwork/src/inner/in.txt && '
            'test -f /home/user/fmwork/src/linkdir/keep.txt && echo srcstay',
         '@@srcstay', 'the failed move removed the source folder')
    must(m, 'test -f /home/user/fmwork/out/src/a.txt && test -f /home/user/fmwork/out/src/c.txt && '
            'test -f /home/user/fmwork/out/src/inner/in.txt && test -L /home/user/fmwork/out/src/linkdir && '
            'readlink /home/user/fmwork/out/src/linkdir && echo dstgood',
         '@@/home/user/fmoutside', 'links or the copies before the failure are wrong')
    must(m, 'test ! -e /home/user/fmwork/out/src/fail.bin && echo nofail', '@@nofail',
         'the failed file was left in the destination')

    # a complete move still removes the source and keeps the link a link
    m.key('alt', 'tab', hold=0.08)
    time.sleep(0.8)
    go(m, '/home/user/fmwork')
    m.key('down', hold=0.05); time.sleep(0.2)      # out
    m.key('down', hold=0.05); time.sleep(0.2)      # src
    m.key('down', hold=0.05); time.sleep(0.2)      # src2
    m.key('ctrl', 'x', hold=0.2); time.sleep(0.3)
    go(m, '/home/user/fmwork/out')
    m.key('ctrl', 'v', hold=0.2)
    time.sleep(2.5)
    m.key('alt', 'tab', hold=0.08)
    time.sleep(0.8)
    must(m, 'test ! -e /home/user/fmwork/src2 && test -f /home/user/fmwork/out/src2/a.txt && '
            'test -f /home/user/fmwork/out/src2/inner/in.txt && test -L /home/user/fmwork/out/src2/linkdir && '
            'test -f /home/user/fmoutside/keep.txt && readlink /home/user/fmwork/out/src2/linkdir && echo goodmove',
         '@@/home/user/fmoutside', 'the good move failed or the link was lost: ' + tag)
    t.note = tag + ': failed middle copy kept the source; good move kept the link'

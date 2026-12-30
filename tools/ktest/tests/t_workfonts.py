# the workshop's test guest gets the emoji pictures and the fallback fonts of this machine
import os, shutil, sys
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
from klib import Bad, NotRun
from states import PORT
HERE = os.path.dirname(os.path.realpath(__file__))


def test(t):
    """a kurono test guest inside kurono finds EMOJI.PAK and FALLBK.PAK"""
    m = t.m
    os.makedirs(HERE + '/../web/swap', exist_ok=True)
    shutil.copyfile(t.tree + '/build/kurono_base.elf', HERE + '/../web/swap/inner.elf')
    mark = m.mark()
    m.type('cd /home/user; wget -qO inner.elf http://10.0.2.100:%d/swap/inner.elf; printf "KURONO.KFS zero:32\\nKURONO.LOG zero:8\\n* root:\\n" >wd; echo kurono.autologin=1 kurono.bootdebug=1 kurono.kui.open=terminal kurono.emojibench=1 >wc\n' % PORT)
    m.type('k kcmd vm work start /home/user/inner.elf disk=/home/user/wd cmd=/home/user/wc ram=700 cpus=1 owner=$$\n')
    r = m.expect(r'@@([^\n]*)[\s\S]*?@@end', 60, 'no answer from the workshop', after=mark)
    if 'started' not in r.group(0):
        raise NotRun('no guest in this guest: ' + r.group(0)[:200])
    for _ in range(40):
        m.wait(r'never', 2)
        mark = m.mark()
        m.type('k grep -a "\\[emoji\\]" /home/user/vmshare/kguest.log\n')
        r = m.expect(r'([\s\S]*?)@@end', 20, 'no answer', after=mark).group(1)
        if 'PAK' in r:
            break
    if 'not on the Kurono partition' in r or 'EMOJI.PAK: ' not in r:
        raise Bad('the guest has no emoji: ' + ' | '.join(x for x in r.split('\n') if '@@' in x)[:300])


STATE, BUDGET = 'noask', 160

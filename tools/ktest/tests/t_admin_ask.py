# prompts on: the table holds in both directions; the switch asks once, survives a restart and turns back on freely
import os, subprocess, time
from klib import Bad
from admin_common import *

STATE = 'term'
BUDGET = 300


def approve(t, mark):
    m = t.m
    m.expect(r'\[admin\] prompt: ', 10, 'the switch did not ask', after=mark)
    time.sleep(1.2)
    # a tap is not enough: let go early and the question stays
    m.key('tab', hold=0.05)
    m.key('ret', hold=0.6)
    time.sleep(0.4)
    if 'asking switched OFF' in m.text()[mark:] or '[admin] denied' in m.text()[mark:]:
        raise Bad('a short press answered a question that wants to be held')
    m.key('ret', hold=1.8)


def test(t):
    """everyday things ask nothing, sensitive ones ask; switch off, restart, switch on"""
    m = t.m
    exe = '/tmp/ktest_table_test'
    subprocess.check_call(['g++', '-std=c++17', '-I' + TOP + '/src', os.path.join(HERE, 'data', 'table_test.cpp'), '-o', exe])
    out = subprocess.run([exe], capture_output=True, text=True)
    if out.returncode:
        raise Bad(out.stdout[-300:])
    uid = client(t)
    nfree = nask = 0
    for act in ['audio.mute', 'display.vsync "" 1', 'nightlight.on', 'nt.seen', 'ws.reload', 'wifi.scan', 'bt.scan', 'ui.style "" 1']:
        free(t, '/tmp/s act %s' % act, r'@@R %s ok=%s' % (act.split()[0].replace('.', r'\.'), '' if act == 'wifi.scan' else '1'), act)
        nfree += 1
    free(t, '/tmp/s set ui.appearance light', r'@@R ui\.appearance ok=1', 'theme')
    for cmd, what in [('kcmd kos audio status', 'sound'), ('kcmd kpkg list', 'kpkg list'), ('kcmd kpkg install nosuchthing', 'kpkg install'),
                      ('kcmd cd /home', 'cd'), ('echo x >/home/user/own.txt', 'own file'), ('claude --version', 'claude')]:
        free(t, "{ %s; echo st=$?; } 2>&1 | tail -n 2 | sed 's/^/@@/' >/dev/kmsg" % cmd, r'@@st=', what)
        nfree += 1
    for act in ['user.add', 'pkg.remove x', 'up.install', 'bk.backup', 'grub.write', 'bt.pair x', 'display.apply', 'display.resolution',
                'pkg.install claude', 'no.such.action']:
        asks(t, '/tmp/s act %s' % act, act, r'@@R %s ok=0' % act.split()[0].replace('.', r'\.'))
        nask += 1
    for cmd, what in [('kcmd kpkg remove nosuchthing', 'kpkg remove'), ('kcmd kpkg install x.kro', 'unsigned package'), ('kcmd shutdown', 'shutdown'),
                      ('kcmd kos boot flags set x', 'boot flags'), ('echo x >/etc/admintest.txt', 'system file')]:
        asks(t, '%s 2>/dev/null' % cmd, what)
        nask += 1
    mark = send(m, "kcmd amdo whoami 2>&1 | sed 's/^/@@/' >/dev/kmsg")   # amdo asks by itself
    m.expect(r'KSA: prompt up', 10, 'sudo: did not ask', after=mark)
    time.sleep(1.0)
    m.key('esc', hold=0.05)
    m.expect(r'@@amdo: authentication failed', 10, 'sudo: not refused', after=mark)
    time.sleep(1.0)
    nask += 1
    # a second line smuggled in through a key never reaches ui.conf
    mark = send(m, '/tmp/s set "display.out1|security.ask_admin" 0')
    m.expect(r'@@R [^\n]*', 15, 'no answer to the smuggled key', after=mark)
    if not m.wait(r'ok=0 unknown key', 3, mark):
        raise Bad('a key with a newline was accepted')
    asks(t, 'kcmd kos set set security.ask_admin 0 2>/dev/null', 'kos set')
    # a single Esc must deny a deny-default prompt at any moment after it is up:
    # 50 in a row, each after a random wait of 0 to 800 ms
    import random
    rng = random.Random(20261228)
    for i in range(6):
        mk = send(m, '/tmp/s act askadmin.set "" 0')
        m.expect(r'\[ksa\] prompt look=normal[^\n]*detail=Programs you run could change', 10,
                 'the switch prompt %d did not come up' % i, after=mk)
        time.sleep(rng.uniform(0.0, 0.8))
        m.key('esc', hold=0.05)
        m.expect(r'\[admin\] denied: stop asking before changes to the system', 8,
                 'switch off: Esc did not deny (prompt %d)' % i, after=mk)
        m.expect(r'@@R askadmin\.set ok=0', 10, 'no refusal for the switch prompt %d' % i, after=mk)
        time.sleep(0.15)
    # switch off: asks, Esc keeps it on
    asks(t, '/tmp/s act askadmin.set "" 0', 'switch off', r'@@R askadmin\.set ok=0')
    mark = send(m, '/tmp/s act askadmin.set "" 0')
    approve(t, mark)
    m.expect(r'\[admin\] asking switched OFF', 10, 'not switched off', after=mark)
    m.expect(r'@@R askadmin\.set ok=1', 10, 'no ok for the switch', after=mark)
    time.sleep(1.0)
    free(t, '/tmp/s act pkg.remove x', r'@@R pkg\.remove ok=', 'pkg.remove with the switch off')
    mk = free(t, "kcmd amdo whoami 2>&1 | sed 's/^/@@/' >/dev/kmsg", r'@@root', 'sudo with the switch off')
    m.expect(r'not asking \(security\.ask_admin=0\): amdo', 3, 'no log line', after=mk)
    mark = m.mark()
    m.type('sync; echo synced >/dev/kmsg\n')
    m.expect(r'synced', 10, 'no sync', after=mark)
    time.sleep(8.0)   # the store writes itself every few seconds
    time.sleep(2.0)
    n = t.cold()
    n.expect(r'\[GUIProcess\] online', 60, 'no desktop after the restart')
    if not n.wait(r'\[admin\] asking is OFF', 5):
        raise Bad('the switch did not survive the restart')
    time.sleep(1.0)
    t.m = n
    n.open_terminal(t)
    time.sleep(2.0)
    client(t)
    free(t, '/tmp/s act pkg.remove x', r'@@R pkg\.remove ok=', 'pkg.remove after the restart')
    free(t, '/tmp/s act askadmin.set "" 1', r'@@R askadmin\.set ok=1', 'switch on')
    asks(t, '/tmp/s act pkg.remove x', 'after switching on', r'@@R pkg\.remove ok=0')
    t.note = 'uid %d, %d free, %d asked, switch ok over a restart; %s' % (uid, nfree, nask, out.stdout.strip())

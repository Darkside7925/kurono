# kurono.ken.enforce=0: nothing at all asks, and every pass leaves one log line
import time
from klib import Bad
from admin_common import *

STATE = 'noask'
BUDGET = 200


def test(t):
    """with the flag: settings actions, sudo, kpkg, claude, disk, system files and power ask nothing"""
    m = t.m
    client(t)
    n = 0
    for act in ['user.add', 'user.setadmin', 'pkg.remove x', 'pkg.install nosuchthing', 'up.install', 'bk.backup', 'grub.write',
                'bt.pair x', 'display.resolution', 'kls.start', 'own.discard', 'no.such.action', 'cam.set', 'mic.set']:
        free(t, '/tmp/s act %s' % act, r'@@R %s ok=' % act.split()[0].replace('.', r'\.'), act)
        n += 1
    free(t, '/tmp/s act diskguard.set "" 0', r'@@R diskguard\.set ok=', 'diskguard off')
    mark = send(m, "{ su -c id; sudo id; kcmd sudo whoami; echo st=$?; } 2>&1 </dev/null | sed 's/^/@@su /' >/dev/kmsg")
    m.expect(r'@@su st=', 20, 'su and sudo gave no answer', after=mark)
    time.sleep(0.5)
    for cmd, what in [('kcmd amdo whoami', 'sudo'), ('kcmd kos kill 999999', 'kos kill'), ('kcmd kpkg install nosuchthing', 'kpkg install'),
                      ('kcmd kpkg remove nosuchthing', 'kpkg remove'), ('kcmd kpkg install claude --help', 'kpkg claude'),
                      ('echo x >/etc/kurono/admintest.txt', 'system file'), ('head -c1 /dev/nvme0n1 >/dev/null', 'raw disk'),
                      ('kcmd kos boot flags set x', 'boot flags'), ('claude --version', 'claude'), ('opencode --version', 'opencode')]:
        free(t, "{ %s; echo st=$?; } 2>&1 | tail -n 2 | sed 's/^/@@/' >/dev/kmsg" % cmd, r'@@st=', what)
        n += 1
    log = m.text()
    if 'not asking (kurono.ken.enforce=0): amdo' not in log:
        raise Bad('no log line for sudo')
    if 'not asking (kurono.ken.enforce=0): system settings: user.add' not in log and \
       'not asking (kurono.ken.enforce=0): system settings' not in log:
        raise Bad('no log line for the settings action')
    for bad in ['approval denied', 'authentication failed', 'ok=0 denied']:
        if any(bad in l for l in log.split('\n') if '@@' in l):
            raise Bad('something was %s' % bad)
    mark = send(m, 'kcmd shutdown')
    end = time.time() + 30
    while time.time() < end and m.p.poll() is None:
        time.sleep(0.2)
    if m.wait(PROMPT, 0.1):
        raise Bad('a prompt appeared somewhere: %s' % m.wait(PROMPT, 0.1).group(0))
    t.note = '%d actions, no prompt; shutdown %s' % (n, 'powered off' if m.p.poll() is not None else 'did not power off')

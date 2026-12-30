import re
import time
from klib import Bad
STATE = 'ext4'
BUDGET = 90


def test(t):
    """an ext4 volume's own folders/files are writable per owner, group and others"""
    m = t.m
    m.open_terminal(t)
    time.sleep(1.0)
    m.type('k(){ "$@" 2>&1|sed s/^/@@/ >/dev/kmsg; echo @@end >/dev/kmsg; }\n')
    time.sleep(0.5)

    def k(cmd):
        mark = m.mark()
        m.type('k ' + cmd + '\n')
        m.expect(r'@@end', 8, 'no end for: ' + cmd, after=mark)
        return m.text()[mark:]

    def rm_check(path, prompt):
        mark = m.mark()
        m.type('k rm -r ' + path + '\n')
        if prompt:
            time.sleep(0.8)
            if '@@end' in m.text()[mark:]:
                raise Bad('no prompt for read-only ' + path)
            m.type('n\n')
            m.expect(r'@@end', 8, 'prompt did not finish for ' + path, after=mark)
        else:
            m.expect(r'@@end', 8, 'rm did not finish for ' + path, after=mark)

    def exists(path):
        mark = m.mark()
        m.type('k ls -d ' + path + '\n')
        m.expect(r'@@end', 5, 'no ls end for ' + path, after=mark)
        return ('@@' + path + '\n') in m.text()[mark:]

    # create the folders and files as the user: both are owned by user:user
    k('mkdir /home/user/p4')
    k('mkdir /home/user/p4f')
    for name, mode, chown, prompt in (
            ('own_yes', '0755', None, False),
            ('own_no', '0555', None, True),
            ('grp_yes', '0770', '0:1000', False),
            ('grp_no', '0705', '0:1000', True),
            ('oth_yes', '0007', '0:0', False),
            ('oth_no', '0005', '0:0', True)):
        p = '/home/user/p4/' + name
        k('mkdir ' + p)
        k('chmod ' + mode + ' ' + p)
        if chown:
            k('chown ' + chown + ' ' + p)
        rm_check(p, prompt)
        if exists(p) != prompt:
            raise Bad('%s (mode %s%s) left=%s expected prompt=%s' %
                      (name, mode, ' ' + chown if chown else '', exists(p), prompt))

    for name, mode, chown, prompt in (
            ('own_yes', '0644', None, False),
            ('own_no', '0444', None, True),
            ('grp_yes', '0660', '0:1000', False),
            ('grp_no', '0604', '0:1000', True),
            ('oth_yes', '0606', '0:0', False),
            ('oth_no', '0604', '0:0', True)):
        p = '/home/user/p4f/' + name
        k('touch ' + p)
        k('chmod ' + mode + ' ' + p)
        if chown:
            k('chown ' + chown + ' ' + p)
        rm_check(p, prompt)
        if exists(p) != prompt:
            raise Bad('file %s (mode %s%s) left=%s expected prompt=%s' %
                      (name, mode, ' ' + chown if chown else '', exists(p), prompt))

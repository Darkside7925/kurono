# the firmware store releases the one fat32 mount after it loads, so the shell can use it.
import re
from klib import Bad
STATE = 'kldfw'
BUDGET = 60


def test(t):
    """after the firmware store loads, mount fat32 works and umount releases it"""
    m = t.m
    try:
        text = open(t.state + '/boot.log', errors='replace').read()
    except OSError:
        text = ''
    mm = re.search(r'\[kldfw-test\] KVFS size (\d+)', text)
    if not mm or int(mm.group(1)) <= 0:
        raise Bad('the firmware store did not load its file: ' + text[-300:])
    mark = m.mark()
    m.type('clear; k kcmd mount fat32; k kcmd umount fat32; k kcmd mount fat32; echo mount_checked > /dev/kmsg\n')
    m.expect(r'\[kmsg\][^\n]*mount_checked', 20, 'mount/umount fat32 did not finish', after=mark)
    out = m.text()[mark:]
    if 'already mounted' in out:
        raise Bad('the firmware store kept the fat32 mount: ' + out[-400:])
    if out.count('browse with: fls') != 2:
        raise Bad('mount fat32 did not give a volume twice: ' + out[-400:])
    if 'fat32 volume unmounted' not in out:
        raise Bad('umount did not release the fat32 volume: ' + out[-400:])
    t.note = 'store released fat32; mount/umount/mount worked'

import re, time
import klib
from klib import Bad
STATE = 'kvfsmedia'
BUDGET = 90


def test(t):
    """deleting a folder under Videos reaches the FAT32 MEDIA folder and stays gone after a restart"""
    m = t.m
    m.expect(r'\[kvfstest\] done', 30, 'the self-test did not finish')
    bad = re.findall(r'\[kvfstest\] ([^\r\n]*): FAILED', m.text())
    if bad:
        raise Bad('; '.join(bad))
    # clean shutdown so the FAT32 writes are on the disk, then boot again without the self-test
    m.cmd('system_powerdown')
    for _ in range(200):
        if m.p.poll() is not None:
            break
        time.sleep(0.1)
    m.kill()
    with klib.fatmount(m.disk) as mnt:
        q = mnt + '/KFLAGS.TXT'
        txt = open(q, 'r', errors='replace').read()
        open(q, 'w').write(txt.replace('kurono.kvfstest=1', ''))
    n = t.cold()
    n.expect(r'\[GUIProcess\] online', 60, 'no desktop after restart')
    time.sleep(1.0)
    n.open_terminal(t)
    time.sleep(1.0)
    n.type('k(){ "$@" 2>&1|sed s/^/@@/ >/dev/kmsg; echo @@end >/dev/kmsg; }\n')
    time.sleep(0.5)
    mark = n.mark()
    n.type('k ls -1 /home/user/Videos\n')
    n.expect(r'@@end', 15, 'no end for ls', after=mark)
    out = n.text()[mark:]
    if '@@Sub Folder' in out or '@@Another Clip.mp4' in out:
        raise Bad('deleted media folder or its file came back: ' + out[-300:])
    if '@@My Long Clip.mp4' not in out:
        raise Bad('the kept media file is gone: ' + out[-300:])
    mark = n.mark()
    n.type("k sh -c 'ls -1 \"/home/user/Videos/Busy Folder\"'\n")
    n.expect(r'@@end', 15, 'no end for ls Busy Folder', after=mark)
    out = n.text()[mark:]
    for clip in ('First Clip.mp4', 'Second Clip.mp4', 'Playing Clip.mp4'):
        if '@@' + clip not in out:
            raise Bad('a refused media folder delete lost %s: %s' % (clip, out[-400:]))

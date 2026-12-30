import time
from klib import Bad
STATE = 'media5'
BUDGET = 60

OLD = 'My Long Clip.mp4'
NEW = 'A Much Longer Renamed Media Clip.mp4'
SUB = 'Sub Folder/Another Clip.mp4'


def test(t):
    """renaming and deleting files under MEDIA reaches FAT32 and survives a restart"""
    m = t.m

    def shell(mm, cmd, tmo=12):
        mark = mm.mark()
        mm.type('k ' + cmd + '\n')
        mm.expect(r'@@end', tmo, 'no end for: ' + cmd, after=mark)
        return mm.text()[mark:]

    def setup(mm):
        mm.open_terminal(t)
        time.sleep(1.0)
        mm.type('k(){ "$@" 2>&1|sed s/^/@@/ >/dev/kmsg; echo @@end >/dev/kmsg; }\n')
        time.sleep(0.5)

    setup(m)
    before = shell(m, 'ls -1 /home/user/Videos')
    if '@@' + OLD not in before or '@@Sub Folder' not in before:
        raise Bad('MEDIA files not seeded: ' + before[-300:])
    out = shell(m, 'mv "/home/user/Videos/%s" "/home/user/Videos/%s"' % (OLD, NEW))
    if "can't rename" in out or 'error' in out.lower():
        raise Bad('rename failed: ' + out[-300:])
    out = shell(m, 'rm -f "/home/user/Videos/%s"' % SUB)
    if 'error' in out.lower():
        raise Bad('delete failed: ' + out[-300:])
    now = shell(m, 'ls -1 /home/user/Videos')
    if '@@' + NEW not in now or ('@@' + OLD) in now:
        raise Bad('after rename/delete names wrong: ' + now[-300:])

    # invalid media names are refused and the file stays
    out = shell(m, 'mv "/home/user/Videos/%s" "/home/user/Videos/bad:name.mp4"' % NEW)
    if "can't rename" not in out and 'error' not in out.lower() and 'invalid' not in out.lower():
        raise Bad('invalid rename was not refused: ' + out[-300:])
    now = shell(m, 'ls -1 /home/user/Videos')
    if ('@@' + NEW) not in now or ('@@bad:name.mp4') in now:
        raise Bad('invalid rename changed the folder: ' + now[-300:])
    # an open file is in use: delete is refused until the fd closes
    out = shell(m, 'sh -c \'exec 9< "/home/user/Videos/%s"; rm -f "/home/user/Videos/%s" && echo rm0 || echo rmfail; [ -e "/home/user/Videos/%s" ] && echo still; exec 9<&-\'' % (NEW, NEW, NEW))
    if '@@rmfail' not in out or '@@still' not in out:
        raise Bad('deleting an open media file was not refused: ' + out[-300:])
    now = shell(m, 'ls -1 /home/user/Videos')
    if '@@' + NEW not in now:
        raise Bad('open media file disappeared: ' + now[-300:])

    n = t.cold()
    n.expect(r'\[GUIProcess\] online', 60, 'no desktop after restart')
    time.sleep(1.0)
    n.open_terminal(t)
    time.sleep(1.0)
    n.type('k(){ "$@" 2>&1|sed s/^/@@/ >/dev/kmsg; echo @@end >/dev/kmsg; }\n')
    time.sleep(0.5)
    after = shell(n, 'ls -1 /home/user/Videos')
    if '@@' + NEW not in after:
        raise Bad('renamed file missing after restart: ' + after[-300:])
    if ('@@' + OLD) in after:
        raise Bad('old name came back after restart: ' + after[-300:])
    sub = shell(n, 'ls -1 "/home/user/Videos/Sub Folder"')
    if 'Another Clip.mp4' in sub:
        raise Bad('deleted file came back after restart: ' + sub[-300:])

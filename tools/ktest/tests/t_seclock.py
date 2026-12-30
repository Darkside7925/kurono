
import os, subprocess, time
from klib import Bad, NotRun
from states import PORT

HERE = os.path.dirname(os.path.realpath(__file__))
WEB = os.path.join(HERE, '..', 'web')
SRC = r"""#include <fcntl.h>
#include <unistd.h>
#include <string.h>
int main(int argc, char** argv) {
    if (argc < 2) return 2;
    int fd = open("/dev/kshell", O_RDWR);
    if (fd < 0) return 1;
    long n = (long)strlen(argv[1]);
    long w = (long)write(fd, argv[1], (size_t)n);
    close(fd);
    return w == n ? 0 : 3;
}
"""

def helper(t):
    os.makedirs(WEB, exist_ok=True)
    c = os.path.join(WEB, '_secsend.%d.c' % os.getpid())
    o = c[:-2]
    with open(c, 'w') as f:
        f.write(SRC)
    try:
        subprocess.check_call(['musl-gcc', '-static', '-Os', '-s', c, '-o', o])
    except Exception as e:
        os.unlink(c)
        raise NotRun('no musl-gcc: %s' % e)
    os.replace(o, os.path.join(WEB, '_secsend.elf'))
    os.unlink(c)
    m = t.m
    mark = m.mark()
    m.type('wget -qO /tmp/secsend http://10.0.2.100:%d/_secsend.elf; chmod +x /tmp/secsend; echo secgot >/dev/kmsg\n' % PORT)
    m.expect(r'\[kmsg\][^\n]*secgot', 20, 'the helper was not fetched', after=mark)
    time.sleep(0.4)

def prompt(t, line, timeout=15):
    m = t.m
    mark = m.mark()
    m.type("/tmp/secsend '%s' &\n" % line, 0.006)
    nxt = m.mark()
    r = m.expect(r'\[ksa\] prompt look=(\w+) program=([^\r\n]*?) detail=([^\r\n]*)\r?\n', timeout, 'no prompt for: ' + line[:60], after=mark)
    return mark, nxt, r

def deny(t, mark, nxt):
    m = t.m
    time.sleep(0.5)
    m.key('esc', hold=0.05)
    m.expect(r'\[admin\] denied: ', 8, 'Esc did not deny', after=nxt)
    time.sleep(0.5)

STATE = 'secwait'
BUDGET = 60

def test(t):
    """an approval asked while the screen is locked waits, the lock keyboard works, and it shows on unlock"""
    m = t.m
    mark = m.mark()
    m.type("(sleep 5; kcmd kos kill 999999) &\n", 0.008)
    time.sleep(1.0)
    m.key('meta_l', 'l')
    m.expect(r'\[lock\] lock screen up', 5, 'the screen did not lock', after=mark)
    m.expect(r'\[admin\] prompt: ', 15, 'the approval was not asked', after=mark)
    time.sleep(6.0)        # longer than kurono.ksa.timeout=4: it must not count while locked
    txt = m.text()[mark:]
    if 'timed out' in txt or '[admin] denied' in txt:
        raise Bad('the prompt timed out or was denied while the screen was locked')
    if '[ksa] prompt look=' in txt:
        raise Bad('the prompt was shown over the lock screen')
    # the keyboard at the lock screen works while a prompt waits behind it
    m.click(640, 400)
    time.sleep(1.2)
    m.type('user\n', 0.03)
    m.expect(r'\[lock\] signed in', 10, 'the keyboard at the lock screen did not work', after=mark)
    r = m.expect(r'\[ksa\] prompt look=normal program=([^\r\n]*?) detail=([^\r\n]*)\r?\n', 10,
                 'the prompt did not come up after the unlock', after=mark)
    if 'kos kill 999999' not in r.group(2):
        raise Bad('the prompt shown after unlock is not the one that waited: ' + r.group(2))
    time.sleep(2.0)
    if 'prompt timed out' in m.text()[mark:]:
        raise Bad('the prompt timed out right after it was shown')
    m.key('esc', hold=0.05)
    m.expect(r'\[admin\] denied: ', 8, 'Esc did not deny the prompt after unlock', after=mark)

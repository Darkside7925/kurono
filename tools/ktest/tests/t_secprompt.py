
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
    if (!strcmp(argv[1], "-longpath")) {
        char path[4096]; int n = 0;
        const char* pre = "/etc/"; while (pre[n]) { path[n] = pre[n]; n++; }
        for (int c = 0; c < 3; c++) {
            if (c) path[n++] = '/';
            for (int i = 0; i < 200; i++) path[n++] = (char)('a' + c);
        }
        path[n++] = '/';
        for (int i = 0; i < 130; i++) path[n++] = 'd';
        const char* tail = "TAILMARK"; for (int i = 0; tail[i]; i++) path[n++] = tail[i];
        path[n] = 0;
        int fd = open(path, O_WRONLY | O_CREAT, 0600);
        return fd >= 0 ? 0 : 1;
    }
    const char* dev = "/dev/kshell";
    int off = 1;
    if (!strcmp(argv[1], "-kexec")) {
        if (argc < 3) return 2;
        dev = "/dev/kexec";
        off = 2;
    }
    int fd = open(dev, O_RDWR);
    if (fd < 0) return 1;
    long n = (long)strlen(argv[off]);
    long w = (long)write(fd, argv[off], (size_t)n);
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

STATE = 'term'
BUDGET = 90

def test(t):
    """the real command and the asking program are shown; a lookalike is not the kernel swap panel"""
    helper(t)
    m = t.m
    # S2: a command that merely mentions the swap command gets the ordinary prompt
    mark, nxt, r = prompt(t, 'kos kill 999999 /etc/kos swap kernel back')
    if r.group(1) != 'normal':
        raise Bad('a path with the swap words got the swap panel look')
    if 'secsend' not in r.group(2).lower():
        raise Bad('the prompt does not say which program asks: ' + r.group(2))
    d = r.group(3).strip()
    if 'kos kill 999999' not in d or 'kos swap kernel back' not in d:
        raise Bad('the prompt hides part of the command: ' + d)
    deny(t, mark, nxt)

    # S2 keeping the look: the real swap command still gets the swap panel, with its arguments
    mark, nxt, r = prompt(t, 'kos swap kernel /home/user/nothere alpha beta')
    if r.group(1) != 'swap':
        raise Bad('the real kernel swap prompt lost its look')
    d = r.group(3).strip()
    if 'kos swap kernel /home/user/nothere alpha beta' not in d:
        raise Bad('the swap prompt hides the command: ' + d)
    if 'secsend' not in r.group(2).lower():
        raise Bad('the swap prompt does not say which program asks: ' + r.group(2))
    deny(t, mark, nxt)

    # S3: amdo names every argument
    mark, nxt, r = prompt(t, 'amdo kos kill 123456')
    if 'kos kill 123456' not in r.group(3):
        raise Bad('amdo showed only the command, not its arguments: ' + r.group(3))
    if 'secsend' not in r.group(2).lower():
        raise Bad('the amdo prompt does not say which program asks: ' + r.group(2))
    m.key('esc', hold=0.05)
    time.sleep(0.2)

    # S4: runs of spaces do not hide the target, and a long command is not cut silently
    mark, nxt, r = prompt(t, 'kos' + ' ' * 150 + 'kill 999999')
    d = r.group(3).strip()
    if 'kos kill 999999' not in d:
        raise Bad('spaces hid the target of the command: ' + d)
    if '  ' in d:
        raise Bad('runs of spaces are kept in the shown text: ' + d)
    deny(t, mark, nxt)
    tail = 'x' * 180
    mark, nxt, r = prompt(t, 'kos kill 999999 ' + tail)
    d = r.group(3).strip()
    if tail not in d:
        raise Bad('a long command was cut: %d shown' % len(d))
    deny(t, mark, nxt)

    # S3/S4: amdo carries the whole command (a line can be 511 bytes), tail included
    longline = 'amdo kos kill 123456 ' + 'a' * 380 + ' TAILMARK'
    if len(longline) >= 512:
        raise Bad('test line too long for the shell')
    mark, nxt, r = prompt(t, longline, 20)
    if 'TAILMARK' not in r.group(3):
        raise Bad('a long amdo command was cut, its end is unseen: %d shown' % len(r.group(3)))
    m.key('esc', hold=0.05)
    m.expect(r'KSA: torn down isolated context', 8, 'Esc did not deny the long amdo prompt', after=nxt)
    time.sleep(0.5)

    # a long protected path is carried whole, not cut at 704 bytes
    mark = m.mark()
    m.type('/tmp/secsend -longpath &\n', 0.006)
    nxt = m.mark()
    r = m.expect(r'\[ksa\] prompt look=(\w+) program=([^\r\n]*?) detail=([^\r\n]*)\r?\n', 15,
                 'no prompt for a long protected path', after=mark)
    if 'TAILMARK' not in r.group(3):
        raise Bad('a long file path was cut, its end is unseen: %d shown' % len(r.group(3)))
    deny(t, mark, nxt)

    # a second command after a pipe is not the kernel swap command
    mark = m.mark()
    m.type("/tmp/secsend -kexec 'kos swap kernel /home/user/nothere alpha | kos kill 999999' &\n", 0.006)
    nxt = m.mark()
    r = m.expect(r'\[ksa\] prompt look=(\w+) program=([^\r\n]*?) detail=([^\r\n]*)\r?\n', 15,
                 'no prompt for the piped swap line', after=mark)
    if r.group(1) != 'normal':
        raise Bad('a piped command line got the kernel swap look')
    deny(t, mark, nxt)

# a memfd opened read-only is never written through that descriptor. Everything that is allowed
# keeps working, and firefox lives on it.
import os, subprocess, sys
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
from klib import Bad
from states import PORT

STATE, BUDGET = 'term', 60
WEB = os.path.join(os.path.dirname(os.path.realpath(__file__)), '..', 'web')
SRC = r"""#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
static int out, bad, n;
static void check(const char* what, int ok) { char b[160]; n++; if (!ok) bad++; int l = snprintf(b, sizeof b, "@@%s %s (errno %d)\n", ok ? "ok" : "BAD", what, errno); write(out, b, l); errno = 0; }
static int again(int f, int how) { char p[64]; snprintf(p, sizeof p, "/proc/self/fd/%d", f); return open(p, how | O_CLOEXEC); }
static char* m(int f, int prot, int how) { char* p = mmap(0, 8192, prot, how, f, 0); return p == MAP_FAILED ? 0 : p; }
static int rw(int f) { errno = 0; char* p = m(f, 3, MAP_SHARED); int e = errno; if (p) munmap(p, 8192); errno = e; return p != 0; }
static void give(int s, int f) { char c = 'x', b[CMSG_SPACE(4)] = {0}; struct iovec v = {&c, 1}; struct msghdr h = {0}; h.msg_iov = &v; h.msg_iovlen = 1; h.msg_control = b; h.msg_controllen = sizeof b;
  struct cmsghdr* g = CMSG_FIRSTHDR(&h); g->cmsg_level = SOL_SOCKET; g->cmsg_type = SCM_RIGHTS; g->cmsg_len = CMSG_LEN(4); memcpy(CMSG_DATA(g), &f, 4); sendmsg(s, &h, 0); }
static int take(int s) { char c, b[CMSG_SPACE(4)] = {0}; struct iovec v = {&c, 1}; struct msghdr h = {0}; h.msg_iov = &v; h.msg_iovlen = 1; h.msg_control = b; h.msg_controllen = sizeof b;
  if (recvmsg(s, &h, 0) < 1) return -1; struct cmsghdr* g = CMSG_FIRSTHDR(&h); int f = -1; if (g) memcpy(&f, CMSG_DATA(g), 4); return f; }
int main(void) {
  out = open("/dev/kmsg", O_WRONLY); int f = memfd_create("b", MFD_CLOEXEC); ftruncate(f, 8192); int r = again(f, O_RDONLY), w = again(f, O_RDWR);
  check("the memfd itself maps writable", rw(f)); check("opened again read-write maps writable", w >= 0 && rw(w));
  check("getfl of the memfd is rdwr", (fcntl(f, F_GETFL) & 3) == O_RDWR); check("getfl of the read-only one is rdonly", (fcntl(r, F_GETFL) & 3) == O_RDONLY);
  check("read-only refuses a writable shared map", !rw(r) && errno == EACCES);
  char *a = m(f, 3, MAP_SHARED), *q = m(r, PROT_READ, MAP_SHARED), *c = m(r, 3, MAP_PRIVATE); if (a) a[5000] = 42;
  check("the read-only view sees the writes", q && q[5000] == 42); check("mprotect does not make it writable", q && mprotect(q, 8192, 3) != 0 && errno == EACCES);
  check("mprotect of the writable view works", a && !mprotect(a, 8192, 1) && !mprotect(a, 8192, 3)); if (c) c[5000] = 7;
  check("a private copy is writable and stays private", c && c[5000] == 7 && a && a[5000] == 42);
  fcntl(r, F_SETFL, O_RDWR | O_NONBLOCK); check("setfl does not lift it", !rw(r)); int d = dup(r); check("a dup stays read-only", !rw(d)); int rr = again(r, O_RDWR); check("opening it again does not lift it", rr < 0 || !rw(rr));
  int s[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, s); give(s[0], r); give(s[0], f);
  pid_t k = fork(); if (!k) { bad = 0; int x = take(s[1]), y = take(s[1]); check("sent over a socket it stays read-only", x >= 0 && m(x, PROT_READ, MAP_SHARED) && !rw(x)); check("a writable one sent stays writable", y >= 0 && rw(y)); check("the inherited read-only one stays so", !rw(r)); _exit(bad); }
  int st = 0; waitpid(k, &st, 0); check("the other process", WIFEXITED(st) && !WEXITSTATUS(st));
  char b[64]; int l = snprintf(b, sizeof b, "@@ROFD bad=%d of %d\n", bad, n); write(out, b, l); return bad; }
"""


def test(t):
    """a read-only descriptor of shared memory never writes, the writable ones go on writing, also over sockets"""
    m = t.m
    subprocess.run(['musl-gcc', '-static', '-O1', '-w', '-x', 'c', '-', '-o', WEB + '/_rofd.elf'], input=SRC.encode(), check=True)
    mark = m.mark()
    m.type('wget -qO /tmp/rofd http://10.0.2.100:%d/_rofd.elf; chmod +x /tmp/rofd; /tmp/rofd\n' % PORT)
    r = m.expect(r'@@ROFD bad=(\d+) of (\d+)', 30, 'the program did not finish', after=mark)
    wrong = [l.split('@@BAD ')[1][:90] for l in m.text()[mark:].split('\n') if '@@BAD ' in l]
    if r.group(1) != '0' or wrong:
        raise Bad('; '.join(wrong) or 'bad=' + r.group(1))
    t.note += ' %s checks' % r.group(2)

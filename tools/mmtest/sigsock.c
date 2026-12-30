// a computing program with open unix sockets, ended by a signal.
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
static void say(const char* s, int a, int b) { char t[120]; int n = snprintf(t, sizeof t, "@@sigsock %s %d %d\n", s, a, b); int f = open("/dev/kmsg", O_WRONLY); if (f >= 0) { write(f, t, n); close(f); } }
static void nop(int s) { (void)s; }
int main(int c, char** v) {
    int rounds = c > 1 ? atoi(v[1]) : 200, ok = 0;
    signal(SIGPIPE, SIG_IGN);
    say("start", rounds, 0);
    for (int r = 0; r < rounds; r++) {
        int up[2]; pipe(up);
        pid_t p = fork();
        if (!p) {
            int s[2], q[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, s); socketpair(AF_UNIX, SOCK_SEQPACKET, 0, q);
            struct sockaddr_un a = { .sun_family = AF_UNIX }; snprintf(a.sun_path, sizeof a.sun_path, "/tmp/ss%d", r & 7); unlink(a.sun_path);
            int l = socket(AF_UNIX, SOCK_STREAM, 0); bind(l, (void*)&a, sizeof a); listen(l, 4);
            int k = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0); connect(k, (void*)&a, sizeof a);
            write(s[0], "left unread", 11);
            // one connection to a server in the kernel: closing that one writes a log line
            struct sockaddr_un w = { .sun_family = AF_UNIX }; const char* d = getenv("XDG_RUNTIME_DIR"); const char* wd = getenv("WAYLAND_DISPLAY");
            snprintf(w.sun_path, sizeof w.sun_path, "%s/%s", d ? d : "/run/user/1000", wd ? wd : "wayland-0");
            int ws = socket(AF_UNIX, SOCK_STREAM, 0), wr = connect(ws, (void*)&w, sizeof w); if (r == 4) say(w.sun_path, wr, ws);
            // an fd in flight, only half of the pairs keep the other end
            char cb[CMSG_SPACE(sizeof(int))]; memset(cb, 0, sizeof cb); struct iovec io = { "x", 1 };
            struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb };
            struct cmsghdr* h = CMSG_FIRSTHDR(&m); h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(sizeof(int)); memcpy(CMSG_DATA(h), &q[1], sizeof(int));
            sendmsg(s[0], &m, 0); if (r & 1) close(s[1]);
            write(up[1], "r", 1);
            switch (r % 8) {
            case 4: { struct sigaction g; memset(&g, 0, sizeof g); g.sa_handler = nop; sigaction(SIGTERM, &g, 0);      // a handler, and no stack to run it on
                      __asm__ volatile("mov $0x7000, %%rsp\n1: pause\n jmp 1b" ::: "memory"); }
            case 5: *(volatile int*)8 = 1; break;
            case 6: __asm__ volatile("ud2"); break;
            case 7: __asm__ volatile("xor %%eax,%%eax\n xor %%edx,%%edx\n div %%eax" ::: "eax","edx"); break;
            }
            volatile double x = 1; for (;;) x = x * 1.0000001 + 1e-9;           // never calls the kernel
        }
        char b; read(up[0], &b, 1); close(up[0]); close(up[1]);
        usleep(3000 + (r % 7) * 1500);
        int want = r % 8 >= 5 ? 0 : r % 8 == 4 ? SIGTERM : r % 3 == 0 ? SIGKILL : r % 3 == 1 ? SIGTERM : SIGSEGV; if (want) kill(p, want);
        int st = 0, w = waitpid(p, &st, 0); if (w == p && WIFSIGNALED(st)) ok++; else say("odd: round, wait status", r, w == p ? st : w < 0 ? -errno : 100000 + w), say("again, errno", waitpid(p, &st, 0), errno);
        if (r % 50 == 49) say("round", r + 1, ok);
    }
    say("done", rounds, ok);
    return 0;
}

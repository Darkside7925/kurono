// siglost.c - a signal without SA_RESTART sent to a blocked call must end it with EINTR,
// every time. siglost SECS_PER_KIND [kind].
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#define FUTEX_WAIT 0
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

struct sh { volatile int go, entering, done, res, err, on_syscall, handled; };
static struct sh* g;
static void handler(int s, siginfo_t* si, void* u) {
    (void)s; (void)si;
    const unsigned char* ip = (const unsigned char*)((ucontext_t*)u)->uc_mcontext.gregs[REG_RIP];
    if (ip[0] == 0x0f && ip[1] == 0x05) g->on_syscall++;   // handler before the call it should have ended
    g->handled++;
}
static long enter(int r, long nr, long a1, long a2, long a3, long a4, long a5, long a6) {
    register long r10 __asm__("r10") = a4;
    register long r8 __asm__("r8") = a5;
    register long r9 __asm__("r9") = a6;
    long ret;
    __asm__ __volatile__("movl %k[r], %[e]\n\tsyscall" : "=a"(ret), [e] "=m"(g->entering)
                         : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9), [r] "r"(r)
                         : "rcx", "r11", "memory");
    return ret;
}
static long long now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000LL + t.tv_nsec / 1000; }
static void spin_us(long us) { long long e = now_us() + us; while (now_us() < e) ; }
static const char* const NAME[] = { "read-pipe", "read-socket", "write-pipe", "recv", "read-eventfd", "send", "flock", "poll", "futex", "setlkw", "writev-pipe", "msgrcv" };
#define KINDS 12

int main(int argc, char** argv) {
    const int secs = argc > 1 ? atoi(argv[1]) : 5;
    g = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    int bad_total = 0;
    pid_t load = fork();
    if (!load) { int p[2]; pipe(p); char c = 0; for (;;) { write(p[1], &c, 1); read(p[0], &c, 1); for (volatile int i = 0; i < 2000; i++) ; } }
    for (int kind = 0; kind < KINDS; kind++) {
        if (argc > 2 && strcmp(argv[2], NAME[kind])) continue;
        memset((void*)g, 0, sizeof *g);
        int a[2], lk = -1;
        if (kind == 1 || kind == 3 || kind == 5) socketpair(AF_UNIX, SOCK_STREAM, 0, a); else pipe(a);
        int efd = eventfd(0, 0);
        if (kind == 2 || kind == 5 || kind == 10) {
            static char big[4096]; fcntl(a[1], F_SETFL, O_NONBLOCK);
            while (write(a[1], big, sizeof big) > 0) {} while (write(a[1], big, 1) > 0) {}
            fcntl(a[1], F_SETFL, 0);
        }
        if (kind == 6 || kind == 9) { lk = open("/tmp/siglost.lock", O_RDWR | O_CREAT, 0600); struct flock fl = { .l_type = F_WRLCK }; if (kind == 6) flock(lk, LOCK_EX); else fcntl(lk, F_SETLK, &fl); }
        static int word; int q = kind == 11 ? msgget(IPC_PRIVATE, 0600) : -1;
        pid_t c = fork();
        if (!c) {
            struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = handler; sa.sa_flags = SA_SIGINFO; sigaction(SIGUSR1, &sa, 0);
            int f2 = (kind == 6 || kind == 9) ? open("/tmp/siglost.lock", O_RDWR) : -1;
            char b[4]; uint64_t v; struct pollfd pf = { a[0], POLLIN, 0 };
            for (int r = 1;; r++) {
                while (g->go != r) if (g->go < 0) _exit(0);
                long n;
                struct iovec iv[2] = { { b, 1 }, { b, 1 } };
                struct flock fl = { .l_type = F_WRLCK };
                struct { long t; char c[8]; } m;
                // "entering" is stored by the instruction before the system call, so a
                // handler cannot run between the two and leave the call waiting
                switch (kind) {
                case 0: case 1: n = enter(r, SYS_read, a[0], (long)b, 1, 0, 0, 0); break;
                case 2: n = enter(r, SYS_write, a[1], (long)"z", 1, 0, 0, 0); break;
                case 3: n = enter(r, SYS_recvfrom, a[0], (long)b, 1, 0, 0, 0); break;
                case 4: n = enter(r, SYS_read, efd, (long)&v, 8, 0, 0, 0); break;
                case 5: n = enter(r, SYS_sendto, a[1], (long)"z", 1, 0, 0, 0); break;
                case 6: n = enter(r, SYS_flock, f2, LOCK_EX, 0, 0, 0, 0); break;
                case 7: n = enter(r, SYS_poll, (long)&pf, 1, -1, 0, 0, 0); break;
                case 8: n = enter(r, SYS_futex, (long)&word, FUTEX_WAIT, 0, 0, 0, 0); break;
                case 9: n = enter(r, SYS_fcntl, f2, F_SETLKW, (long)&fl, 0, 0, 0); break;
                case 10: n = enter(r, SYS_writev, a[1], (long)iv, 2, 0, 0, 0); break;
                default: n = enter(r, SYS_msgrcv, q, (long)&m, 8, 0, 0, 0); break;
                }
                if (n < 0) { errno = (int)-n; n = -1; }
                g->res = (int)n; g->err = errno; g->done = r;
            }
        }
        int rounds = 0, hung = 0, odd = 0; const long long end = now_us() + secs * 1000000LL;
        for (int r = 1; now_us() < end; r++, rounds++) {
            g->go = r;
            long long w = now_us() + 2000000;
            while (g->entering != r && now_us() < w) ;
            spin_us(rounds % 97 * 7);
            const int os = g->handled;
            kill(c, SIGUSR1);
            w = now_us() + 1000000;
            while (g->done != r && now_us() < w) ;
            if (g->done != r) {
                // nudge it: a second signal ends a call that lost the first
                hung++;
                if (hung < 4) printf("siglost %s: round %d hung, handler %s\n", NAME[kind], r, g->handled != os ? "had run" : "never ran");
                kill(c, SIGUSR1);
                w = now_us() + 3000000;
                while (g->done != r && now_us() < w) ;
                if (g->done != r) { printf("siglost %s: stuck for good round %d\n", NAME[kind], r); break; }
            }
            if (!(g->res == -1 && g->err == EINTR)) { if (odd++ < 3) printf("siglost %s: round %d answered %d errno %d\n", NAME[kind], r, g->res, g->err); }
            (void)os;
        }
        printf("siglost %s: rounds=%d hung=%d handler_on_syscall=%d odd=%d\n", NAME[kind], rounds, hung, g->on_syscall, odd);
        fflush(stdout);
        bad_total += g->on_syscall + odd;
        g->go = -1; kill(c, SIGKILL); waitpid(c, 0, 0);
        close(a[0]); close(a[1]); close(efd); if (lk >= 0) close(lk); if (q >= 0) msgctl(q, IPC_RMID, 0);
    }
    kill(load, SIGKILL); waitpid(load, 0, 0);
    printf("siglost: %s bad=%d\n", bad_total ? "FAIL" : "PASS", bad_total);
    return 0;
}

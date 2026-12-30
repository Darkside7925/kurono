// closerace ROUNDS: threads open and close pipes and sockets all the time, one of them crashes. beside it
// a second program sends data through sockets of its own: none of them may ever end or lose a byte.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
struct sh { volatile int stop, lost, wrong, moved, failed; } *g;
static void* churn(void* a) {
    unsigned s = (unsigned)(long)a * 7919 + getpid();
    for (;;) { int f[4]; if (pipe(f)) continue; if (socketpair(AF_UNIX, SOCK_STREAM, 0, f + 2)) { close(f[0]); close(f[1]); continue; } if (rand_r(&s) & 1) (void)!write(f[3], "abc", 3); for (int i = 0; i < 4; i++) close(f[(i + (s & 3)) & 3]); }
    return 0;
}
static int pass(int* p, int n) {
    int v = n * 31 + 7, w = 0, r = write(p[0], &v, 4), e = errno; if (r != 4) { (void)e; g->lost++; return 0; }
    r = recv(p[1], &w, 4, 0); if (r != 4) { g->lost++; return 0; } if (w != v) { g->wrong++; return 0; } g->moved++; return 1;
}
static void beside(void) {
    signal(SIGPIPE, SIG_IGN); int held[24][2]; for (int i = 0; i < 24; i++) if (socketpair(AF_UNIX, SOCK_STREAM, 0, held[i])) g->failed++;
    struct timeval tv = { 3, 0 }; for (int i = 0; i < 24; i++) setsockopt(held[i][1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    int young[16][2]; for (int i = 0; i < 16; i++) young[i][0] = -1;
    for (int n = 0; !g->stop; n++) {
        int k = n % 24; if (!pass(held[k], n)) { close(held[k][0]); close(held[k][1]); if (socketpair(AF_UNIX, SOCK_STREAM, 0, held[k])) { g->failed++; break; } setsockopt(held[k][1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv); }
        // and some that are only a moment old: their numbers were somebody else's just now
        int* y = young[n % 16]; if (y[0] >= 0) { pass(y, n); close(y[0]); close(y[1]); }
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, y)) { y[0] = -1; g->failed++; } else setsockopt(y[1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    }
    _exit(0);
}
int main(int c, char** v) {
    int rounds = c > 1 ? atoi(v[1]) : 500, bad = 0; g = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pid_t b[2]; for (int i = 0; i < 2; i++) if (!(b[i] = fork())) beside();
    for (int r = 0; r < rounds; r++) {
        pid_t p = fork();
        if (!p) { pthread_t t; for (long i = 0; i < 5; i++) pthread_create(&t, 0, churn, (void*)(i + r * 5)); usleep(1000 + r % 9 * 400); *(volatile int*)8 = 1; _exit(1); }
        int st = 0; if (waitpid(p, &st, 0) != p || !WIFSIGNALED(st) || WTERMSIG(st) != SIGSEGV) bad++;
    }
    g->stop = 1; for (int i = 0; i < 2; i++) waitpid(b[i], 0, 0);
    printf("closerace crashes=%d bad_wait=%d messages=%d lost_connections=%d wrong_data=%d failed_socketpair=%d %s\n", rounds, bad, g->moved, g->lost, g->wrong, g->failed, bad || g->lost || g->wrong || g->failed ? "FAIL" : "PASS");
    return 0;
}

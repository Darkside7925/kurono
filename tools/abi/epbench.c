// what the open file behind an epoll watch costs: ns per call, with 24 processes and 200 open fds around
#define T "epbench"
#include "abi_test.h"
#include <sys/epoll.h>
static long long ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ll + t.tv_nsec; }
#define M(name, n, body) do { long long best = 1ll << 60; for (int r = 0; r < 5; r++) { long long a = ns(); for (int i = 0; i < (n); i++) { body; } a = (ns() - a) / (n); if (a < best) best = a; } printf(T ": %s %lld ns\n", name, best); } while (0)
int main(void) {
    alarm(60);
    int hold[200], p[2], s[2], q[32][2]; pid_t k[24]; struct epoll_event o[32], e = { EPOLLIN, { 0 } };
    for (int i = 0; i < 200; i++) hold[i] = open("/dev/null", O_RDONLY);
    for (int i = 0; i < 24; i++) if (!(k[i] = fork())) { alarm(60); for (;;) pause(); }
    int ep = epoll_create1(0);
    M("open+close", 20000, int f = open("/dev/null", O_RDONLY); close(f));
    M("socketpair+close", 4000, socketpair(AF_UNIX, SOCK_STREAM, 0, s); close(s[0]); close(s[1]));
    M("socketpair+add+close", 4000, socketpair(AF_UNIX, SOCK_STREAM, 0, s); epoll_ctl(ep, EPOLL_CTL_ADD, s[0], &e); close(s[0]); close(s[1]));
    pipe(p);
    M("ctl add+del", 20000, epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &e); epoll_ctl(ep, EPOLL_CTL_DEL, p[0], &e));
    M("dup+close", 20000, int f = dup(p[0]); close(f));
    for (int i = 0; i < 32; i++) { pipe(q[i]); epoll_ctl(ep, EPOLL_CTL_ADD, q[i][0], &e); }
    M("wait of 32, none ready", 20000, epoll_wait(ep, o, 32, 0));
    if (write(q[5][1], "x", 1) != 1) fails++;
    M("wait of 32, one ready", 20000, epoll_wait(ep, o, 32, 0));
    M("fork+exit+wait", 40, pid_t c = fork(); if (!c) _exit(0); waitpid(c, 0, 0));
    for (int i = 0; i < 24; i++) { kill(k[i], SIGKILL); waitpid(k[i], 0, 0); }
    return done();
}

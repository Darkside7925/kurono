// epoll_wait sleeps before the event comes: the wakeup must follow the open file as the readiness does
#define T "epfirst"
#include "abi_test.h"
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
struct job { int kind, fd, ep; long at; };
static void *later(void *a) {
    struct job *j = a;
    usleep(120000);
    j->at = ms();
    if (j->kind == 0) { if (write(j->fd, "x", 1) != 1) perror("write"); }
    if (j->kind == 1) { struct epoll_event e = { EPOLLIN, { .u64 = 77 } }; if (epoll_ctl(j->ep, EPOLL_CTL_ADD, j->fd, &e)) perror("ctl"); }
    if (j->kind == 2) kill(getpid(), SIGUSR2);
    if (j->kind == 3) { struct epoll_event e = { EPOLLIN, { .u64 = 77 } }; if (epoll_ctl(j->ep, EPOLL_CTL_MOD, j->fd, &e)) perror("mod"); }
    return 0;
}
// waits up to 2 s, the event comes after 120 ms, more than 80 ms after it is a wakeup that was lost
static void go(const char *what, int ep, int kind, int fd, int ctlep, unsigned long want) {
    struct job j = { kind, fd, ctlep, 0 };
    struct epoll_event o[4]; memset(o, 0, sizeof o);
    pthread_t th; pthread_create(&th, 0, later, &j);
    int n = epoll_wait(ep, o, 4, 2000);
    long t = ms();
    pthread_join(th, 0);
    CHECK(n == 1 && o[0].data.u64 == want && (o[0].events & EPOLLIN) && !(o[0].events & (EPOLLERR | EPOLLHUP)), "%s n=%d data=%lu ev=%x", what, n, (unsigned long)o[0].data.u64, o[0].events);
    CHECK(t - j.at < 80, "%s took %ld ms", what, t - j.at);
}
static int add(int ep, int fd, unsigned ev, unsigned long d) { struct epoll_event e = { ev, { .u64 = d } }; return epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e); }
static int send_fd(int s, int fd) {
    char c = 'f'; struct iovec v = { &c, 1 }; union { char b[CMSG_SPACE(4)]; struct cmsghdr h; } u; memset(&u, 0, sizeof u);
    struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = sizeof u.b };
    struct cmsghdr *h = CMSG_FIRSTHDR(&m); h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(4); memcpy(CMSG_DATA(h), &fd, 4);
    return sendmsg(s, &m, 0) == 1 ? 0 : -1;
}
static int recv_fd(int s) {
    char c; struct iovec v = { &c, 1 }; union { char b[CMSG_SPACE(4)]; struct cmsghdr h; } u;
    struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = sizeof u.b };
    if (recvmsg(s, &m, 0) != 1) return -1;
    struct cmsghdr *h = CMSG_FIRSTHDR(&m); int fd = -1; if (h) memcpy(&fd, CMSG_DATA(h), 4); return fd;
}
static volatile int cfd = -1, cgo, cend;
static void *closer(void *a) { (void)a; int seen = 0; while (!cend) { if (cgo != seen) { seen = cgo; close(cfd); __atomic_store_n(&cfd, -1, __ATOMIC_RELEASE); } } return 0; }

int main(void) {
    alarm(20);
    int p[2], q[2], s[2], ep, fd; char c;
    sigset_t m; sigemptyset(&m); sigaddset(&m, SIGUSR1); sigaddset(&m, SIGUSR2); sigprocmask(SIG_BLOCK, &m, 0);

    ep = epoll_create1(0); pipe(p); CHECK(add(ep, p[0], EPOLLIN, 1) == 0, "add"); go("plain", ep, 0, p[1], 0, 1);
    close(p[0]); close(p[1]); close(ep);

    ep = epoll_create1(0); pipe(p); add(ep, p[0], EPOLLIN, 2); fd = dup(p[0]); close(p[0]);
    go("dup, number closed", ep, 0, p[1], 0, 2); read(fd, &c, 1);
    int e = eventfd(0, 0);                       // takes the number of p[0]
    CHECK(e == p[0], "number %d not reused, %d", p[0], e);
    go("dup, number reused", ep, 0, p[1], 0, 2); read(fd, &c, 1);
    CHECK(add(ep, e, EPOLLIN, 3) == 0, "add of the reused number");
    go("two files, one number", ep, 0, p[1], 0, 2); read(fd, &c, 1);
    close(fd);
    CHECK(epoll_wait(ep, &(struct epoll_event){0}, 1, 0) == 0, "after the last close");
    close(e); close(p[1]); close(ep);

    ep = epoll_create1(0); pipe(p); pipe(q); add(ep, p[0], EPOLLIN, 4);
    pid_t k = fork(); if (!k) { alarm(20); close(q[1]); read(q[0], &c, 1); _exit(0); }
    close(p[0]);
    go("fork, closed here", ep, 0, p[1], 0, 4);
    close(q[1]); close(q[0]); waitpid(k, 0, 0);
    struct epoll_event o; CHECK(epoll_wait(ep, &o, 1, 50) == 0, "after the child ended");
    close(p[1]); close(ep);

    ep = epoll_create1(0); pipe(p); socketpair(AF_UNIX, SOCK_STREAM, 0, s); add(ep, p[0], EPOLLIN, 5);
    CHECK(send_fd(s[0], p[0]) == 0, "send"); close(p[0]);
    go("in flight", ep, 0, p[1], 0, 5);
    fd = recv_fd(s[1]); CHECK(fd >= 0, "recv"); read(fd, &c, 1);
    go("received", ep, 0, p[1], 0, 5);
    close(fd); CHECK(epoll_wait(ep, &o, 1, 0) == 0, "after the received one closed");
    close(p[1]); close(ep); close(s[0]); close(s[1]);

    int in = epoll_create1(0); ep = epoll_create1(0); pipe(p); add(in, p[0], EPOLLIN, 6); add(ep, in, EPOLLIN, 7);
    go("epoll in epoll", ep, 0, p[1], 0, 7); read(p[0], &c, 1);
    struct job j = { 0, p[1], 0, 0 }; pthread_t th; pthread_create(&th, 0, later, &j);
    struct pollfd pf = { in, POLLIN, 0 }; int n = poll(&pf, 1, 2000); long t = ms(); pthread_join(th, 0);
    CHECK(n == 1 && pf.revents == POLLIN && t - j.at < 80, "poll of an epoll n=%d ev=%x %ld ms", n, pf.revents, t - j.at);
    CHECK(add(in, ep, EPOLLIN, 1) == -1 && errno == ELOOP, "a circle of epolls");
    close(in); close(p[0]); close(p[1]); close(ep);

    ep = epoll_create1(0); pipe(p); pipe(q); add(ep, p[0], EPOLLIN, 8); write(q[1], "x", 1);
    go("added while waiting", ep, 1, q[0], ep, 77);
    epoll_ctl(ep, EPOLL_CTL_DEL, q[0], 0); add(ep, q[0], 0, 78);
    go("changed while waiting", ep, 3, q[0], ep, 77);
    close(p[0]); close(p[1]); close(q[0]); close(q[1]); close(ep);

    sigset_t a, b; sigemptyset(&a); sigaddset(&a, SIGUSR1); sigemptyset(&b); sigaddset(&b, SIGUSR2);
    ep = epoll_create1(0); fd = signalfd(-1, &a, SFD_NONBLOCK); add(ep, fd, EPOLLIN, 9);
    CHECK(signalfd(fd, &b, 0) == fd, "new mask"); go("signalfd with a new mask", ep, 2, 0, 0, 9);
    close(fd); close(ep);

    ep = epoll_create1(0); int w[40][2]; for (int i = 0; i < 40; i++) { pipe(w[i]); add(ep, w[i][0], EPOLLIN, 100 + i); }
    go("40 watches", ep, 0, w[39][1], 0, 139);
    for (int i = 0; i < 40; i++) { close(w[i][0]); close(w[i][1]); }
    close(ep);

#ifdef SYS_pidfd_open
    int pf2 = syscall(SYS_pidfd_open, getpid(), 0);
    if (pf2 >= 0) {
        ep = epoll_create1(0); pipe(p); add(ep, p[0], EPOLLIN, 10);
        fd = syscall(438, pf2, p[0], 0); CHECK(fd >= 0, "pidfd_getfd"); close(p[0]);
        go("pidfd_getfd", ep, 0, p[1], 0, 10);
        close(fd); CHECK(epoll_wait(ep, &o, 1, 0) == 0, "after its close"); close(p[1]); close(ep); close(pf2);
    }
#endif
    // a close at the same time as the add: no watch may stay behind
    pthread_create(&th, 0, closer, 0); ep = epoll_create1(0); long t0 = ms(); int left = 0;
    for (int i = 0; i < 3000 && ms() - t0 < 4000; i++) {
        pipe(p); cfd = p[0]; __atomic_add_fetch(&cgo, 1, __ATOMIC_SEQ_CST);
        for (volatile int d = 0; d < (i * 7) % 400; d++) ;
        add(ep, p[0], EPOLLIN, 11);
        while (__atomic_load_n(&cfd, __ATOMIC_ACQUIRE) != -1) ;
        close(p[1]); left += epoll_wait(ep, &o, 1, 0) != 0;
    }
    cend = 1; pthread_join(th, 0); CHECK(left == 0, "%d watches stayed", left);
    return done();
}

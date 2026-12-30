#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/time.h>

static int fails;
#define OK(name) printf("epclose: OK %s\n", name)
#define FAIL(name, ...) do { printf("epclose: FAIL %s ", name); printf(__VA_ARGS__); printf("\n"); fails++; } while (0)

static int mkpipe(int p[2]) {
    if (pipe(p) != 0) return -1;
    fcntl(p[0], F_SETFL, fcntl(p[0], F_GETFL) | O_NONBLOCK);
    fcntl(p[1], F_SETFL, fcntl(p[1], F_GETFL) | O_NONBLOCK);
    return 0;
}

static int wait_ev(int ep, struct epoll_event *ev, int n, int ms) {
    return epoll_wait(ep, ev, n, ms);
}

static void t_close_removes(void) {
    int p[2], ep = epoll_create1(0);
    struct epoll_event ev, out[4];
    if (mkpipe(p) || ep < 0) { FAIL("close_removes", "setup errno=%d", errno); return; }
    ev.events = EPOLLIN; ev.data.u64 = 0x1111;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) != 0) { FAIL("close_removes", "add errno=%d", errno); return; }
    close(p[0]);
    int n = wait_ev(ep, out, 4, 100);
    if (n != 0) { FAIL("close_removes", "after close epoll_wait=%d events=0x%x data=0x%llx", n, n > 0 ? out[0].events : 0, n > 0 ? (unsigned long long)out[0].data.u64 : 0ULL); }
    else OK("close_removes");
    /* reused number must add cleanly and report its own data */
    int q[2];
    mkpipe(q);
    struct epoll_event e2;
    e2.events = EPOLLIN; e2.data.u64 = 0x2222;
    int r = epoll_ctl(ep, EPOLL_CTL_ADD, q[0], &e2);
    if (r != 0 && errno == EEXIST) FAIL("reuse_add", "EEXIST r=%d fd=%d old=%d", r, q[0], p[0]);
    else if (r != 0) FAIL("reuse_add", "errno=%d", errno);
    else {
        char c = 'x'; if (write(q[1], &c, 1) != 1) { FAIL("reuse_add", "write errno=%d", errno); }
        else {
            n = wait_ev(ep, out, 4, 100);
            if (n != 1 || out[0].data.u64 != 0x2222 || !(out[0].events & EPOLLIN))
                FAIL("reuse_add", "n=%d data=0x%llx ev=0x%x", n, n > 0 ? (unsigned long long)out[0].data.u64 : 0ULL, n > 0 ? out[0].events : 0);
            else OK("reuse_add");
        }
    }
    close(q[0]); close(q[1]); close(ep);
}

static void t_dup(void) {
    int p[2], ep = epoll_create1(0);
    struct epoll_event ev, out[4];
    if (mkpipe(p) || ep < 0) { FAIL("dup", "setup errno=%d", errno); return; }
    int d = dup(p[0]);
    if (d < 0) { FAIL("dup", "dup errno=%d", errno); return; }
    ev.events = EPOLLIN; ev.data.u64 = 0xD0D0;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) != 0) { FAIL("dup", "add errno=%d", errno); return; }
    close(p[0]);
    char c = 'a'; if (write(p[1], &c, 1) != 1) { FAIL("dup", "write errno=%d", errno); return; }
    int n = wait_ev(ep, out, 4, 100);
    if (n != 1 || out[0].data.u64 != 0xD0D0 || !(out[0].events & EPOLLIN))
        FAIL("dup_keeps", "n=%d ev=0x%x data=0x%llx", n, n > 0 ? out[0].events : 0, n > 0 ? (unsigned long long)out[0].data.u64 : 0ULL);
    else OK("dup_keeps");
    close(d);
    n = wait_ev(ep, out, 4, 100);
    if (n != 0) FAIL("dup_last_close", "n=%d ev=0x%x", n, n > 0 ? out[0].events : 0);
    else OK("dup_last_close");
    close(p[1]); close(ep);
}

static void t_fork(void) {
    int p[2], syncp[2], ep = epoll_create1(0);
    struct epoll_event ev, out[4];
    if (mkpipe(p) || mkpipe(syncp) || ep < 0) { FAIL("fork", "setup errno=%d", errno); return; }
    ev.events = EPOLLIN; ev.data.u64 = 0xF0F0;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) != 0) { FAIL("fork", "add errno=%d", errno); return; }
    pid_t pid = fork();
    if (pid < 0) { FAIL("fork", "fork errno=%d", errno); return; }
    if (pid == 0) {
        close(p[0]);
        close(ep);
        char c = 'k'; write(p[1], &c, 1);
        c = 's'; write(syncp[1], &c, 1);
        _exit(0);
    }
    close(p[1]); close(syncp[1]);
    char c;
    while (read(syncp[0], &c, 1) < 0 && errno == EAGAIN) usleep(1000);
    int st; waitpid(pid, &st, 0);
    int n = wait_ev(ep, out, 4, 100);
    if (n != 1 || out[0].data.u64 != 0xF0F0 || !(out[0].events & EPOLLIN))
        FAIL("fork_keeps", "n=%d ev=0x%x data=0x%llx", n, n > 0 ? out[0].events : 0, n > 0 ? (unsigned long long)out[0].data.u64 : 0ULL);
    else OK("fork_keeps");
    close(p[0]);
    n = wait_ev(ep, out, 4, 100);
    if (n != 0) FAIL("fork_last_close", "n=%d ev=0x%x", n, n > 0 ? out[0].events : 0);
    else OK("fork_last_close");
    close(syncp[0]); close(ep);
}

static void t_scm(void) {
    int p[2], sp[2], ep = epoll_create1(0);
    struct epoll_event ev, out[4];
    if (mkpipe(p) || socketpair(AF_UNIX, SOCK_DGRAM, 0, sp) || ep < 0) { FAIL("scm", "setup errno=%d", errno); return; }
    ev.events = EPOLLIN; ev.data.u64 = 0x5C5C;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) != 0) { FAIL("scm", "add errno=%d", errno); return; }
    char buf[CMSG_SPACE(sizeof(int))];
    memset(buf, 0, sizeof(buf));
    struct iovec iov = { .iov_base = (char*)"x", .iov_len = 1 };
    struct msghdr msg; memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov; msg.msg_iovlen = 1; msg.msg_control = buf; msg.msg_controllen = sizeof(buf);
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &p[0], sizeof(int));
    if (sendmsg(sp[0], &msg, 0) < 0) { FAIL("scm", "sendmsg errno=%d", errno); return; }
    close(p[0]);   /* sender drops its only local fd; the in-flight and received refs keep it */
    memset(buf, 0, sizeof(buf)); char rb[8];
    iov.iov_base = rb; iov.iov_len = sizeof(rb);
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov; msg.msg_iovlen = 1; msg.msg_control = buf; msg.msg_controllen = sizeof(buf);
    int got = recvmsg(sp[1], &msg, 0);
    int rfd = -1;
    if (got > 0) { cm = CMSG_FIRSTHDR(&msg); if (cm && cm->cmsg_type == SCM_RIGHTS) memcpy(&rfd, CMSG_DATA(cm), sizeof(int)); }
    if (rfd < 0) { FAIL("scm", "recvmsg got=%d errno=%d", got, errno); return; }
    char c = 'b'; write(p[1], &c, 1);
    int n = wait_ev(ep, out, 4, 100);
    if (n != 1 || out[0].data.u64 != 0x5C5C || !(out[0].events & EPOLLIN))
        FAIL("scm_keeps", "n=%d ev=0x%x data=0x%llx", n, n > 0 ? out[0].events : 0, n > 0 ? (unsigned long long)out[0].data.u64 : 0ULL);
    else OK("scm_keeps");
    close(rfd);
    n = wait_ev(ep, out, 4, 100);
    if (n != 0) FAIL("scm_last_close", "n=%d ev=0x%x", n, n > 0 ? out[0].events : 0);
    else OK("scm_last_close");
    close(p[1]); close(sp[0]); close(sp[1]); close(ep);
}

static void t_et_oneshot(void) {
    int p[2], ep = epoll_create1(0);
    struct epoll_event ev, out[4];
    if (mkpipe(p) || ep < 0) { FAIL("et", "setup errno=%d", errno); return; }
    ev.events = EPOLLIN | EPOLLET; ev.data.u64 = 0xE7E7;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) != 0) { FAIL("et", "add errno=%d", errno); return; }
    char c = 'e'; write(p[1], &c, 1);
    int n = wait_ev(ep, out, 4, 100);
    if (n != 1 || !(out[0].events & EPOLLIN)) { FAIL("et", "first n=%d ev=0x%x", n, n > 0 ? out[0].events : 0); return; }
    close(p[0]);
    n = wait_ev(ep, out, 4, 100);
    if (n != 0) FAIL("et_close", "n=%d ev=0x%x", n, n > 0 ? out[0].events : 0);
    else OK("et_close");
    close(p[1]); close(ep);

    if (mkpipe(p) || (ep = epoll_create1(0)) < 0) { FAIL("oneshot", "setup errno=%d", errno); return; }
    ev.events = EPOLLIN | EPOLLONESHOT; ev.data.u64 = 0x0501;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) != 0) { FAIL("oneshot", "add errno=%d", errno); return; }
    write(p[1], &c, 1);
    n = wait_ev(ep, out, 4, 100);
    if (n != 1 || out[0].data.u64 != 0x0501) { FAIL("oneshot", "first n=%d", n); return; }
    close(p[0]);
    n = wait_ev(ep, out, 4, 100);
    if (n != 0) FAIL("oneshot_close", "n=%d ev=0x%x", n, n > 0 ? out[0].events : 0);
    else OK("oneshot_close");
    /* reuse the number: add must work */
    int q[2]; mkpipe(q);
    struct epoll_event e2; e2.events = EPOLLIN; e2.data.u64 = 0x9999;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, q[0], &e2) != 0) FAIL("oneshot_reuse", "errno=%d", errno);
    else { write(q[1], &c, 1); n = wait_ev(ep, out, 4, 100);
        if (n != 1 || out[0].data.u64 != 0x9999) FAIL("oneshot_reuse", "n=%d data=0x%llx", n, n > 0 ? (unsigned long long)out[0].data.u64 : 0ULL);
        else OK("oneshot_reuse"); }
    close(q[0]); close(q[1]); close(p[1]); close(ep);
}

static void t_nested(void) {
    int p[2], inner = epoll_create1(0), outer = epoll_create1(0);
    struct epoll_event ev, out[4];
    if (mkpipe(p) || inner < 0 || outer < 0) { FAIL("nested", "setup errno=%d", errno); return; }
    ev.events = EPOLLIN; ev.data.u64 = 0x1111;
    if (epoll_ctl(inner, EPOLL_CTL_ADD, p[0], &ev) != 0) { FAIL("nested", "inner add errno=%d", errno); return; }
    struct epoll_event evi; evi.events = EPOLLIN; evi.data.u64 = 0xAAAA;
    if (epoll_ctl(outer, EPOLL_CTL_ADD, inner, &evi) != 0) { FAIL("nested", "outer add errno=%d", errno); return; }
    char c = 'n'; write(p[1], &c, 1);
    int n = wait_ev(outer, out, 4, 200);
    if (n != 1 || out[0].data.u64 != 0xAAAA || !(out[0].events & EPOLLIN))
        FAIL("nested_ready", "n=%d ev=0x%x data=0x%llx", n, n > 0 ? out[0].events : 0, n > 0 ? (unsigned long long)out[0].data.u64 : 0ULL);
    else OK("nested_ready");
    close(p[0]);
    /* drain any event still ready in outer from the inner epoll (the inner watch is gone now) */
    n = wait_ev(outer, out, 4, 100);
    if (n != 0) FAIL("nested_close", "n=%d ev=0x%x", n, n > 0 ? out[0].events : 0);
    else OK("nested_close");
    /* closing the inner epoll fd removes it from outer */
    close(inner);
    n = wait_ev(outer, out, 4, 100);
    if (n != 0) FAIL("nested_epoll_close", "n=%d ev=0x%x", n, n > 0 ? out[0].events : 0);
    else OK("nested_epoll_close");
    close(p[1]); close(outer);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    t_close_removes();
    t_dup();
    t_fork();
    t_scm();
    t_et_oneshot();
    t_nested();
    if (fails) { printf("epclose: FAILED %d\n", fails); return 1; }
    printf("epclose: PASS\n");
    return 0;
}

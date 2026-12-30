// lotest - af_inet loopback and server checks, one [lotest] line each
// (kurono.lotest=1, headless; lines go to stderr = com1).
//
// usage: lotest          the loopback checks
//        lotest net      then serve 0.0.0.0:8080 to clients from outside
//                        (kurono.lotest.net=1; the host connects through hostfwd)
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_pass, g_fail;
static void report(const char* name, int ok, const char* detail) {
    fprintf(stderr, "[lotest] %s: %s %s\n", name, ok ? "PASS" : "FAIL", detail ? detail : "");
    if (ok) g_pass++; else g_fail++;
}
static char g_why[256];
#define CHECK(c) do { if (!(c)) { snprintf(g_why, sizeof g_why, "line %d errno %d", __LINE__, errno); return 0; } } while (0)
// each case in its own process, so one that hangs or leaks takes only itself
#define RUN(f) run(#f, f)

static void run(const char* name, int (*f)(void)) {
    g_why[0] = 0;
    fflush(stderr);
    pid_t p = fork();
    if (p == 0) {
        alarm(30);
        int ok = f();
        report(name, ok, g_why);
        _exit(!ok);
    }
    int st = 0;
    if (waitpid(p, &st, 0) == p && WIFEXITED(st)) {
        if (WEXITSTATUS(st)) g_fail++; else g_pass++;
    } else {
        report(name, 0, "killed (hang or crash)");
    }
}

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

static struct sockaddr_in addr_of(const char* ip, int port) {
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = inet_addr(ip);
    return a;
}
static int port_of(int fd) {
    struct sockaddr_in a;
    socklen_t l = sizeof a;
    if (getsockname(fd, (struct sockaddr*)&a, &l) != 0) return 0;
    return ntohs(a.sin_port);
}
static int listener(const char* ip, int port, int backlog) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct sockaddr_in a = addr_of(ip, port);
    if (bind(s, (struct sockaddr*)&a, sizeof a) != 0 || listen(s, backlog) != 0) { close(s); return -1; }
    return s;
}
static int dial(const char* ip, int port) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct sockaddr_in a = addr_of(ip, port);
    if (connect(s, (struct sockaddr*)&a, sizeof a) != 0) { int e = errno; close(s); errno = e; return -1; }
    return s;
}
static int read_full(int fd, void* p, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, (char*)p + got, n - got);
        if (r <= 0) return (int)got;
        got += (size_t)r;
    }
    return (int)got;
}
static int reap(pid_t pid) {
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 100 + WTERMSIG(st);
}

static int basic(void) {
    int ls = listener("127.0.0.1", 0, 4);
    CHECK(ls >= 0);
    int port = port_of(ls);
    CHECK(port > 0);
    int v = 0; socklen_t vl = sizeof v;
    CHECK(getsockopt(ls, SOL_SOCKET, SO_ACCEPTCONN, &v, &vl) == 0 && v == 1);
    pid_t pid = fork();
    if (pid == 0) {
        int c = dial("127.0.0.1", port);
        if (c < 0) _exit(1);
        struct sockaddr_in a; socklen_t l = sizeof a;
        if (getpeername(c, (struct sockaddr*)&a, &l) != 0 || ntohs(a.sin_port) != port || l != 16) _exit(2);
        if (send(c, "ping", 4, 0) != 4) _exit(3);
        char b[8];
        if (recv(c, b, sizeof b, 0) != 4 || memcmp(b, "pong", 4)) _exit(4);
        if (recv(c, b, sizeof b, 0) != 0) _exit(5);
        _exit(0);
    }
    struct sockaddr_in peer; socklen_t pl = sizeof peer;
    int c = accept4(ls, (struct sockaddr*)&peer, &pl, SOCK_CLOEXEC);
    CHECK(c >= 0);
    CHECK(pl == 16 && peer.sin_family == AF_INET && peer.sin_addr.s_addr == inet_addr("127.0.0.1") && peer.sin_port);
    CHECK(fcntl(c, F_GETFD) & FD_CLOEXEC);
    CHECK(port_of(c) == port);
    char b[8];
    CHECK(recv(c, b, 4, MSG_PEEK) == 4);
    int n = 0;
    CHECK(ioctl(c, FIONREAD, &n) == 0 && n == 4);
    CHECK(read(c, b, sizeof b) == 4 && !memcmp(b, "ping", 4));
    CHECK(write(c, "pong", 4) == 4);
    close(c);
    close(ls);
    int rc = reap(pid);
    if (rc) { snprintf(g_why, sizeof g_why, "client rc %d", rc); return 0; }
    return 1;
}

static int many_clients(void) {
    int ls = listener("0.0.0.0", 0, 5);   // smaller than the crowd on purpose
    CHECK(ls >= 0);
    int port = port_of(ls);
    pid_t pids[20];
    for (int i = 0; i < 20; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            close(ls);
            int c = dial("127.0.0.1", port);
            if (c < 0) _exit(1);
            int me = i, back = -1;
            if (write(c, &me, 4) != 4) _exit(2);
            if (read_full(c, &back, 4) != 4 || back != i * 7) _exit(3);
            _exit(0);
        }
    }
    int fds[20], got = 0;
    for (int i = 0; i < 20; i++) {
        fds[i] = accept(ls, 0, 0);
        if (fds[i] < 0) break;
        got++;
    }
    CHECK(got == 20);
    for (int i = 0; i < 20; i++) {
        int who = -1;
        CHECK(read_full(fds[i], &who, 4) == 4);
        who *= 7;
        CHECK(write(fds[i], &who, 4) == 4);
    }
    int bad = 0;
    for (int i = 0; i < 20; i++) if (reap(pids[i])) bad++;
    for (int i = 0; i < 20; i++) close(fds[i]);
    close(ls);
    if (bad) { snprintf(g_why, sizeof g_why, "%d clients failed", bad); return 0; }
    return 1;
}

#define BIG (8u * 1024u * 1024u)
static uint32_t sum_of(const uint8_t* p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}
static void fill(uint8_t* p, size_t n, unsigned seed) {
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)((i * 31u + (i >> 9) + seed) & 0xFF);
}
struct pump { int fd; const uint8_t* p; int ok; };
static void* pump_out(void* arg) {
    struct pump* u = arg;
    // one blocking send must move it all
    u->ok = send(u->fd, u->p, BIG, 0) == (ssize_t)BIG;
    return 0;
}
static int big_transfer(void) {
    int ls = listener("127.0.0.1", 0, 1);
    CHECK(ls >= 0);
    int port = port_of(ls);
    uint8_t* a = malloc(BIG);
    uint8_t* b = malloc(BIG);
    CHECK(a && b);
    pid_t pid = fork();
    if (pid == 0) {
        int c = dial("127.0.0.1", port);
        if (c < 0) _exit(1);
        fill(a, BIG, 5);
        struct pump u = { c, a, 0 };
        pthread_t t;
        if (pthread_create(&t, 0, pump_out, &u)) _exit(2);
        fill(b, BIG, 9);
        uint32_t want = sum_of(b, BIG);
        memset(b, 0, BIG);
        if (read_full(c, b, BIG) != (int)BIG) _exit(3);
        pthread_join(t, 0);
        if (!u.ok) _exit(4);
        if (sum_of(b, BIG) != want) _exit(5);
        _exit(0);
    }
    int c = accept(ls, 0, 0);
    CHECK(c >= 0);
    fill(b, BIG, 9);
    struct pump u = { c, b, 0 };
    pthread_t t;
    CHECK(pthread_create(&t, 0, pump_out, &u) == 0);
    fill(a, BIG, 5);
    uint32_t want = sum_of(a, BIG);
    memset(a, 0, BIG);
    long t0 = now_ms();
    int got = read_full(c, a, BIG);
    pthread_join(t, 0);
    int rc = reap(pid);
    int ok = got == (int)BIG && u.ok && sum_of(a, BIG) == want && rc == 0;
    snprintf(g_why, sizeof g_why, "got %d rc %d sent %d %ld ms", got, rc, u.ok, now_ms() - t0);
    close(c);
    close(ls);
    free(a);
    free(b);
    return ok;
}

static int nonblock_epoll(void) {
    int ls = listener("127.0.0.1", 0, 4);
    CHECK(ls >= 0);
    int port = port_of(ls);
    int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(c >= 0);
    struct sockaddr_in a = addr_of("127.0.0.1", port);
    int r = connect(c, (struct sockaddr*)&a, sizeof a);
    CHECK(r == 0 || errno == EINPROGRESS);
    int ep = epoll_create1(0);
    struct epoll_event ev = { .events = EPOLLOUT, .data.fd = c }, out[4];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, c, &ev) == 0);
    struct epoll_event lv = { .events = EPOLLIN, .data.fd = ls };
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, ls, &lv) == 0);
    int n = epoll_wait(ep, out, 4, 2000);
    CHECK(n == 2);
    int err = -1; socklen_t el = sizeof err;
    CHECK(getsockopt(c, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0);
    int s = accept4(ls, 0, 0, SOCK_NONBLOCK);
    CHECK(s >= 0 && (fcntl(s, F_GETFL) & O_NONBLOCK));
    CHECK(fcntl(ls, F_SETFL, O_NONBLOCK) == 0);
    CHECK(accept(ls, 0, 0) == -1 && errno == EAGAIN);
    char b[16];
    CHECK(recv(s, b, sizeof b, 0) == -1 && errno == EAGAIN);
    // edge triggered: one report per arrival
    struct epoll_event sv = { .events = EPOLLIN | EPOLLET, .data.fd = s };
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, s, &sv) == 0);
    epoll_ctl(ep, EPOLL_CTL_DEL, c, 0);
    epoll_ctl(ep, EPOLL_CTL_DEL, ls, 0);
    CHECK(epoll_wait(ep, out, 4, 100) == 0);
    CHECK(write(c, "a", 1) == 1);
    CHECK(epoll_wait(ep, out, 4, 1000) == 1);
    CHECK(epoll_wait(ep, out, 4, 100) == 0);
    CHECK(write(c, "b", 1) == 1);
    CHECK(epoll_wait(ep, out, 4, 1000) == 1);
    close(c);
    close(s);
    close(ls);
    close(ep);
    return 1;
}

static int accept_timeout(void) {
    int ls = listener("127.0.0.1", 0, 4);
    CHECK(ls >= 0);
    int port = port_of(ls);
    struct pollfd p = { .fd = ls, .events = POLLIN };
    long t0 = now_ms();
    CHECK(poll(&p, 1, 300) == 0);
    long waited = now_ms() - t0;
    CHECK(waited >= 250);
    struct timeval tv = { 0, 300000 };
    CHECK(setsockopt(ls, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0);
    t0 = now_ms();
    CHECK(accept(ls, 0, 0) == -1 && errno == EAGAIN);
    CHECK(now_ms() - t0 >= 250);
    // a parked poll wakes when a client turns up
    pid_t pid = fork();
    if (pid == 0) {
        usleep(300000);
        int c = dial("127.0.0.1", port);
        usleep(200000);
        _exit(c < 0);
    }
    CHECK(poll(&p, 1, 5000) == 1 && (p.revents & POLLIN));
    int c = accept(ls, 0, 0);
    CHECK(c >= 0);
    CHECK(reap(pid) == 0);
    close(c);
    close(ls);
    return 1;
}

static int port_reuse(void) {
    int ls = listener("127.0.0.1", 0, 4);
    CHECK(ls >= 0);
    int port = port_of(ls);
    int c = dial("127.0.0.1", port);
    int s = accept(ls, 0, 0);
    CHECK(c >= 0 && s >= 0);
    close(s);
    close(ls);
    close(c);
    ls = listener("127.0.0.1", port, 4);
    CHECK(ls >= 0);
    close(ls);
    // a dup and a forked copy keep the listener; the last close frees the port
    ls = listener("127.0.0.1", port, 4);
    CHECK(ls >= 0);
    int d = dup(ls);
    close(ls);
    pid_t pid = fork();
    if (pid == 0) { close(d); _exit(0); }
    CHECK(reap(pid) == 0);
    c = dial("127.0.0.1", port);
    CHECK(c >= 0);
    close(c);
    close(d);
    CHECK(dial("127.0.0.1", port) == -1 && errno == ECONNREFUSED);
    return 1;
}

static int exit_frees(void) {
    int pp[2];
    CHECK(pipe(pp) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        int ls = listener("127.0.0.1", 0, 4);
        int port = port_of(ls);
        write(pp[1], &port, 4);
        accept(ls, 0, 0);
        pause();
        _exit(0);
    }
    int port = 0;
    CHECK(read(pp[0], &port, 4) == 4 && port);
    int c = dial("127.0.0.1", port);
    CHECK(c >= 0);
    usleep(200000);
    kill(pid, SIGKILL);
    char b[4];
    CHECK(read(c, b, 4) == 0);   // the dead server's end reads as eof
    reap(pid);
    close(c);
    int ls = listener("127.0.0.1", port, 4);
    CHECK(ls >= 0);
    close(ls);
    close(pp[0]);
    close(pp[1]);
    return 1;
}

static void* idle_thread(void* p) { (void)p; pause(); return 0; }
// a killed server with several threads must let go of its port too
static int exit_frees_threads(void) {
    int pp[2];
    CHECK(pipe(pp) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        int ls = listener("127.0.0.1", 0, 4);
        int port = port_of(ls);
        pthread_t t[3];
        for (int i = 0; i < 3; i++) pthread_create(&t[i], 0, idle_thread, 0);
        int c = -1;
        write(pp[1], &port, 4);
        c = accept(ls, 0, 0);
        write(c, "t", 1);
        pause();
        _exit(0);
    }
    int port = 0;
    CHECK(read(pp[0], &port, 4) == 4 && port);
    int c = dial("127.0.0.1", port);
    CHECK(c >= 0);
    char b[4];
    CHECK(read(c, b, 1) == 1);
    kill(pid, SIGKILL);
    reap(pid);
    CHECK(read(c, b, 4) == 0);
    close(c);
    usleep(200000);
    int ls = listener("127.0.0.1", port, 4);
    CHECK(ls >= 0);
    close(ls);
    return 1;
}

// the wire side that was there before: tcp out, and a resolver style udp query
static int outgoing(void) {
    int c = dial("10.0.2.2", 18472);
    CHECK(c >= 0);
    CHECK(port_of(c) > 0);
    const char* get = "GET /hello HTTP/1.0\r\n\r\n";
    CHECK(write(c, get, strlen(get)) == (ssize_t)strlen(get));
    static char buf[4096];
    size_t got = 0;
    ssize_t r;
    while (got < sizeof buf - 1 && (r = read(c, buf + got, sizeof buf - 1 - got)) > 0) got += (size_t)r;
    buf[got] = 0;
    CHECK(strstr(buf, "hello from the host"));
    close(c);
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in any = addr_of("0.0.0.0", 0), ns = addr_of("10.0.2.3", 53), from;
    CHECK(bind(u, (struct sockaddr*)&any, sizeof any) == 0);
    static const unsigned char q[] = { 0x12, 0x34, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0,
        7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0, 0, 1, 0, 1 };
    CHECK(sendto(u, q, sizeof q, 0, (struct sockaddr*)&ns, sizeof ns) == (ssize_t)sizeof q);
    struct pollfd p = { .fd = u, .events = POLLIN };
    CHECK(poll(&p, 1, 8000) == 1);
    socklen_t fl = sizeof from;
    r = recvfrom(u, buf, sizeof buf, 0, (struct sockaddr*)&from, &fl);
    CHECK(r > 12 && (unsigned char)buf[0] == 0x12 && (unsigned char)buf[1] == 0x34);
    CHECK(from.sin_addr.s_addr == ns.sin_addr.s_addr && ntohs(from.sin_port) == 53);
    close(u);
    return 1;
}

// the next four talk to tools/qemu-test/lotest_host.py on the host
#define SLOWN (8u * 1024u * 1024u)
#define RXN (2u * 1024u * 1024u)

// one blocking send to a reader that sleeps first: it must queue every byte,
// then the host's checksum must match ours
static int slow_reader(void) {
    alarm(90);
    int c = dial("10.0.2.2", 18472);
    CHECK(c >= 0);
    uint8_t* b = malloc(SLOWN);
    CHECK(b);
    fill(b, SLOWN, 3);
    char line[64];
    int n = snprintf(line, sizeof line, "SLOW %u\n", SLOWN);
    CHECK(write(c, line, n) == n);
    long t0 = now_ms();
    ssize_t w = send(c, b, SLOWN, 0);
    if (w != (ssize_t)SLOWN) { snprintf(g_why, sizeof g_why, "send returned %zd errno %d", w, errno); return 0; }
    CHECK(now_ms() - t0 >= 3000);   // it really had to wait for the reader
    char want[64], got[64];
    int wn = snprintf(want, sizeof want, "sum=%08x len=%08u\n", sum_of(b, SLOWN), SLOWN);
    // peek twice, then take it: nothing may be consumed by a peek
    ssize_t a = recv(c, got, 4, MSG_PEEK);
    CHECK(a > 0 && !memcmp(got, want, a));
    CHECK(recv(c, got, a, MSG_PEEK) == a && !memcmp(got, want, a));
    // the host sends the reply in two pieces: waitall gets it in one call
    a = recv(c, got, wn, MSG_WAITALL);
    if (a != wn || memcmp(got, want, wn)) { snprintf(g_why, sizeof g_why, "waitall %zd of %d", a, wn); return 0; }
    CHECK(recv(c, got, sizeof got, MSG_WAITALL) == 0);   // eof ends a waitall
    close(c);
    return 1;
}

// non-blocking against the same reader: EAGAIN while it sleeps, POLLOUT after
static int slow_reader_nonblock(void) {
    alarm(90);
    int c = dial("10.0.2.2", 18472);
    CHECK(c >= 0);
    uint8_t* b = malloc(SLOWN);
    CHECK(b);
    fill(b, SLOWN, 4);
    char line[64];
    int n = snprintf(line, sizeof line, "SLOW %u\n", SLOWN);
    CHECK(write(c, line, n) == n);
    CHECK(fcntl(c, F_SETFL, O_NONBLOCK) == 0);
    size_t done = 0;
    int again = 0;
    while (done < SLOWN) {
        ssize_t w = send(c, b + done, SLOWN - done, 0);
        if (w > 0) { done += (size_t)w; continue; }
        CHECK(w < 0 && errno == EAGAIN);
        again++;
        struct pollfd p = { .fd = c, .events = POLLOUT };
        CHECK(poll(&p, 1, 20000) == 1 && (p.revents & POLLOUT));
    }
    CHECK(again > 0);
    CHECK(fcntl(c, F_SETFL, 0) == 0);
    char want[64], got[64];
    int wn = snprintf(want, sizeof want, "sum=%08x len=%08u\n", sum_of(b, SLOWN), SLOWN);
    struct msghdr m = { 0 };
    struct iovec iv[2] = { { got, 7 }, { got + 7, (size_t)wn - 7 } };
    m.msg_iov = iv;
    m.msg_iovlen = 2;
    CHECK(recvmsg(c, &m, MSG_WAITALL) == wn && !memcmp(got, want, wn));
    close(c);
    return 1;
}

// we are the slow reader: our window shuts and must reopen
static int slow_self(void) {
    alarm(90);
    int c = dial("10.0.2.2", 18472);
    CHECK(c >= 0);
    uint8_t* b = malloc(RXN);
    uint8_t* w = malloc(RXN);
    CHECK(b && w);
    fill(w, RXN, 5);
    char line[64];
    int n = snprintf(line, sizeof line, "TAKE %u\n", RXN);
    CHECK(write(c, line, n) == n);
    sleep(5);
    CHECK(recv(c, b, RXN, MSG_WAITALL) == (ssize_t)RXN);
    CHECK(!memcmp(b, w, RXN));
    close(c);
    return 1;
}

static int refused_wire(void) {
    CHECK(dial("10.0.2.2", 1) == -1 && errno == ECONNREFUSED);
    return 1;
}

static int refused(void) {
    CHECK(dial("127.0.0.1", 1) == -1 && errno == ECONNREFUSED);
    CHECK(dial("127.9.9.9", 2) == -1 && errno == ECONNREFUSED);
    int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in a = addr_of("127.0.0.1", 1);
    CHECK(connect(c, (struct sockaddr*)&a, sizeof a) == -1 && (errno == ECONNREFUSED || errno == EINPROGRESS));
    close(c);
    // ipv6 is available: a socket, and nobody listens on ::1 port 1.
    int s6 = socket(AF_INET6, SOCK_STREAM, 0);
    CHECK(s6 >= 0);
    struct sockaddr_in6 a6;
    memset(&a6, 0, sizeof a6);
    a6.sin6_family = AF_INET6; a6.sin6_port = htons(1); a6.sin6_addr.s6_addr[15] = 1;
    CHECK(connect(s6, (struct sockaddr*)&a6, sizeof a6) == -1 && errno == ECONNREFUSED);
    close(s6);
    return 1;
}

static int busy_port(void) {
    int ls = listener("0.0.0.0", 0, 4);
    CHECK(ls >= 0);
    int port = port_of(ls);
    int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in a = addr_of("127.0.0.1", port);
    CHECK(bind(s, (struct sockaddr*)&a, sizeof a) == -1 && errno == EADDRINUSE);
    CHECK(setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) == 0);
    int v = 0; socklen_t vl = sizeof v;
    CHECK(getsockopt(s, SOL_SOCKET, SO_REUSEADDR, &v, &vl) == 0 && v == 1);
    CHECK(bind(s, (struct sockaddr*)&a, sizeof a) == -1 && errno == EADDRINUSE);
    struct sockaddr_in w = addr_of("8.8.4.4", 0);
    int s2 = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(bind(s2, (struct sockaddr*)&w, sizeof w) == -1 && errno == EADDRNOTAVAIL);
    CHECK(accept(s2, 0, 0) == -1 && errno == EINVAL);
    close(s2);
    close(s);
    close(ls);
    return 1;
}

static int udp_both(void) {
    int a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(a >= 0 && b >= 0);
    struct sockaddr_in any = addr_of("127.0.0.1", 0);
    CHECK(bind(a, (struct sockaddr*)&any, sizeof any) == 0);
    int pa = port_of(a);
    CHECK(pa > 0);
    struct sockaddr_in to = addr_of("127.0.0.1", pa), from;
    socklen_t fl = sizeof from;
    CHECK(sendto(b, "hello", 5, 0, (struct sockaddr*)&to, sizeof to) == 5);
    char buf[64];
    CHECK(recvfrom(a, buf, sizeof buf, 0, (struct sockaddr*)&from, &fl) == 5 && !memcmp(buf, "hello", 5));
    CHECK(fl == 16 && from.sin_addr.s_addr == inet_addr("127.0.0.1") && ntohs(from.sin_port) == port_of(b));
    CHECK(sendto(a, "yo", 2, 0, (struct sockaddr*)&from, fl) == 2);
    CHECK(recv(b, buf, sizeof buf, 0) == 2 && !memcmp(buf, "yo", 2));
    // boundaries, truncation, a large one, sendmsg
    CHECK(connect(b, (struct sockaddr*)&to, sizeof to) == 0);
    CHECK(send(b, "one", 3, 0) == 3 && send(b, "three", 5, 0) == 5);
    CHECK(recv(a, buf, 2, MSG_PEEK) == 2);
    CHECK(recv(a, buf, 2, MSG_TRUNC) == 3);
    CHECK(recv(a, buf, sizeof buf, 0) == 5);
    static uint8_t big[20000], back[20000];
    fill(big, sizeof big, 3);
    CHECK(send(b, big, sizeof big, 0) == (ssize_t)sizeof big);
    CHECK(recv(a, back, sizeof back, 0) == (ssize_t)sizeof big && !memcmp(big, back, sizeof big));
    struct iovec iv[2] = { { "ab", 2 }, { "cd", 2 } };
    struct msghdr m = { .msg_iov = iv, .msg_iovlen = 2 };
    CHECK(sendmsg(b, &m, 0) == 4);
    struct iovec riv = { buf, sizeof buf };
    struct msghdr r = { .msg_name = &from, .msg_namelen = sizeof from, .msg_iov = &riv, .msg_iovlen = 1 };
    CHECK(recvmsg(a, &r, 0) == 4 && !memcmp(buf, "abcd", 4) && r.msg_namelen == 16);
    // nobody there: a connected socket hears it
    struct sockaddr_in none = addr_of("127.0.0.1", 9);
    CHECK(connect(b, (struct sockaddr*)&none, sizeof none) == 0);
    CHECK(send(b, "x", 1, 0) == 1);
    CHECK(recv(b, buf, sizeof buf, MSG_DONTWAIT) == -1 && errno == ECONNREFUSED);
    // what c-ares does to see whether there is ipv4
    int c = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in p = addr_of("127.0.0.1", 65535);
    CHECK(connect(c, (struct sockaddr*)&p, sizeof p) == 0);
    CHECK(port_of(c) > 0);
    // a blocking recv parks until the datagram comes
    pid_t pid = fork();
    if (pid == 0) {
        usleep(200000);
        _exit(sendto(c, "late", 4, 0, (struct sockaddr*)&to, sizeof to) != 4);
    }
    // c is connected elsewhere but sendto names the target
    CHECK(recv(a, buf, sizeof buf, 0) == 4);
    CHECK(reap(pid) == 0);
    close(a);
    close(b);
    close(c);
    return 1;
}

static int select_loop(void) {
    int ls = listener("127.0.0.1", 0, 8);
    CHECK(ls >= 0);
    int port = port_of(ls);
    pid_t pids[5];
    for (int i = 0; i < 5; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            close(ls);
            int c = dial("127.0.0.1", port);
            if (c < 0) _exit(1);
            char b[32];
            for (int k = 0; k < 20; k++) {
                if (send(c, "0123456789", 10, 0) != 10) _exit(2);
                if (read_full(c, b, 10) != 10) _exit(3);
            }
            _exit(0);
        }
    }
    int cl[16], nc = 0, closed = 0;
    while (closed < 5) {
        fd_set r;
        FD_ZERO(&r);
        FD_SET(ls, &r);
        int mx = ls;
        for (int i = 0; i < nc; i++) if (cl[i] >= 0) { FD_SET(cl[i], &r); if (cl[i] > mx) mx = cl[i]; }
        struct timeval tv = { 5, 0 };
        int n = select(mx + 1, &r, 0, 0, &tv);
        CHECK(n > 0);
        if (FD_ISSET(ls, &r)) { cl[nc] = accept(ls, 0, 0); CHECK(cl[nc] >= 0); nc++; }
        for (int i = 0; i < nc; i++) {
            if (cl[i] < 0 || !FD_ISSET(cl[i], &r)) continue;
            char b[256];
            ssize_t got = recv(cl[i], b, sizeof b, 0);
            if (got <= 0) { close(cl[i]); cl[i] = -1; closed++; continue; }
            CHECK(send(cl[i], b, got, 0) == got);
        }
    }
    for (int i = 0; i < 5; i++) CHECK(reap(pids[i]) == 0);
    close(ls);
    return 1;
}

struct later { int fd; };
static void* close_later(void* p) {
    usleep(300000);
    close(((struct later*)p)->fd);
    return 0;
}
static int blocked_close(void) {
    int ls = listener("127.0.0.1", 0, 4);
    CHECK(ls >= 0);
    int c = dial("127.0.0.1", port_of(ls));
    int s = accept(ls, 0, 0);
    CHECK(c >= 0 && s >= 0);
    struct later l = { s };
    pthread_t t;
    CHECK(pthread_create(&t, 0, close_later, &l) == 0);
    char b[8];
    long t0 = now_ms();
    CHECK(recv(c, b, sizeof b, 0) == 0);
    CHECK(now_ms() - t0 >= 200);
    pthread_join(t, 0);
    // after the close: eof stays, writes fail
    CHECK(recv(c, b, sizeof b, 0) == 0);
    CHECK(send(c, "x", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE);
    close(c);
    close(ls);
    return 1;
}

static volatile int g_sigpipe;
static void on_pipe(int s) { (void)s; g_sigpipe++; }
static int errors(void) {
    int ls = listener("127.0.0.1", 0, 4);
    CHECK(ls >= 0);
    int port = port_of(ls);
    signal(SIGPIPE, on_pipe);
    // close with unread bytes is a reset
    int c = dial("127.0.0.1", port), s = accept(ls, 0, 0);
    CHECK(c >= 0 && s >= 0);
    CHECK(write(c, "unread", 6) == 6);
    close(s);
    char b[16];
    CHECK(read(c, b, sizeof b) == -1 && errno == ECONNRESET);
    CHECK(write(c, "x", 1) == -1 && errno == EPIPE && g_sigpipe == 1);
    close(c);
    // half close: eof one way, data the other way
    c = dial("127.0.0.1", port);
    s = accept(ls, 0, 0);
    CHECK(c >= 0 && s >= 0);
    CHECK(send(c, "req", 3, 0) == 3 && shutdown(c, SHUT_WR) == 0);
    CHECK(read(s, b, sizeof b) == 3);
    struct pollfd p = { .fd = s, .events = POLLIN };
    CHECK(poll(&p, 1, 1000) == 1);
    CHECK(read(s, b, sizeof b) == 0);
    CHECK(write(s, "answer", 6) == 6);
    CHECK(read(c, b, sizeof b) == 6);
    CHECK(send(c, "x", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE);
    // nonblocking send fills up, then poll says writable again
    fcntl(s, F_SETFL, O_NONBLOCK);
    static char chunk[65536];
    int total = 0;
    ssize_t w;
    while ((w = send(s, chunk, sizeof chunk, 0)) > 0 && total < (16 << 20)) total += (int)w;
    CHECK(w == -1 && errno == EAGAIN);
    struct pollfd q = { .fd = s, .events = POLLOUT };
    CHECK(poll(&q, 1, 100) == 0);
    int left = total;
    while (left > 0) {
        ssize_t r = read(c, chunk, sizeof chunk);
        CHECK(r > 0);
        left -= (int)r;
    }
    CHECK(poll(&q, 1, 1000) == 1 && (q.revents & POLLOUT));
    close(c);
    close(s);
    close(ls);
    signal(SIGPIPE, SIG_IGN);
    return 1;
}

static int vectors(void) {
    int ls = listener("0.0.0.0", 0, 4);
    CHECK(ls >= 0);
    int c = dial("0.0.0.0", port_of(ls)), s = accept(ls, 0, 0);
    CHECK(c >= 0 && s >= 0);
    static uint8_t big[200000], back[200000];
    fill(big, sizeof big, 1);
    pid_t pid = fork();
    if (pid == 0) {
        struct iovec iv[3] = { { big, 1 }, { big + 1, 99999 }, { big + 100000, 100000 } };
        if (writev(c, iv, 3) != (ssize_t)sizeof big) _exit(1);
        struct msghdr m = { .msg_iov = iv, .msg_iovlen = 3 };
        if (sendmsg(c, &m, 0) != (ssize_t)sizeof big) _exit(2);
        _exit(0);
    }
    for (int round = 0; round < 2; round++) {
        size_t got = 0;
        while (got < sizeof back) {
            struct iovec iv[2] = { { back + got, 1000 < sizeof back - got ? 1000 : sizeof back - got }, { 0, 0 } };
            size_t more = sizeof back - got - iv[0].iov_len;
            iv[1].iov_base = back + got + iv[0].iov_len;
            iv[1].iov_len = more;
            ssize_t r;
            if (round == 0) r = readv(s, iv, 2);
            else {
                struct msghdr m = { .msg_iov = iv, .msg_iovlen = 2 };
                r = recvmsg(s, &m, 0);
            }
            CHECK(r > 0);
            got += (size_t)r;
        }
        CHECK(!memcmp(big, back, sizeof big));
    }
    CHECK(reap(pid) == 0);
    struct stat st;
    CHECK(fstat(c, &st) == 0 && S_ISSOCK(st.st_mode));
    close(c);
    close(s);
    close(ls);
    return 1;
}

// the outside half: 4 http clients from the host at once, then one from
// localhost on the same 0.0.0.0 listener
#define BODY (2u * 1024u * 1024u)
static uint8_t* g_body;
static void* serve_one(void* arg) {
    int c = (int)(long)arg;
    char req[1024];
    int n = 0;
    while (n < (int)sizeof req - 1) {
        ssize_t r = recv(c, req + n, sizeof req - 1 - n, 0);
        if (r <= 0) break;
        n += (int)r;
        req[n] = 0;
        if (strstr(req, "\r\n\r\n")) break;
    }
    char hdr[128];
    int h = snprintf(hdr, sizeof hdr, "HTTP/1.0 200 OK\r\nContent-Length: %u\r\n\r\n", BODY);
    ssize_t a = send(c, hdr, h, MSG_NOSIGNAL);
    ssize_t b = send(c, g_body, BODY, MSG_NOSIGNAL);
    long ok = n > 0 && a == h && b == (ssize_t)BODY;
    if (!ok) fprintf(stderr, "[lotest] net client: req %d hdr %zd body %zd errno %d\n", n, a, b, errno);
    shutdown(c, SHUT_WR);
    char sink[64];
    while (recv(c, sink, sizeof sink, 0) > 0) {}
    close(c);
    return (void*)ok;
}
static int net_server(void) {
    alarm(150);
    g_body = malloc(BODY);
    CHECK(g_body);
    fill(g_body, BODY, 7);
    int ls = listener("0.0.0.0", 8080, 16);
    CHECK(ls >= 0);
    fprintf(stderr, "[lotest] net listening sum=%08x\n", sum_of(g_body, BODY));
    pthread_t t[4];
    for (int i = 0; i < 4; i++) {
        struct pollfd p = { .fd = ls, .events = POLLIN };
        CHECK(poll(&p, 1, 60000) == 1);
        struct sockaddr_in peer;
        socklen_t pl = sizeof peer;
        int c = accept(ls, (struct sockaddr*)&peer, &pl);
        CHECK(c >= 0);
        struct sockaddr_in me;
        socklen_t ml = sizeof me;
        getsockname(c, (struct sockaddr*)&me, &ml);
        fprintf(stderr, "[lotest] net accept from %s:%d on %s:%d\n", inet_ntoa(peer.sin_addr), ntohs(peer.sin_port),
                "local", ntohs(me.sin_port));
        CHECK(pthread_create(&t[i], 0, serve_one, (void*)(long)c) == 0);
    }
    for (int i = 0; i < 4; i++) {
        void* ok = 0;
        pthread_join(t[i], &ok);
        CHECK(ok);
    }
    pid_t pid = fork();
    if (pid == 0) {
        int c = dial("127.0.0.1", 8080);
        if (c < 0 || send(c, "GET /\r\n\r\n", 9, 0) != 9) _exit(1);
        size_t got = 0;
        char b[4096];
        ssize_t r;
        while ((r = read(c, b, sizeof b)) > 0) got += (size_t)r;
        _exit(got < BODY);
    }
    int c = accept(ls, 0, 0);
    CHECK(c >= 0);
    CHECK(serve_one((void*)(long)c));
    CHECK(reap(pid) == 0);
    close(ls);
    return 1;
}

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);
    RUN(basic);
    RUN(many_clients);
    RUN(big_transfer);
    RUN(nonblock_epoll);
    RUN(accept_timeout);
    RUN(port_reuse);
    RUN(exit_frees);
    RUN(exit_frees_threads);
    RUN(refused);
    RUN(busy_port);
    RUN(udp_both);
    RUN(select_loop);
    RUN(blocked_close);
    RUN(errors);
    RUN(vectors);
    if (argc > 1 && !strcmp(argv[1], "net")) {
        RUN(outgoing);
        RUN(refused_wire);
        RUN(slow_reader);
        RUN(slow_reader_nonblock);
        RUN(slow_self);
        int ok = net_server();
        alarm(0);
        report("net_server", ok, g_why);
    }
    fprintf(stderr, "[lotest] DONE pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail != 0;
}
// end of file.


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <poll.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <netinet/in.h>
#include <arpa/inet.h>

enum { K_PIPE = 0, K_EVFD = 1, K_MIXED = 2, K_TIMERFD = 3, K_TFDWAKE = 4, K_CONNECT = 5,
       K_PTY = 6 };

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static long cpu_ms(void) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return -1;
    return (ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000L +
           (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1000L;
}

static int g_kind = K_PIPE;
static int g_secs = 10;
static int g_pipe_rd = -1, g_pipe_wr = -1;   // pipe read/write ends
static int g_tfd = -1;                       // timerfd / eventfd / socket / pty master
static int g_sfd = -1;                       // pty slave
static volatile int g_pty_run = 0;           // pty drainer: keep draining while set
static volatile long g_pty_drains = 0;       // pty drainer: bytes it read off the master
static volatile long g_pty_drain_ms = -1;    // pty drainer: when the drain read succeeded

static void make_pipe(void) {
    int f[2];
    if (pipe(f) != 0) { perror("[pollrestart] pipe"); exit(1); }
    g_pipe_rd = f[0]; g_pipe_wr = f[1];
}

// a never-firing timerfd: armed 100 s out so it cannot expire inside a run.
static void make_timerfd(void) {
    g_tfd = timerfd_create(CLOCK_MONOTONIC, 0);
    if (g_tfd < 0) { perror("[pollrestart] timerfd"); exit(1); }
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    its.it_value.tv_sec = 100;
    timerfd_settime(g_tfd, 0, &its, NULL);
}

// the probe always ends on the real event (mixed/pipe/evfd) so the poll loop
// returns through the event path, not the timeout.
static void* waker(void* a) {
    (void)a;
    struct timespec ts = { g_secs - 1, 0 };
    nanosleep(&ts, NULL);
    if (g_pipe_wr >= 0) {
        (void)!write(g_pipe_wr, "x", 1);
    } else if (g_kind == K_EVFD) {
        unsigned long long one = 1;
        (void)!write(g_tfd, &one, sizeof(one));   // g_tfd holds the eventfd in evfd mode
    }
    return NULL;
}

// pty POLLOUT probe: fill the slave's output ring so the slave is NOT writable,
// then drain the master a few times mid-run. each drain makes the slave
// writable again, which is the event the parked poll(POLLOUT) is waiting for.
// without a producer wake that transition is only noticed by the timer
// backstop; with kurono.pollpty Kpty::MasterRead wakes the poller. drains are
// spaced so the ring refills in between (the main thread is parked, so it does
// not write more: one drain is enough to make POLLOUT ready and end the poll).
static void* pty_drainer(void* a) {
    (void)a;
    char b[4096];
    // drain near the end so the parked poll is long, like the other kinds: the
    // whole point is how much ring-0 cpu the WAIT costs, not the wake itself.
    long dms = (long)g_secs * 1000 - 1000;
    if (dms < 100) dms = 100;
    struct timespec ts = { dms / 1000, (dms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
    while (g_pty_run) {
        ssize_t r = read(g_tfd, b, sizeof(b));       // master read = the ring's drain
        if (r > 0) { g_pty_drains += r; g_pty_drain_ms = now_ms(); return NULL; }
        struct timespec t2 = { 0, 50 * 1000 * 1000 };
        nanosleep(&t2, NULL);
    }
    return NULL;
}

int main(int argc, char** argv) {
    if (argc >= 2) { int v = atoi(argv[1]); if (v > 0 && v < 600) g_secs = v; }
    const char* kind = "pipe";
    if (argc >= 3) kind = argv[2];

    struct pollfd pfd[2];
    int nfd = 1;
    int have_waker = 1;
    int pto = -1;

    if (!strcmp(kind, "evfd")) {
        g_kind = K_EVFD;
        g_tfd = eventfd(0, 0);
        if (g_tfd < 0) { perror("[pollrestart] eventfd"); return 1; }
        pfd[0].fd = g_tfd; pfd[0].events = POLLIN; pfd[0].revents = 0;
    } else if (!strcmp(kind, "timerfd")) {
        g_kind = K_TIMERFD;
        make_timerfd();
        pfd[0].fd = g_tfd; pfd[0].events = POLLIN; pfd[0].revents = 0;
        have_waker = 0;
        pto = g_secs * 1000;   // finite: an infinite poll on a silent fd never returns
        kind = "timerfd";
    } else if (!strcmp(kind, "tfdwake")) {
        g_kind = K_TFDWAKE;
        g_tfd = timerfd_create(CLOCK_MONOTONIC, 0);
        if (g_tfd < 0) { perror("[pollrestart] timerfd"); return 1; }
        struct itimerspec its;
        memset(&its, 0, sizeof(its));
        its.it_value.tv_sec = g_secs / 2;   // expires mid-run; probe must get POLLIN
        timerfd_settime(g_tfd, 0, &its, NULL);
        pfd[0].fd = g_tfd; pfd[0].events = POLLIN; pfd[0].revents = 0;
        have_waker = 0;
        kind = "tfdwake";
    } else if (!strcmp(kind, "connect") || !strcmp(kind, "connok")) {
        g_kind = K_CONNECT;
        // retry until dhcp has the link up: before that connect() fails with
        // ENETUNREACH/EHOSTUNREACH instead of parking in SYN_SENT.
        long deadline = now_ms() + 8000;
        int last = 0;
        // connok: the qemu host's loopback has a listener (qemu's 10.0.2.2 is
        // the host), so the connect completes and poll(POLLOUT) must return
        // ready. it is the positive half of the probe: POLLOUT is really
        // reported once established, and a parked connect is woken promptly
        // (conn_done in WakeRxPollers), not left to the 250-tick backstop.
        int connok = !strcmp(kind, "connok");
        for (;;) {
            g_tfd = socket(AF_INET, SOCK_STREAM, 0);
            if (g_tfd < 0) { perror("[pollrestart] socket"); return 1; }
            int fl = fcntl(g_tfd, F_GETFL, 0);
            if (fl >= 0) fcntl(g_tfd, F_SETFL, fl | O_NONBLOCK);
            struct sockaddr_in sa;
            memset(&sa, 0, sizeof(sa));
            sa.sin_family = AF_INET;
            sa.sin_port = htons(connok ? 8123 : 80);
            inet_pton(AF_INET, connok ? "10.0.2.2" : "10.0.2.100", &sa.sin_addr);
            last = 0;
            if (connect(g_tfd, (struct sockaddr*)&sa, sizeof(sa)) == 0) break;
            last = errno;
            if (last == EINPROGRESS || last == EALREADY) break;
            close(g_tfd); g_tfd = -1;
            if (now_ms() >= deadline) break;
            struct timespec ts = { 0, 100 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
        fprintf(stderr, "[pollrestart] kind=%s connect_errno=%d (0=established %d=in-progress %d=no-route)\n",
                kind, last, EINPROGRESS, ENETUNREACH);
        fflush(stderr);
        if (g_tfd < 0) return 1;
        pfd[0].fd = g_tfd; pfd[0].events = POLLOUT; pfd[0].revents = 0;
        have_waker = 0;
        pto = connok ? 5000 : g_secs * 1000;   // connect: a never-established connect parks forever
    } else if (!strcmp(kind, "pty")) {
        g_kind = K_PTY;
        // a /dev/ptmx pair: this fd is the master, the slave is a program's
        // stdio. unlockpt (TIOCSPTLCK 0), then TIOCGPTN names /dev/pts/N.
        g_tfd = open("/dev/ptmx", O_RDWR | O_NOCTTY);
        if (g_tfd < 0) { perror("[pollrestart] ptmx"); return 1; }
        int unlock = 0;
        if (ioctl(g_tfd, 0x40045431u, &unlock) != 0) { perror("[pollrestart] unlockpt"); return 1; }
        int ptno = -1;
        if (ioctl(g_tfd, 0x80045430u, &ptno) != 0 || ptno < 0) { perror("[pollrestart] ptsname"); return 1; }
        char spath[40];
        snprintf(spath, sizeof(spath), "/dev/pts/%d", ptno);
        g_sfd = open(spath, O_RDWR | O_NOCTTY);
        if (g_sfd < 0) { perror("[pollrestart] pts"); return 1; }
        {   // raw slave: no ONLCR, so bytes are 1:1 and the ring fills predictably
            struct termios tio;
            if (tcgetattr(g_sfd, &tio) == 0) { cfmakeraw(&tio); tcsetattr(g_sfd, TCSANOW, &tio); }
        }
        // re-grow the slave's output ring until a write takes nothing: the slave
        // is now NOT writable, i.e. poll(POLLOUT) must park. the writer never
        // blocks forever - SlaveWrite returns -11 (EAGAIN) on a full ring - so we
        // can probe it by writing 4 KB at a time and watching for a short return.
        int fl = fcntl(g_sfd, F_GETFL, 0);
        if (fl >= 0) fcntl(g_sfd, F_SETFL, fl | O_NONBLOCK);
        char fill[4096];
        memset(fill, 'a', sizeof(fill));
        long total = 0;
        for (;;) {
            ssize_t w = write(g_sfd, fill, sizeof(fill));
            if (w > 0) total += w;
            if (w < (ssize_t)sizeof(fill)) break;   // ring full (short/zero write)
            if (total > (long)1 << 20) break;
        }
        if (fl >= 0) fcntl(g_sfd, F_SETFL, fl);
        pfd[0].fd = g_sfd; pfd[0].events = POLLOUT; pfd[0].revents = 0;
        have_waker = 0;                            // the drainer thread is the waker
        pto = g_secs * 1000;                       // finite: if no wake ever comes, the probe times out
        fprintf(stderr, "[pollrestart] kind=pty filled=%ld slave=%d master=%d\n",
                total, g_sfd, g_tfd);
        fflush(stderr);

        pthread_t dt;
        g_pty_run = 1;
        pthread_create(&dt, NULL, pty_drainer, NULL);
        long c0 = cpu_ms(), t0 = now_ms();
        long entries = 0, ready = 0, zero = 0, intr = 0;
        for (;;) {
            int r = poll(pfd, nfd, pto);
            entries++;
            if (r > 0) { ready++; break; }
            if (r == 0) { zero++; break; }
            if (r < 0) {
                if (errno == EINTR) { intr++; if (now_ms() - t0 > (long)g_secs * 1000) break; continue; }
                break;
            }
        }
        long pdt = now_ms() - t0;
        long dc = cpu_ms() - c0;
        g_pty_run = 0;
        pthread_join(dt, NULL);
        if (pdt <= 0) pdt = 1;
        long drain_lat = (g_pty_drain_ms >= 0) ? (pdt - ((long)g_secs * 1000 - 1000))
                                               : -1;   // ms from the drain read to poll return
        fprintf(stderr,
                "[pollrestart] kind=pty wait_ms=%ld entries=%ld ready=%ld zeroret=%ld eintr=%ld "
                "cpu_ms=%ld cpu_pct=%ld drained=%ld wake_ms=%ld revents=%#x\n",
                pdt, entries, ready, zero, intr, dc, dc * 100L / pdt, g_pty_drains, drain_lat,
                (unsigned)pfd[0].revents);
        fflush(stderr);
        close(g_sfd); close(g_tfd);
        return 0;
    } else if (!strcmp(kind, "mixed")) {
        g_kind = K_MIXED;
        make_pipe();
        make_timerfd();
        pfd[0].fd = g_pipe_rd; pfd[0].events = POLLIN; pfd[0].revents = 0;
        pfd[1].fd = g_tfd;     pfd[1].events = POLLIN; pfd[1].revents = 0;
        nfd = 2;
        kind = "mixed";
    } else {
        g_kind = K_PIPE;
        make_pipe();
        pfd[0].fd = g_pipe_rd; pfd[0].events = POLLIN; pfd[0].revents = 0;
        kind = "pipe";
    }

    pthread_t t;
    if (have_waker) pthread_create(&t, NULL, waker, NULL);

    long c0 = cpu_ms(), t0 = now_ms();
    long entries = 0, ready = 0, zero = 0, intr = 0;
    for (;;) {
        int r = poll(pfd, nfd, pto);
        entries++;
        if (r > 0) { ready++; break; }
        if (r == 0) { zero++; break; }             // finite poll timed out (timerfd mode)
        if (r < 0) {
            if (errno == EINTR) { intr++; if (now_ms() - t0 > (long)g_secs * 1000) break; continue; }
            break;
        }
    }
    long dt = now_ms() - t0;
    long dc = cpu_ms() - c0;
    if (have_waker) pthread_join(t, NULL);
    if (dt <= 0) dt = 1;

    fprintf(stderr,
            "[pollrestart] kind=%s wait_ms=%ld entries=%ld ready=%ld zeroret=%ld eintr=%ld "
            "cpu_ms=%ld cpu_pct=%ld\n",
            kind, dt, entries, ready, zero, intr, dc, dc * 100L / dt);
    fflush(stderr);
    return 0;
}

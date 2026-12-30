// shmtest - MAP_SHARED anonymous memory across fork, MAP_SHARED files and
// inotify (kurono.shmtest=1). runs on linux too. prints one line per check and
// ends with "SHMTEST: PASS" or "SHMTEST: FAIL <first failure>".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_fail;
static char g_first[80];
static void check(const char* name, int ok, long detail) {
    fprintf(stderr, "[shmtest] %s %s (%ld)\n", name, ok ? "ok" : "FAIL", detail);
    if (!ok && !g_fail++) snprintf(g_first, sizeof(g_first), "%s", name);
}
#define PG 4096
static volatile char* anon(size_t n) {
    void* p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : (volatile char*)p;
}
static int wait_ok(pid_t p) {
    int st = -1;
    if (p <= 0 || waitpid(p, &st, 0) != p) return 0;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}
static long free_kb(void) {
    struct sysinfo si;
    sysinfo(&si);
    return (long)((uint64_t)si.freeram * si.mem_unit / 1024);
}
static long now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000L + t.tv_nsec / 1000;
}

static void test_anon(void) {
    volatile char* m = anon(8 * PG);
    check("anon-map", m != NULL, 0);
    if (!m) return;
    m[0] = 1;
    int go[2], back[2];
    if (pipe(go) || pipe(back)) { check("pipes", 0, errno); return; }
    pid_t p = fork();
    if (p == 0) {
        char c;
        m[1] = 2;                 // touched before fork
        m[3 * PG] = 3;            // first touched by the child only
        write(back[1], "a", 1);
        if (read(go[0], &c, 1) != 1) _exit(2);
        _exit(m[2] == 4 && m[5 * PG] == 5 ? 0 : 1);   // parent's writes after fork
    }
    char c;
    read(back[0], &c, 1);
    check("anon-child-write", m[1] == 2, m[1]);
    check("anon-child-first-touch", m[3 * PG] == 3, m[3 * PG]);
    m[2] = 4; m[5 * PG] = 5;
    write(go[1], "b", 1);
    check("anon-parent-write", wait_ok(p), 0);

    p = fork();
    if (p == 0) {
        pid_t g = fork();
        if (g == 0) { m[6 * PG] = 6; _exit(0); }
        _exit(wait_ok(g) && m[6 * PG] == 6 ? 0 : 1);
    }
    check("anon-grandchild", wait_ok(p) && m[6 * PG] == 6, m[6 * PG]);

    volatile uint32_t* ctr = (volatile uint32_t*)(m + 7 * PG);
    int good = 0, made = 0;
    pid_t kids[64];
    for (int i = 0; i < 64; i++) {
        kids[i] = fork();
        if (kids[i] == 0) {
            for (int k = 0; k < 1000; k++) __atomic_add_fetch(ctr, 1, __ATOMIC_SEQ_CST);
            _exit(0);
        }
        if (kids[i] > 0) made++;
    }
    for (int i = 0; i < 64; i++) if (wait_ok(kids[i])) good++;
    check("anon-64-counter", made == 64 && good == 64 && *ctr == 64000, (long)*ctr);

    // one side unmaps (all, then the parent a part) while the other uses it
    p = fork();
    if (p == 0) { munmap((void*)m, 8 * PG); _exit(0); }
    check("anon-child-unmap", wait_ok(p) && m[1] == 2 && m[3 * PG] == 3, m[1]);
    if (pipe(go) || pipe(back)) return;
    p = fork();
    if (p == 0) {
        char d;
        if (read(go[0], &d, 1) != 1) _exit(2);
        int ok = m[3 * PG] == 3 && m[5 * PG] == 5;   // pages the parent unmapped
        m[0] = 9;
        _exit(ok ? 0 : 1);
    }
    munmap((void*)(m + 2 * PG), 4 * PG);
    write(go[1], "c", 1);
    check("anon-parent-partial-unmap", wait_ok(p) && m[0] == 9 && m[6 * PG] == 6, m[0]);

    mprotect((void*)m, PG, PROT_READ);
    mprotect((void*)m, PG, PROT_READ | PROT_WRITE);
    madvise((void*)m, PG, MADV_DONTNEED);
    check("anon-dontneed-keeps", m[0] == 9, m[0]);
    p = fork();
    if (p == 0) { m[0] = 11; _exit(0); }
    check("anon-after-mprotect", wait_ok(p) && m[0] == 11, m[0]);
    munmap((void*)m, 2 * PG);
    munmap((void*)(m + 6 * PG), 2 * PG);

    volatile char* r = anon(2 * PG);
    r[0] = 1;
    p = fork();
    if (p == 0) {
        volatile char* n = mremap((void*)r, 2 * PG, 4 * PG, MREMAP_MAYMOVE);
        if (n == MAP_FAILED) _exit(2);
        n[PG] = 21; n[3 * PG] = 22;
        _exit(n[0] == 1 ? 0 : 1);
    }
    check("anon-mremap-shared", wait_ok(p) && r[PG] == 21, r[PG]);
    munmap((void*)r, 2 * PG);

    volatile char* q = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    q[0] = 1;
    p = fork();
    if (p == 0) { q[0] = 2; _exit(0); }
    check("anon-private-stays-private", wait_ok(p) && q[0] == 1, q[0]);
    munmap((void*)q, PG);
}

static void round_anon(void) {
    volatile char* m = anon(16 * PG);
    if (!m) return;
    m[0] = 1;
    pid_t p = fork();
    if (p == 0) { for (int i = 0; i < 16; i++) m[i * PG] = 7; _exit(0); }
    wait_ok(p);
    munmap((void*)m, 16 * PG);
}

#define FN "/tmp/shm_file"
static int make_file(const char* n, int pages) {
    int fd = open(n, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return fd;
    char b[PG];
    memset(b, 'x', PG);
    for (int i = 0; i < pages; i++) write(fd, b, PG);
    return fd;
}
static int byte_at(const char* n, off_t off) {
    char c = 0;
    int fd = open(n, O_RDONLY);
    if (fd < 0) return -1;
    int ok = pread(fd, &c, 1, off) == 1;
    close(fd);
    return ok ? (unsigned char)c : -1;
}
static char* map_file(int fd, size_t n, int prot) {
    void* p = mmap(NULL, n, prot, MAP_SHARED, fd, 0);
    return p == MAP_FAILED ? NULL : p;
}

static void test_file(void) {
    int fd = make_file(FN, 3);
    check("file-create", fd >= 0, errno);
    volatile char* m = (volatile char*)map_file(fd, 3 * PG, PROT_READ | PROT_WRITE);
    check("file-map", m && m[0] == 'x', errno);
    if (!m) return;

    m[10] = 'A';
    check("file-read-sees-map", byte_at(FN, 10) == 'A', byte_at(FN, 10));
    pwrite(fd, "B", 1, PG + 5);
    check("file-map-sees-write", m[PG + 5] == 'B', m[PG + 5]);
    m[11] = 'C';
    pwrite(fd, "D", 1, 12);
    check("file-write-keeps-map-byte", m[11] == 'C' && m[12] == 'D' && byte_at(FN, 11) == 'C', m[11]);

    int go[2], back[2];
    if (pipe(go) || pipe(back)) return;
    pid_t p = fork();
    if (p == 0) {
        // an unrelated open + map of the same file
        int f2 = open(FN, O_RDWR);
        volatile char* n = (volatile char*)map_file(f2, 3 * PG, PROT_READ | PROT_WRITE);
        if (!n || n[10] != 'A') _exit(1);
        n[20] = 'E';
        write(back[1], "a", 1);
        char c;
        if (read(go[0], &c, 1) != 1) _exit(2);
        _exit(n[21] == 'F' ? 0 : 3);
    }
    char c;
    close(back[1]);   // a child that gave up reads as end of file, not a hang
    read(back[0], &c, 1);
    check("file-other-mapper", m[20] == 'E', m[20]);
    m[21] = 'F';
    write(go[1], "b", 1);
    check("file-other-mapper-sees", wait_ok(p), 0);

    int rfd = open(FN, O_RDONLY);
    volatile char* ro = (volatile char*)map_file(rfd, 3 * PG, PROT_READ);
    m[22] = 'G';
    check("file-readonly-map-coherent", ro && ro[22] == 'G', ro ? ro[22] : -1);
    void* bad = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_SHARED, rfd, 0);
    check("file-readonly-fd-write-map-eacces", bad == MAP_FAILED && errno == EACCES, errno);
    if (ro) munmap((void*)ro, 3 * PG);
    close(rfd);

    check("file-msync", msync((void*)m, 3 * PG, MS_SYNC) == 0, errno);
    p = fork();
    if (p == 0) _exit(byte_at(FN, 22) == 'G' ? 0 : 1);
    check("file-msync-other-process-read", wait_ok(p), 0);

    // exit without msync or munmap
    p = fork();
    if (p == 0) { m[2 * PG] = 'H'; _exit(0); }
    check("file-exit-writeback", wait_ok(p) && byte_at(FN, 2 * PG) == 'H', byte_at(FN, 2 * PG));
    // killed by a signal
    p = fork();
    if (p == 0) { m[2 * PG + 1] = 'I'; kill(getpid(), SIGKILL); for (;;) pause(); }
    int st;
    waitpid(p, &st, 0);
    check("file-kill-writeback", byte_at(FN, 2 * PG + 1) == 'I', byte_at(FN, 2 * PG + 1));

    // rename while mapped, then write through the old mapping
    unlink("/tmp/shm_file2");
    m[30] = 'J';
    check("file-rename", rename(FN, "/tmp/shm_file2") == 0, errno);
    m[31] = 'K';
    check("file-rename-follows", byte_at("/tmp/shm_file2", 30) == 'J' && byte_at("/tmp/shm_file2", 31) == 'K',
          byte_at("/tmp/shm_file2", 31));
    munmap((void*)m, 3 * PG);
    close(fd);

    // munmap writes back, and a mapping made before the file grows
    fd = make_file(FN, 0);
    ftruncate(fd, 100);
    volatile char* t = (volatile char*)map_file(fd, 2 * PG, PROT_READ | PROT_WRITE);
    check("file-short-map", t != NULL, errno);
    if (!t) return;
    ftruncate(fd, 2 * PG);
    t[PG + 1] = 'L';
    t[1] = 'M';
    munmap((void*)t, 2 * PG);
    close(fd);
    struct stat sb;
    stat(FN, &sb);
    check("file-munmap-writeback", byte_at(FN, 1) == 'M' && byte_at(FN, PG + 1) == 'L' && sb.st_size == 2 * PG,
          sb.st_size);
}

static void round_file(void) {
    int fd = open(FN, O_RDWR);
    volatile char* m = (volatile char*)map_file(fd, 2 * PG, PROT_READ | PROT_WRITE);
    if (m) {
        m[0]++;
        pid_t p = fork();
        if (p == 0) { m[PG]++; _exit(0); }
        wait_ok(p);
        munmap((void*)m, 2 * PG);
    }
    close(fd);
}

static void round_control(void) {   // the same fork and map work with private memory
    volatile char* m = mmap(NULL, 16 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    m[0] = 1;
    pid_t p = fork();
    if (p == 0) { for (int i = 0; i < 16; i++) m[i * PG] = 7; _exit(0); }
    wait_ok(p);
    munmap((void*)m, 16 * PG);
}
// free memory used by 200 rounds, after deferred frees have had time to run
static long rounds_n_kb(void (*round)(void), int n) {
    for (int i = 0; i < 20; i++) round();
    sleep(5);
    long before = free_kb();
    for (int i = 0; i < n; i++) round();
    sleep(5);
    return before - free_kb();
}
static long rounds_kb(void (*round)(void)) { return rounds_n_kb(round, 200); }
// three batches of 200: a real leak costs every batch the same, memory that is
// only returned late shows in the first one alone
static void test_leak(const char* name, void (*round)(void)) {
    long base = rounds_kb(round_control);
    long a = rounds_kb(round), b = rounds_kb(round), c = rounds_kb(round);
    fprintf(stderr, "[shmtest] %s batches=%ld %ld %ld control=%ld kb\n", name, a, b, c, base);
    // one leaked page set per round would be 6 to 13 mb per batch, 18 to 36 in all
    if (a + b + c < 12288) { check(name, 1, a + b + c); return; }
    // free memory moves in 4 and 8 mb steps both ways (seen with a data volume), so three
    // batches can miss the limit without a leak. 1000 more rounds of a real one cost 32 mb
    // or more, the steps stay below 17.
    long d = rounds_n_kb(round, 1000);
    fprintf(stderr, "[shmtest] %s 1000 more rounds=%ld kb\n", name, d);
    check(name, d < 24576, d);
}

struct ev { int wd; uint32_t mask, cookie; char name[64]; };
static int read_events(int in, struct ev* out, int max) {
    static char buf[4096] __attribute__((aligned(8)));
    int n = 0;
    for (;;) {
        ssize_t r = read(in, buf, sizeof(buf));
        if (r <= 0) return n;
        for (ssize_t at = 0; at < r; ) {
            struct inotify_event* e = (struct inotify_event*)(buf + at);
            if (n < max) {
                out[n].wd = e->wd; out[n].mask = e->mask; out[n].cookie = e->cookie;
                snprintf(out[n].name, sizeof(out[n].name), "%s", e->len ? e->name : "");
                n++;
            }
            at += sizeof(*e) + e->len;
        }
    }
}
static int is_ev(const struct ev* e, int wd, uint32_t mask, const char* name) {
    return e->wd == wd && e->mask == mask && !strcmp(e->name, name);
}
static void touch(const char* n) { int fd = open(n, O_WRONLY | O_CREAT, 0600); if (fd >= 0) close(fd); }

#define D "/tmp/shm_ino"
static void test_inotify(void) {
    unlink(D "/a"); unlink(D "/b"); unlink(D "/c"); rmdir(D "/sub"); rmdir(D);
    mkdir(D, 0700);
    int in = inotify_init1(IN_NONBLOCK);
    check("ino-init", in >= 0, errno);
    check("ino-enoent", inotify_add_watch(in, D "/nope", IN_ALL_EVENTS) < 0 && errno == ENOENT, errno);
    int wd = inotify_add_watch(in, D, IN_CREATE);
    check("ino-wd", wd >= 1, wd);
    int wd2 = inotify_add_watch(in, D, IN_ALL_EVENTS & ~(IN_OPEN | IN_ACCESS | IN_CLOSE_NOWRITE));
    check("ino-same-wd", wd2 == wd, wd2);
    char buf[256];
    check("ino-eagain", read(in, buf, sizeof(buf)) == -1 && errno == EAGAIN, errno);

    int fd = open(D "/a", O_WRONLY | O_CREAT, 0600);
    write(fd, "hello", 5);
    close(fd);
    rename(D "/a", D "/b");
    unlink(D "/b");
    int avail = 0;
    ioctl(in, FIONREAD, &avail);
    check("ino-fionread", avail >= 6 * 16, avail);
    check("ino-small-buffer", read(in, buf, 8) == -1 && errno == EINVAL, errno);
    struct ev e[64];
    int n = read_events(in, e, 64);
    for (int i = 0; i < n; i++) fprintf(stderr, "[shmtest]   ev wd=%d mask=%x cookie=%u %s\n", e[i].wd, e[i].mask, e[i].cookie, e[i].name);
    check("ino-order", n == 6 && is_ev(&e[0], wd, IN_CREATE, "a") && is_ev(&e[1], wd, IN_MODIFY, "a") &&
          is_ev(&e[2], wd, IN_CLOSE_WRITE, "a") && is_ev(&e[3], wd, IN_MOVED_FROM, "a") &&
          is_ev(&e[4], wd, IN_MOVED_TO, "b") && is_ev(&e[5], wd, IN_DELETE, "b") &&
          e[3].cookie && e[3].cookie == e[4].cookie, n);

    mkdir(D "/sub", 0700);
    rmdir(D "/sub");
    n = read_events(in, e, 64);
    check("ino-isdir", n == 2 && is_ev(&e[0], wd, IN_CREATE | IN_ISDIR, "sub") &&
          is_ev(&e[1], wd, IN_DELETE | IN_ISDIR, "sub"), n);

    touch(D "/c");
    read_events(in, e, 64);
    check("ino-onlydir", inotify_add_watch(in, D "/c", IN_MODIFY | IN_ONLYDIR) < 0 && errno == ENOTDIR, errno);
    int in2 = inotify_init1(IN_NONBLOCK);
    int f = inotify_add_watch(in2, D "/c", IN_ATTRIB | IN_MOVE_SELF | IN_DELETE_SELF);
    chmod(D "/c", 0640);
    rename(D "/c", D "/a");
    unlink(D "/a");
    n = read_events(in2, e, 64);
    for (int i = 0; i < n; i++) fprintf(stderr, "[shmtest]   self wd=%d mask=%x\n", e[i].wd, e[i].mask);
    check("ino-self", n == 4 && is_ev(&e[0], f, IN_ATTRIB, "") && is_ev(&e[1], f, IN_MOVE_SELF, "") &&
          is_ev(&e[2], f, IN_DELETE_SELF, "") && is_ev(&e[3], f, IN_IGNORED, ""), n);
    read_events(in, e, 64);

    touch(D "/c");
    f = inotify_add_watch(in2, D "/c", IN_ATTRIB);
    inotify_add_watch(in2, D "/c", IN_MODIFY | IN_MASK_ADD | IN_ONESHOT);
    chmod(D "/c", 0600);
    chmod(D "/c", 0640);
    n = read_events(in2, e, 64);
    check("ino-mask-add-oneshot", n == 2 && is_ev(&e[0], f, IN_ATTRIB, "") && is_ev(&e[1], f, IN_IGNORED, ""), n);
    read_events(in, e, 64);
    check("ino-rm", inotify_rm_watch(in, wd) == 0, errno);
    n = read_events(in, e, 64);
    check("ino-rm-ignored", n == 1 && is_ev(&e[0], wd, IN_IGNORED, ""), n);
    check("ino-rm-twice", inotify_rm_watch(in, wd) < 0 && errno == EINVAL, errno);
    unlink(D "/c");

    // queue overflow
    wd = inotify_add_watch(in, D, IN_CREATE | IN_DELETE);
    for (int i = 0; i < 700; i++) { touch(D "/a"); unlink(D "/a"); }
    int total = 0, over = 0;
    while ((n = (int)read(in, buf, sizeof(buf))) > 0)
        for (int at = 0; at < n; ) {
            struct inotify_event* x = (struct inotify_event*)(buf + at);
            total++;
            if ((x->mask & IN_Q_OVERFLOW) && x->wd == -1) over++;
            at += sizeof(*x) + x->len;
        }
    check("ino-overflow", over == 1 && total < 1400, total);

    // poll and epoll wake, timed from the change to the return
    volatile long* stamp = (volatile long*)anon(PG);
    pid_t p = fork();
    if (p == 0) { usleep(300000); *stamp = now_us(); touch(D "/a"); _exit(0); }
    struct pollfd pf = { in, POLLIN, 0 };
    int pr = poll(&pf, 1, 5000);
    long lat = now_us() - *stamp;
    wait_ok(p);
    check("ino-poll-wake-us", pr == 1 && *stamp && lat >= 0 && lat < 100000, lat);
    read_events(in, e, 64);
    int ep = epoll_create1(0);
    struct epoll_event ee = { .events = EPOLLIN, .data.fd = in }, got;
    epoll_ctl(ep, EPOLL_CTL_ADD, in, &ee);
    check("ino-epoll-quiet", epoll_wait(ep, &got, 1, 100) == 0, 0);
    *stamp = 0;
    p = fork();
    if (p == 0) { usleep(300000); *stamp = now_us(); unlink(D "/a"); _exit(0); }
    pr = epoll_wait(ep, &got, 1, 5000);
    lat = now_us() - *stamp;
    wait_ok(p);
    check("ino-epoll-wake-us", pr == 1 && *stamp && lat >= 0 && lat < 100000, lat);
    read_events(in, e, 64);
    close(ep);

    // a blocking read sleeps until there is something
    int bin = inotify_init();
    inotify_add_watch(bin, D, IN_CREATE);
    p = fork();
    if (p == 0) {
        ssize_t r = read(bin, buf, sizeof(buf));
        struct inotify_event* x = (struct inotify_event*)buf;
        _exit(r > 0 && x->mask == IN_CREATE && !strcmp(x->name, "late") ? 0 : 1);
    }
    sleep(2);
    int st = 0;
    int early = waitpid(p, &st, WNOHANG);
    check("ino-blocking-read-sleeps", early == 0, early);
    touch(D "/late");
    struct rusage ru;
    st = -1;
    for (int i = 0; i < 300 && wait4(p, &st, WNOHANG, &ru) != p; i++) usleep(10000);
    if (st == -1) { kill(p, SIGKILL); wait4(p, &st, 0, &ru); st = -1; }
    long cpu = (ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000000L + ru.ru_utime.tv_usec + ru.ru_stime.tv_usec;
    check("ino-blocking-read-wakes", WIFEXITED(st) && WEXITSTATUS(st) == 0, st);
    check("ino-blocking-read-cpu-us", cpu < 500000, cpu);
    unlink(D "/late");
    close(bin);
    close(in);
    close(in2);
    // instances and watches are freed on close and exit
    int ok = 1;
    for (int i = 0; i < 200; i++) {
        int k = inotify_init1(0);
        if (k < 0 || inotify_add_watch(k, D, IN_CREATE) < 0) { ok = 0; break; }
        close(k);
    }
    for (int i = 0; i < 50 && ok; i++) {
        p = fork();
        if (p == 0) _exit(inotify_init1(0) >= 0 ? 0 : 1);
        ok = wait_ok(p);
    }
    check("ino-reuse", ok, errno);
    rmdir(D);
}

// kurono.shmtest=N: repeat only the fork and wait rounds N times
static void loop_rounds(int rounds) {
    volatile char* m = anon(8 * PG);
    int ok = m != NULL;
    for (int r = 1; ok && r <= rounds; r++) {
        pid_t kids[64];
        int n = 0;
        for (int i = 0; i < 64; i++) {
            pid_t p = fork();
            if (p == 0) {
                if (m) m[(i & 7) * PG] = (char)(i + 1);
                _exit(0);
            }
            if (p > 0) kids[n++] = p;
        }
        for (int i = 0; i < n && ok; i++) if (!wait_ok(kids[i])) ok = 0;
        for (int i = 0; i < 8 && ok; i++) {
            pid_t p = fork();
            if (p == 0) _exit(i);
            int st = -1;
            if (p <= 0 || waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st) != i) ok = 0;
        }
        if ((r % 10) == 0) fprintf(stderr, "[shmtest] loop round %d/%d\n", r, rounds);
    }
    if (m) munmap((void*)m, 8 * PG);
    fprintf(stderr, "[shmtest] loop done rounds=%d\n", rounds);
    check("loop-rounds", ok, rounds);
}
int main(int argc, char** argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 1;
    alarm(rounds > 1 ? 0 : 280);
    fprintf(stderr, "[shmtest] start rounds=%d\n", rounds);
    if (rounds > 1) {
        loop_rounds(rounds);
    } else {
        test_anon();
        test_leak("anon-no-leak-kb", round_anon);
        test_file();
        test_leak("file-no-leak-kb", round_file);
        test_inotify();
    }
    unlink(FN);
    unlink("/tmp/shm_file2");
    if (g_fail) fprintf(stderr, "SHMTEST: FAIL %s (%d checks)\n", g_first, g_fail);
    else fprintf(stderr, "SHMTEST: PASS\n");
    return g_fail != 0;
}

// end of file.

// soakw is the guest's half of the soak test (tools/ktest/soak.py). It does what programs do,
// back to back, and checks every result itself: memory against patterns, files against
// checksums, children against what they must say.
//   soakw ctl IP PORT           runs the lines the soak sends, output to /dev/kmsg
//   soakw agent ROUNDS SEED     a stand-in for claude code: the same maps, threads, jit pages,
//                               forks, pipes and files
//   soakw spawn N SEED          forks and execs only, as fast as they go
//   soakw write DIR MB SEED     files with checksums; soakw check DIR   reads them back
//   soakw hog mem MB | sock N | proc N | fd N | map N    holds things until it is killed:
//                                                        the machine near its edge
//   soakw stat                  one line of numbers for the leak count
//   soakw timers SECS           sleeps, polls and timerfds of many lengths: none early, none lost
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
extern char** environ;
typedef uint64_t u64; typedef uint32_t u32; typedef uint8_t u8;
#define PG 4096ul

static int kfd = -1;
static void say(const char* f, ...) {      // one write per line: other lines never land inside it
    char b[900]; va_list a; va_start(a, f);
    int n = snprintf(b, sizeof b, "soakw "); n += vsnprintf(b + n, sizeof b - n - 2, f, a); va_end(a);
    if (n > (int)sizeof b - 2) n = sizeof b - 2;
    b[n++] = '\n';
    if (kfd < 0) kfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (write(kfd < 0 ? 1 : kfd, b, n) < 0) {}
}
static atomic_int fails;
#define FAIL(...) do { if (atomic_fetch_add(&fails, 1) < 6) say("FAIL " __VA_ARGS__); } while (0)
static u64 us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000ull + t.tv_nsec / 1000; }
static u32 rnd(u64* s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return (u32)(*s >> 16); }
static u64 mix(u64 x) { x += 0x9E3779B97F4A7C15ull; x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull; x = (x ^ (x >> 27)) * 0x94D049BB133111EBull; return x ^ (x >> 31); }

// ---- memory: every page holds words made from its address and its owner's tag
static void fill(u8* p, u64 len, u64 tag) { for (u64 o = 0; o < len; o += 512) *(u64*)(p + o) = mix((u64)(p + o) ^ tag); }
static int holds(u8* p, u64 len, u64 tag, const char* what) {
    for (u64 o = 0; o < len; o += 512) if (*(u64*)(p + o) != mix((u64)(p + o) ^ tag)) {
        FAIL("%s: %p+0x%lx is %016lx, wanted %016lx", what, p, o, *(u64*)(p + o), mix((u64)(p + o) ^ tag)); return 0; }
    return 1;
}
static int zero(u8* p, u64 len, const char* what) {
    for (u64 o = 0; o < len; o += 64) if (*(u64*)(p + o)) { FAIL("%s: %p+0x%lx is not zero: %016lx", what, p, o, *(u64*)(p + o)); return 0; }
    return 1;
}
typedef struct { u8* p; u64 len, tag; int kind; } Slot;          // kind 0 free, 1 written, 2 reserved, 3 given back
typedef struct { u64 seed; int id, rounds; Slot s[24]; u8* cage; u64 cagelen; atomic_ulong ops, at; const char* doing; } Th;
static Th th[16]; static int nth;

static void memops(Th* t, int n) {
    while (n--) {
        t->ops++; t->at = us();
        Slot* s = &t->s[rnd(&t->seed) % 24];
        u32 r = rnd(&t->seed);
        if (!s->kind) {
            s->len = PG * (1 + (r % 8 ? r % 64 : r % 1500)); s->tag = r;
            t->doing = "mmap";
            if (r & 0x10000) {                                   // a piece of the big reservation, like jsc's cage
                u64 off = (mix(r) % (t->cagelen / PG - 2048)) * PG;
                for (int i = 0; i < 24; i++) if (t->s[i].kind && t->s[i].p < t->cage + off + s->len && t->s[i].p + t->s[i].len > t->cage + off) goto next;
                s->p = t->cage + off;
                if (r & 0x20000) { if (mprotect(s->p, s->len, PROT_READ | PROT_WRITE)) { FAIL("mprotect of the cage: %d", errno); goto next; } }
                else if (mmap(s->p, s->len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != s->p) { FAIL("mmap fixed: %d", errno); goto next; }
            } else if ((s->p = mmap(0, s->len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)) == MAP_FAILED) { if (errno != ENOMEM) FAIL("mmap: %d", errno); goto next; }
            zero(s->p, s->len, "new memory"); fill(s->p, s->len, s->tag); s->kind = 1;
        } else if (s->kind == 1) {
            holds(s->p, s->len, s->tag, "memory");
            switch (r % 6) {
            case 0: t->doing = "madvise"; madvise(s->p, s->len, MADV_DONTNEED); zero(s->p, s->len, "after dontneed"); fill(s->p, s->len, ++s->tag); break;
            case 1: t->doing = "mprotect"; mprotect(s->p, s->len, PROT_READ); holds(s->p, s->len, s->tag, "read only"); mprotect(s->p, s->len, PROT_READ | PROT_WRITE); break;
            case 2: if (s->p < t->cage || s->p >= t->cage + t->cagelen) {
                u8* q; t->doing = "mremap"; q = mremap(s->p, s->len, s->len + 8 * PG, MREMAP_MAYMOVE);
                if (q != MAP_FAILED) {
                    for (u64 o = 0; o < s->len; o += 512) if (*(u64*)(q + o) != mix((u64)(s->p + o) ^ s->tag)) { FAIL("mremap lost 0x%lx of %p", o, s->p); break; }
                    zero(q + s->len, 8 * PG, "grown by mremap"); s->p = q; s->len += 8 * PG; fill(q, s->len, s->tag); }
                break; } // fall through
            default:
                t->doing = "munmap";
                if (s->p >= t->cage && s->p < t->cage + t->cagelen) {
                    if (mmap(s->p, s->len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) != s->p) FAIL("back to none: %d", errno);
                } else if (r % 6 == 3 && s->len > 4 * PG) {      // the middle first, the ends must stay
                    munmap(s->p + PG, s->len - 2 * PG); holds(s->p, PG, s->tag, "head"); holds(s->p + s->len - PG, PG, s->tag, "tail");
                    munmap(s->p, PG); munmap(s->p + s->len - PG, PG);
                } else munmap(s->p, s->len);
                s->kind = 0;
            }
        }
    next:;
    }
}

// ---- code pages written, made executable, run: a jit
static void jit(Th* t) {
    t->doing = "jit";
    u64 len = PG * (1 + rnd(&t->seed) % 8);
    u8* p = mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return;
    for (int i = 0; i < 4; i++) {
        u32 v = rnd(&t->seed); u64 o = (rnd(&t->seed) % (len / 16)) * 16;
        if (i) mprotect(p, len, PROT_READ | PROT_WRITE);
        p[o] = 0xB8; memcpy(p + o + 1, &v, 4); p[o + 5] = 0xC3;
        mprotect(p, len, PROT_READ | PROT_EXEC);
        u32 g = ((u32(*)(void))(p + o))();
        if (g != v) FAIL("jit page gave %08x, wanted %08x", g, v);
    }
    munmap(p, len);
}

// ---- children
static char self[256];
static int child_says(char* const av[], const char* want, int way) {
    int p[2]; pid_t pid = -1; char b[4096]; int n = 0, r, st = -1;
    if (pipe2(p, O_CLOEXEC)) { FAIL("pipe: %d", errno); return 0; }
    if (way == 0) {
        posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa); posix_spawn_file_actions_adddup2(&fa, p[1], 1);
        r = posix_spawn(&pid, av[0], &fa, 0, av, environ); posix_spawn_file_actions_destroy(&fa);
        if (r) { if (r != EAGAIN && r != ENOMEM) FAIL("spawn %s: %d", av[0], r); close(p[0]); close(p[1]); return 0; }
    } else {
        pid = way == 1 ? fork() : vfork();
        if (!pid) { dup2(p[1], 1); execve(av[0], av, environ); _exit(127); }
        if (pid < 0) { if (errno != EAGAIN && errno != ENOMEM) FAIL("fork: %d", errno); close(p[0]); close(p[1]); return 0; }
    }
    close(p[1]);
    while (n < (int)sizeof b - 1 && ((r = read(p[0], b + n, sizeof b - 1 - n)) > 0 || (r < 0 && errno == EINTR))) if (r > 0) n += r;
    b[n] = 0; close(p[0]);
    while ((r = waitpid(pid, &st, 0)) < 0 && errno == EINTR) {}
    if (r != pid) FAIL("waitpid %d gave %d, %d", pid, r, errno);
    else if (st || (want && strcmp(b, want))) {
        const int code = (st >> 8) & 0xff;      // a child whose exec was refused (ENOMEM/EAGAIN under a hog) is not a wrong result
        if (!b[0] && !(st & 0x7f) && (code == 126 || code == 127)) return 0;
        FAIL("child %s %s (way %d) ended %x and said '%.80s', wanted '%.80s'", av[0], av[1] ? av[1] : "", way, st, b, want ? want : "");
    }
    return 1;
}
static u8* cow; static u64 cowlen = 64 * PG;
static void children(Th* t) {
    u32 r = rnd(&t->seed); char a[32], b[64];
    t->doing = "children";
    snprintf(a, sizeof a, "%u", r);
    snprintf(b, sizeof b, "%u %016lx\n", r, mix(r));
    switch (r % 5) {
    case 0: case 1: case 2: { char* av[] = { self, "say", a, 0 }; child_says(av, b, r % 3); break; }
    case 3: { char* av[] = { "/bin/sh", "-c", "echo a b c | tr a-z A-Z | cat", 0 }; child_says(av, "A B C\n", 0); break; }
    case 4: {                                                    // the child sees our memory, its writes stay its own
        pid_t pid = fork(); int st = 0;
        if (!pid) { int bad = 0; for (u64 o = 0; o < cowlen; o += 512) if (*(u64*)(cow + o) != mix((u64)(cow + o) ^ 77)) bad = 1; fill(cow, cowlen, r);
            for (u64 o = 0; o < cowlen; o += 512) if (*(u64*)(cow + o) != mix((u64)(cow + o) ^ r)) bad |= 2; _exit(bad); }
        if (pid < 0) break;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        if (st) FAIL("forked child saw wrong memory: %x", st);
        holds(cow, cowlen, 77, "parent's copy"); break; }
    }
}

// ---- files, sockets, wakes
static void files(Th* t) {
    char a[96], b[96]; u8 w[8192], g[8192]; u32 r = rnd(&t->seed);
    t->doing = "files";
    snprintf(a, sizeof a, "/tmp/sk.%d.%d.new", getpid(), t->id); snprintf(b, sizeof b, "/tmp/sk.%d.%d", getpid(), t->id);
    u32 n = 1 + r % sizeof w; for (u32 i = 0; i < n; i++) w[i] = mix(r + i / 8) >> (i % 8 * 8);
    int f = open(a, O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0644);
    if (f < 0) { if (errno != ENOSPC && errno != EMFILE) FAIL("open %s: %d", a, errno); return; }
    if (write(f, w, n) != (int)n) { close(f); unlink(a); return; }
    if (rename(a, b)) FAIL("rename: %d", errno);
    int g2 = open(b, O_RDONLY | O_CLOEXEC); int k = g2 < 0 ? -1 : (int)read(g2, g, sizeof g);
    if (k != (int)n || memcmp(w, g, n)) FAIL("file came back wrong: %d of %u bytes", k, n);
    if (g2 >= 0) { u8* m = mmap(0, n, PROT_READ, MAP_PRIVATE, g2, 0); if (m != MAP_FAILED) { if (memcmp(m, w, n)) FAIL("mapped file differs"); munmap(m, n); } close(g2); }
    close(f); if (unlink(b)) FAIL("unlink: %d", errno);
}
static void sockets(Th* t) {
    t->doing = "sockets";
    int s[2], e = epoll_create1(EPOLL_CLOEXEC), v = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK); u64 one = 1;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, s)) { if (e >= 0) close(e); if (v >= 0) close(v); return; }
    if (e >= 0 && v >= 0) {
        struct epoll_event ev = { EPOLLIN, { .fd = s[0] } }, ou[4]; epoll_ctl(e, EPOLL_CTL_ADD, s[0], &ev); ev.data.fd = v; epoll_ctl(e, EPOLL_CTL_ADD, v, &ev);
        u32 r = rnd(&t->seed), g = 0;
        if (write(s[1], &r, 4) != 4) FAIL("socket write %d", errno);
        if (write(v, &one, 8) != 8) FAIL("eventfd write %d", errno);
        int n = epoll_wait(e, ou, 4, 5000);
        if (n < 1) FAIL("epoll gave %d with data waiting", n);
        if (read(s[0], &g, 4) != 4 || g != r) FAIL("socket gave %08x, wanted %08x", g, r);
    }
    close(s[0]); close(s[1]); if (e >= 0) close(e); if (v >= 0) close(v);
}
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t cv = PTHREAD_COND_INITIALIZER; static u64 box, boxn; static atomic_int over;
static atomic_ulong sigs;
static void onsig(int s) { (void)s; sigs++; }
static void wakes(Th* t) {
    t->doing = "wakes";
    for (int i = 0; i < 20; i++) { pthread_mutex_lock(&mu); box++; boxn++; pthread_cond_signal(&cv); pthread_mutex_unlock(&mu); }
    for (int i = 0; i < nth; i++) if (rnd(&t->seed) % 8 == 0) kill(getpid(), SIGUSR1);
    // floating point across switches and signals
    double x = 1.0 + (rnd(&t->seed) & 255); volatile double y = x; for (int i = 0; i < 3000; i++) { x = x * 1.0000001; y = y * 1.0000001; }
    if (x != y) FAIL("floating point: %f %f", x, (double)y);
}
static void* eater(void* a) { u64 n = 0; pthread_mutex_lock(&mu); while (!over || box) { while (!box && !over) pthread_cond_wait(&cv, &mu); if (box) { box--; n++; } } pthread_mutex_unlock(&mu); return (void*)n; }
static void* work(void* a) {
    Th* t = a;
    t->cagelen = 1ul << 32;
    u8* raw = mmap(0, t->cagelen * 2, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (raw == MAP_FAILED) { FAIL("no reservation of 8 gb: %d", errno); return 0; }
    t->cage = (u8*)(((u64)raw + t->cagelen - 1) & ~(t->cagelen - 1));                  // aligned, the ends given back
    if (t->cage > raw) munmap(raw, t->cage - raw);
    munmap(t->cage + t->cagelen, raw + t->cagelen * 2 - (t->cage + t->cagelen));
    for (int i = 0; i < t->rounds; i++) {
        memops(t, 12);
        switch (rnd(&t->seed) % 5) { case 0: jit(t); break; case 1: children(t); break; case 2: files(t); break; case 3: sockets(t); break; default: wakes(t); }
        t->at = us();
    }
    for (int i = 0; i < 24; i++) if (t->s[i].kind == 1) holds(t->s[i].p, t->s[i].len, t->s[i].tag, "at the end");
    munmap(t->cage, t->cagelen); t->at = 0;
    return 0;
}
static void* watch(void* a) {       // a thread that stands still says where
    u64 t0 = us(); (void)a;
    while (!over) { usleep(200000); for (int i = 0; i < nth; i++) { u64 at = th[i].at, n = us();
        if (at && n > at + 15000000) { say("STILL thread %d in %s for %lu ms, %lu ops, %lu s in", i, th[i].doing, (n - at) / 1000, (u64)th[i].ops, (n - t0) / 1000000); th[i].at = n; } } }
    return 0;
}
static int agent(int rounds, u64 seed) {
    pthread_t p[16], e, w; void* got; u64 t0 = us(), ops = 0;
    signal(SIGUSR1, onsig);
    nth = 4 + mix(seed) % 5;
    // the image of a big program: read here and there, and one file mapped over
    cow = mmap(0, cowlen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); fill(cow, cowlen, 77);
    if (mix(seed) & 1) { u8* low = mmap((void*)(PG * (1 + mix(seed + 1) % 64)), PG * 4, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0); if (low != MAP_FAILED) munmap(low, PG * 4); }
    pthread_create(&e, 0, eater, 0); 
    for (int i = 0; i < nth; i++) { th[i].seed = mix(seed * 31 + i) | 1; th[i].id = i; th[i].rounds = rounds; th[i].at = us(); pthread_create(&p[i], 0, work, &th[i]); }
    pthread_create(&w, 0, watch, 0);
    for (int i = 0; i < nth; i++) { pthread_join(p[i], 0); ops += th[i].ops; }
    pthread_mutex_lock(&mu); over = 1; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu);
    pthread_join(e, &got); pthread_join(w, 0);
    if ((u64)got != boxn) FAIL("wakes: %lu sent, %lu eaten", boxn, (u64)got);
    say("agent %s seed=%lu threads=%d ops=%lu ms=%lu", fails ? "BAD" : "ok", seed, nth, ops, (us() - t0) / 1000);
    return fails != 0;
}
static int spawns(int n, u64 seed) {
    u64 t0 = us(), worst = 0; int i, done = 0;
    for (i = 0; i < n && fails < 5; i++) {
        u64 a = us(); u32 r = rnd(&seed); char x[32], y[64];
        snprintf(x, sizeof x, "%u", r); snprintf(y, sizeof y, "%u %016lx\n", r, mix(r)); char* av[] = { self, "say", x, 0 };
        done += child_says(av, y, i % 3); a = us() - a; if (a > worst) worst = a;
    }
    say("spawn %s n=%d of %d ms=%lu worst_ms=%lu", fails ? "BAD" : "ok", done, n, (us() - t0) / 1000, worst / 1000);
    return fails != 0;
}

// ---- files that stay
static u64 filesum(const char* p, u64* len) {
    static u8 b[65536]; u64 h = 1469598103934665603ull, n = 0; int r, f = open(p, O_RDONLY); if (f < 0) { *len = ~0ull; return 0; }
    while ((r = read(f, b, sizeof b)) > 0) { for (int i = 0; i < r; i++) h = (h ^ b[i]) * 1099511628211ull; n += r; }
    close(f); *len = r < 0 ? ~0ull : n; return h;
}
static int writes(const char* d, int mb, u64 seed) {
    static u8 b[65536]; char p[300], q[300]; mkdir(d, 0755); u64 left = (u64)mb << 20; int n = 0;
    while (left) {
        u32 r = rnd(&seed); u64 len = r % 5 ? 1 + r % 60000 : 1 + r % (8 << 20); if (len > left) len = left; left -= len;
        snprintf(q, sizeof q, "%s/.new", d); int f = open(q, O_CREAT | O_TRUNC | O_WRONLY, 0644); if (f < 0) { say("write open %d", errno); return 1; }
        u64 h = 1469598103934665603ull, o = 0; int e = 0;
        while (o < len) { u32 k = len - o > sizeof b ? sizeof b : len - o; u64 v = 0; for (u32 i = 0; i < k; i++) { if (!(i & 7)) v = mix(r + o + i); b[i] = v >> (i % 8 * 8); h = (h ^ b[i]) * 1099511628211ull; }
            if (write(f, b, k) != (int)k) { e = errno ? errno : 5; break; } o += k; }
        if (close(f) && !e) e = errno;
        if (e) { unlink(q); say("write stopped: %d after %d files", e, n); break; }
        snprintf(p, sizeof p, "%s/f%04d.%016lx.%lu", d, n, h, len); if (rename(q, p)) { FAIL("rename %s: %d", p, errno); break; } n++;      // the name says what must be inside
    }
    sync(); say("write %s files=%d mb=%d", fails ? "BAD" : "ok", n, mb); return 0;
}
static int checks(const char* d) {
    DIR* o = opendir(d); struct dirent* e; int n = 0; u64 h, len, g, k; char p[600];
    if (!o) { say("check ok files=0"); return 0; }
    while ((e = readdir(o))) if (sscanf(e->d_name, "f%*d.%lx.%lu", &h, &len) == 2) {
        snprintf(p, sizeof p, "%s/%s", d, e->d_name); g = filesum(p, &k); n++; if (g != h || k != len) FAIL("%s holds %lu bytes sum %016lx", p, k, g); }
    closedir(o); say("check %s files=%d", fails ? "BAD" : "ok", n); return fails != 0;
}

// ---- near the edge
static int hog(const char* w, int n) {
    int got = 0; struct rlimit l = { 65536, 65536 }; setrlimit(RLIMIT_NOFILE, &l);
    if (!strcmp(w, "mem")) { for (; got < n; got++) { u8* p = mmap(0, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (p == MAP_FAILED) break; fill(p, 1 << 20, 5); } }
    else if (!strcmp(w, "map")) { for (; got < n; got++) if (mmap(0, PG * 2, got & 1 ? PROT_READ : PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED) break; }
    else if (!strcmp(w, "fd")) { for (; got < n; got++) if (open("/dev/null", O_RDONLY) < 0) break; }
    else if (!strcmp(w, "disk")) {      // fill the store until it says no: a write that fails must not take a save with it
        static u8 b[65536]; char p[128]; mkdir("/home/user/soak/hogdisk", 0755);
        for (; got < n; got++) {
            snprintf(p, sizeof p, "/home/user/soak/hogdisk/f%05d", got);
            int f = open(p, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644); if (f < 0) break;
            u64 left = 1u << 20; int bad = 0;
            while (left) { u32 k = left > sizeof b ? sizeof b : (u32)left; if (write(f, b, k) != (int)k) { bad = 1; break; } left -= k; }
            close(f); if (bad) { unlink(p); break; }
        }
        say("hog disk has %d MB of %d (%d)", got, n, errno);
    }
    else for (; got < n; got++) { int isp = !strcmp(w, "proc"); int left = n - got;      // sockets: 200 for each process
        pid_t c = fork(); if (c < 0) break;
        if (!c) { prctl(PR_SET_PDEATHSIG, SIGKILL); if (!isp) for (int i = 0; i < 100 && i * 2 < left; i++) { int s[2]; if (socketpair(AF_UNIX, SOCK_STREAM, 0, s)) break; } pause(); _exit(0); }
        if (!isp) got += 199; }
    if (strcmp(w, "disk")) say("hog %s has %d of %d (%d)", w, got, n, errno); for (;;) pause();
}

// ---- time
static int timers(int secs, u64 seed) {
    u64 end = us() + secs * 1000000ull, worst = 0; int n = 0, k, pid[12];
    for (k = 0; k < 12; k++) if (!(pid[k] = fork())) {
        u64 w = 0; int c = 0; seed = mix(seed + k) | 1;
        while (us() < end) {
            u32 r = rnd(&seed); u64 want = r % 10 ? 1000 + r % 300000 : 1000000 + r % (secs > 60 ? 40000000 : 3000000), a = us(); struct timespec ts = { want / 1000000, want % 1000000 * 1000 };
            if (k % 4 == 0) nanosleep(&ts, 0); else if (k % 4 == 1) { struct pollfd z = { -1, 0, 0 }; want = want / 1000 * 1000; poll(&z, 1, want / 1000); }
            else if (k % 4 == 2) { int f = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC); struct itimerspec it = { { 0, 0 }, ts }; u64 x; timerfd_settime(f, 0, &it, 0); if (read(f, &x, 8) != 8) FAIL("timerfd %d", errno); close(f); }
            else { int e = epoll_create1(EPOLL_CLOEXEC); struct epoll_event o; want = want / 1000 * 1000; epoll_wait(e, &o, 1, want / 1000); close(e); }
            u64 g = us() - a; c++; if (g + 1000 < want) FAIL("timer way %d ended after %lu us of %lu", k % 4, g, want); if (g > want && g - want > w) w = g - want;
        }
        say("timers way=%d n=%d late_ms=%lu", k % 4, c, w / 1000); _exit(fails != 0);
    }
    for (k = 0; k < 12; k++) { int st = 0; waitpid(pid[k], &st, 0); if (st) n++; }
    (void)worst; say("timers %s", n ? "BAD" : "ok"); return n;
}
static long field(const char* f, const char* k) { static char b[8192]; int h = open(f, O_RDONLY), n = h < 0 ? 0 : (int)read(h, b, sizeof b - 1); if (h >= 0) close(h); b[n > 0 ? n : 0] = 0; char* p = strstr(b, k); return p ? atol(p + strlen(k)) : -1; }
static int stat_(void) {
    int procs = 0; long pte = 0, handles = 0; DIR* d = opendir("/proc"); struct dirent* e;
    while (d && (e = readdir(d))) if (e->d_name[0] >= '0' && e->d_name[0] <= '9') {
        procs++;
        char p[64]; snprintf(p, sizeof p, "/proc/%s/status", e->d_name);
        int h = open(p, O_RDONLY | O_CLOEXEC); if (h >= 0) {
            char b[2048]; int n = (int)read(h, b, sizeof b - 1); close(h);
            if (n > 0) { b[n] = 0; char* q = strstr(b, "VmPTE:"); if (q) pte += atol(q + 6); }
        }
        snprintf(p, sizeof p, "/proc/%s/fd", e->d_name);
        DIR* fd = opendir(p);
        if (fd) { struct dirent* f; while ((f = readdir(fd))) if (f->d_name[0] != '.') handles++; closedir(fd); }
    }
    if (d) closedir(d);
    say("stat free=%ld avail=%ld slab=%ld pt=%ld handles=%ld cached=%ld procs=%d up=%lu", field("/proc/meminfo", "MemFree:"),
        field("/proc/meminfo", "MemAvailable:"), field("/proc/meminfo", "Slab:"), pte, handles,
        field("/proc/meminfo", "\nCached:"), procs, us() / 1000000);
    return 0;
}

// ---- lines from the soak. one connection stays open; when the network was cut it comes again
static void ctl(const char* ip, int port) {
    signal(SIGCHLD, SIG_IGN); signal(SIGPIPE, SIG_IGN); setsid();
    for (u64 got = 0;;) {
        struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = inet_addr(ip) }; char b[4096]; int n = 0, r;
        int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (s >= 0 && !connect(s, (void*)&a, sizeof a)) {
            n = snprintf(b, sizeof b, "GET /ctl?from=%lu HTTP/1.0\r\n\r\n", got); if (write(s, b, n) != n) {} n = 0; int head = 1;
            for (;;) {
                struct pollfd p = { s, POLLIN, 0 }; if (poll(&p, 1, 20000) <= 0) break;       // the soak says something every 5 s
                if ((r = read(s, b + n, sizeof b - 1 - n)) <= 0) break; n += r; b[n] = 0;
                char* l; while ((l = strchr(b, '\n'))) { *l = 0; if (l > b && l[-1] == '\r') l[-1] = 0;
                    if (head) { if (!b[0]) head = 0; }
                    else if (b[0]) { char* c = strchr(b, ' '); u64 nr = strtoull(b, 0, 10); if (c && nr > got) { got = nr; say("got %lu", nr);
                        pid_t k = fork(); if (!k) { signal(SIGCHLD, SIG_DFL); setsid(); int z = open("/dev/null", O_RDWR); dup2(z, 0); dup2(z, 1); dup2(z, 2); execl("/bin/sh", "sh", "-c", c + 1, (char*)0); _exit(127); } if (k < 0) say("FAIL ctl fork %d", errno); } }
                    n -= l + 1 - b; memmove(b, l + 1, n + 1); }
                if (n > (int)sizeof b - 2) n = 0;
            }
        }
        if (s >= 0) close(s); usleep(500000);
    }
}
int main(int c, char** v) {
    if (readlink("/proc/self/exe", self, sizeof self - 1) <= 0 || self[0] != '/') snprintf(self, sizeof self, "%s", v[0]);
    const char* m = c > 1 ? v[1] : ""; int n = c > 2 ? atoi(v[2]) : 0; u64 seed = c > 3 ? strtoull(v[3], 0, 10) : 1;
    if (!strcmp(m, "say")) { u32 r = strtoul(v[2], 0, 10); printf("%u %016lx\n", r, mix(r)); return 0; }
    if (!strcmp(m, "log")) {                       // every line of stdin on its own in the log, marked @N@
        static char b[700]; int k = open("/dev/kmsg", O_WRONLY), h = snprintf(b, sizeof b, "@%d@", n), z; FILE* f = stdin;
        while (fgets(b + h, 380, f)) { z = strlen(b); if (b[z - 1] != '\n') b[z++] = '\n'; if (write(k, b, z) < 0) {} }
        z = snprintf(b, sizeof b, "@%d-end\n", n); if (write(k, b, z) < 0) {} return 0; }
    if (!strcmp(m, "ctl")) { if (fork()) return 0; ctl(v[2], atoi(v[3])); }
    if (!strcmp(m, "agent")) return agent(n, seed);
    if (!strcmp(m, "spawn")) return spawns(n, mix(seed) | 1);
    if (!strcmp(m, "write")) return writes(v[2], atoi(v[3]), mix(atoi(v[4])) | 1);
    if (!strcmp(m, "check")) return checks(v[2]);
    if (!strcmp(m, "hog")) return hog(v[2], atoi(v[3]));
    if (!strcmp(m, "stat")) return stat_();
    if (!strcmp(m, "timers")) return timers(n, seed);
    fprintf(stderr, "soakw: see the top of soakw.c\n"); return 2;
}

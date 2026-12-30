// every system call, the private ones and the old int 0x80 door included, with a bad value in each argument:
// null, not mapped, the last byte of a page, no access, read only, kernel addresses, huge numbers, and good
// pointers to pages full of such values (iovecs, message headers, argument lists). an error or a dead child
// is right, a kernel that stops is not. t_badptr.py runs it in a VM and also compares a kernel page.
//   musl-gcc -O1 -static -o badptr badptr.c && ./badptr [first [last [gate [thin]]]]     gate 0 syscall, 1 int 0x80, 2 all, 3 rows by index
//   gate 4: all of them with pointers to memory that another thread takes away and gives back all the time, 5 its rows
//   thin N: of the patterns with an open file only every Nth, another one for every call
// ONLY IN A VM.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef uint64_t u64;
typedef long L;
#define PG 4096ul
#define VICTIM 0x5000ul                 // a page of the kernel's low memory nobody writes; the test compares it

static L sc64(L n, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) {
    L r; register u64 r10 __asm__("r10") = d; register u64 r8 __asm__("r8") = e; register u64 r9 __asm__("r9") = f;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return r;
}
static L sc32(L n, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) {
    (void)f; L r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(n), "b"(a), "c"(b), "d"(c), "S"(d), "D"(e) : "r8", "r9", "r10", "r11", "memory");
    return r;
}

struct share { volatile int at, hang; volatile unsigned done, ok, died; };
static struct share* S;
static char *buf, *edge, *none, *ro, *path, *lenp;     // good memory, and the bad kinds
static u64* nest;                                      // NN pages of bad values
enum { SCALARS = 17, KINDS = 7, NN = KINDS * 2, NV = SCALARS + NN };
static u64 sv[SCALARS], kind[KINDS];
static int fds[24], nfd, kmsg = -1;

static void say(const char* s) { if (write(kmsg >= 0 ? kmsg : 1, s, strlen(s)) < 0) {} }

static void setup(void) {
    char* m = mmap(0, 64 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    buf = m; memset(buf, 0, 8 * PG);
    path = m + 9 * PG; lenp = m + 10 * PG;
    edge = m + 12 * PG - 1; *edge = 'x'; munmap(m + 12 * PG, PG);
    none = m + 14 * PG; mprotect(none, PG, PROT_NONE);
    ro = m + 16 * PG; memset(ro, 0, PG); mprotect(ro, PG, PROT_READ);
    nest = (u64*)(m + 20 * PG);
    const u64 s[SCALARS] = { 0, 1, (u64)edge, (u64)none, (u64)ro, 0x500000000000ull, VICTIM, 0x100000ull, 0x14001000ull,
        0x800000000000ull, 0xffffa00000000000ull + VICTIM, 0xffffffff80000000ull, ~0ull, 0x7fffffffull, 0x80000000ull, 0x100000003ull, 1ull << 40 };
    memcpy(sv, s, sizeof s);
    const u64 k[KINDS] = { 0x500000000000ull, VICTIM, 0x14001000ull, 0xffffa00000000000ull + VICTIM, 0x800000000000ull, (u64)none, ~0ull };
    memcpy(kind, k, sizeof k);
}
static void fill(int i) {
    u64* p = nest + i * 512;
    for (int q = 0; q < 512; q += 2) { p[q] = kind[i / 2]; p[q + 1] = (i & 1) ? 64 : kind[i / 2]; }
}
static u64 val(int v) { if (v < SCALARS) return sv[v]; fill(v - SCALARS); return (u64)(nest + (v - SCALARS) * 512); }

static void hello(int fd) { if (write(fd, "hello", 5) < 0) {} }
static void open_all(void) {
    int p[2]; nfd = 0;
    mkdir("/tmp/bp", 0777);
    fds[nfd++] = open("/tmp/bp/f", O_RDWR | O_CREAT, 0666);
    if (write(fds[0], buf, 4096) < 0) {}
    lseek(fds[0], 0, 0);
    if (!socketpair(AF_UNIX, SOCK_STREAM, 0, p)) { fds[nfd++] = p[0]; hello(p[1]); }
    if (!socketpair(AF_UNIX, SOCK_DGRAM, 0, p)) { fds[nfd++] = p[0]; hello(p[1]); }
    if (!pipe(p)) { fds[nfd++] = p[0]; hello(p[1]); fds[nfd++] = p[1]; }
    fds[nfd++] = socket(AF_INET, SOCK_STREAM, 0);
    fds[nfd++] = socket(AF_INET, SOCK_DGRAM, 0);
    fds[nfd++] = socket(AF_NETLINK, SOCK_RAW, 0);
    fds[nfd++] = epoll_create1(0);
    fds[nfd++] = eventfd(1, 0);
    fds[nfd++] = timerfd_create(CLOCK_MONOTONIC, 0);
    fds[nfd++] = memfd_create("bp", 0);
    if (ftruncate(fds[nfd - 1], 8192)) {}
    fds[nfd++] = inotify_init1(0);
    fds[nfd++] = open("/dev/null", O_RDWR);
    fds[nfd++] = open("/dev/ptmx", O_RDWR);
    fds[nfd++] = open("/proc/self/maps", O_RDONLY);
    fds[nfd++] = open("/tmp/bp", O_RDONLY | O_DIRECTORY);
}

// the good arguments a call starts from. returns 0 when there is no such pattern
enum { GENERIC = 5 };
static int base(int pat, u64* a) {
    strcpy(path, "/tmp/bp/x"); *(u64*)lenp = 64;
    for (int i = 0; i < 6; i++) a[i] = 0;
    switch (pat) {
        case 0: a[0] = (u64)path; a[1] = (u64)buf; a[2] = 64; a[3] = (u64)(buf + 512); a[4] = (u64)(buf + 1024); a[5] = 8; return 1;
        case 1: a[0] = (u64)-100; a[1] = (u64)path; a[2] = (u64)buf; a[3] = 64; a[4] = (u64)(buf + 512); return 1;
        case 2: a[0] = 1; a[1] = (u64)buf; a[2] = (u64)(buf + 512); a[3] = (u64)(buf + 1024); a[4] = (u64)lenp; a[5] = 8; return 1;
        case 3: a[0] = 0; a[1] = 0; a[2] = (u64)buf; a[3] = (u64)(buf + 512); a[4] = 64; return 1;
        case 4: a[0] = (u64)path; a[1] = (u64)path; a[2] = (u64)buf; a[3] = 1; return 1;
    }
    pat -= GENERIC;
    if (pat >= nfd * 3) return 0;
    a[0] = (u64)fds[pat / 3];
    switch (pat % 3) {
        case 0: a[1] = (u64)buf; a[2] = 64; a[3] = 0; a[4] = (u64)(buf + 512); a[5] = (u64)lenp; return 1;
        case 1: a[1] = 1; a[2] = 4; a[3] = (u64)buf; a[4] = (u64)lenp; a[5] = 8; return 1;       // sockopt, epoll_ctl
        default: a[1] = (u64)buf; a[2] = 1; return 1;                                            // iovec, message
    }
}

// calls where a number says what the pointers are: up to six good arguments. P a buffer, Q a second one, N 64,
// F the first file, T the path, Z self, the small letters see word()
struct row { long nr; const char* a; };
static const struct row rows[] = {
    { 202, "P0011P" }, { 202, "P1011P" }, { 202, "P3111P" }, { 202, "P4111P" }, { 202, "P5111P" }, { 202, "P9NNPx" }, { 202, "P6000P" }, { 202, "PbNNP1" },
    { 157, "fP00" }, { 157, "gP00" }, { 157, "2P00" }, { 157, "kP00" }, { 158, "hP" }, { 158, "iP" }, { 158, "jP" },
    { 72, "F5P" }, { 72, "F6P" }, { 72, "F7P" }, { 72, "FfP" }, { 72, "FgP" },
    { 13, "aPP8" }, { 14, "0PP8" }, { 9, "0N3n00" }, { 9, "PN3nF0" }, { 11, "PN" }, { 10, "PN3" }, { 25, "PNN1Q" }, { 28, "PN4" }, { 27, "PNQ" }, { 26, "PN4" },
    { 228, "0P" }, { 228, "1P" }, { 230, "00PQ" }, { 35, "PQ" }, { 7, "P11" }, { 271, "P1QN8" }, { 270, "1PQP0N" }, { 23, "1PQPN" },
    { 59, "TPQ" }, { 322, "0TPQ0" }, { 56, "lSPQP" }, { 129, "Z0P" }, { 297, "ZZ0P" },
    { 98, "0P" }, { 97, "7P" }, { 160, "7P" }, { 302, "07PQ" }, { 61, "0P1Q" }, { 247, "00P4Q" }, { 101, "0ZPQ" },
    { 53, "110P" }, { 22, "P" }, { 293, "P0" }, { 40, "FFP1" }, { 326, "FPFQ1" }, { 275, "FPFQ1" }, { 218, "P" }, { 273, "PN" }, { 334, "PN" },
    { 204, "0NP" }, { 203, "0NP" }, { 309, "PQP" }, { 318, "PN0" }, { 319, "T0" }, { 222, "1PQ" }, { 223, "00PQ" }, { 224, "0P" }, { 128, "PQP8" }, { 130, "P8" },
    { 310, "ZP1Q10" }, { 311, "ZP1Q10" }, { 425, "8P" }, { 435, "PN" }, { 437, "0TPN" }, { 317, "10P" }, { 317, "20P" }, { 321, "0PN" }, { 131, "PQ" },
    { 0x4B554446, "11P" }, { 0x4B554446, "21P" }, { 0x4B554446, "4P" }, { 0x4B415544, "2PN" }, { 0x4B575043, "1PQN" }, { 0x4B564350, "1P" }, { 0x4B4C4442, "1PQN" },
};
static u64 word(char c) {
    switch (c) {
        case 'P': return (u64)buf; case 'Q': return (u64)(buf + 2048); case 'N': return 64; case 'F': return (u64)fds[0]; case 'T': return (u64)path;
        case 'Z': return (u64)getpid(); case 'a': return 10; case 'b': return 11; case 'n': return 0x22; case 'f': return 15; case 'g': return 16; case 'k': return 35;
        case 'h': return 0x1003; case 'i': return 0x1004; case 'j': return 0x1002; case 'l': return 0x01380111; case 'x': return 1; case 'S': return (u64)(buf + 7 * PG);
        default: return (u64)(c - '0');
    }
}

// left out: what ends the program or the machine, starts another one, changes who we are, or sends a signal to
// whatever number it gets, and sync, which takes no pointer and seconds. those that can be judged are in the rows above
static const short out64[] = { 15, 34, 56, 57, 58, 59, 60, 62, 101, 105, 106, 109, 112, 113, 114, 116, 117, 119, 129, 130, 162, 163, 167, 168, 169, 170, 171, 200, 231, 234, 246, 297, 306, 317, 320, 322, 424, 435, 444, 445, 446 };
static const short out32[] = { 1, 2, 11, 23, 36, 37, 46, 57, 66, 70, 71, 74, 88, 90, 130, 173, 174, 175, 120, 121, 190, 234, 238, 246, 252, 270, 358, 424, 515, 545, 547, 548, 549, 553, 517, 518, 373,
                               634, 635, 664, 665, 666, 667, 668, 676, 677, 678, 679, 680, 681, 687, 689, 693, 694, 701 };
static int left_out(int gate, L n) {
    const short* k = gate ? out32 : out64; const unsigned c = (gate ? sizeof out32 : sizeof out64) / sizeof *k;
    for (unsigned i = 0; i < c; i++) if (k[i] == n) return 1;
    return 0;
}

static void on_alarm(int s) { (void)s; }

// memory that comes and goes: checked by the kernel at one moment, not there at the next
#define GONE ((char*)0x700000000000ul)
enum { GONE_LEN = 8 * 4096, TRIES = 24 };
static volatile int gone_stop;
static void* taker(void* a) {
    (void)a;
    for (unsigned r = 1; !gone_stop; r = r * 1103515245 + 12345) {
        mmap(GONE, GONE_LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        for (unsigned long* p = (unsigned long*)GONE; r & 0x10000 && p < (unsigned long*)(GONE + 64); p++) *p = 1;
        for (volatile unsigned i = (r >> 18) & 1023; i; i--) {}
        munmap(GONE, GONE_LEN);
    }
    return 0;
}
static void group_gone(L nr, int pat, const struct row* r) {
    const int args = r ? (int)strlen(r->a) : 6;
    pid_t p = fork();
    if (p < 0) return;
    if (!p) {
        struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = on_alarm; sigaction(SIGALRM, &sa, 0);
        struct itimerval iv = { { 0, 5000 }, { 0, 5000 } };
        sigset_t s; sigemptyset(&s); sigaddset(&s, SIGALRM);
        pthread_t t; u64 a[6];
        sigprocmask(SIG_BLOCK, &s, 0); pthread_create(&t, 0, taker, 0); sigprocmask(SIG_UNBLOCK, &s, 0);
        setitimer(ITIMER_REAL, &iv, 0);
        open_all();
        const pid_t me = getpid();
        for (int i = 0; i < args; i++) for (int k = 0; k < 3 * TRIES; k++) {
            S->at = i;
            if (r) { strcpy(path, "/tmp/bp/x"); *(u64*)lenp = 64; for (int q = 0; q < 6; q++) a[q] = q < args ? word(r->a[q]) : 0; }
            else if (!base(pat, a)) _exit(0);
            a[i] = (u64)GONE + (k % 3 == 0 ? 0 : k % 3 == 1 ? 4096 - 12 : 6 * 4096);
            if (k / 3 & 1) for (int q = i + 1; q < args; q++) if (a[q] == 64) a[q] = 8192;             // longer than a page too
            L x = sc64(nr, a[0], a[1], a[2], a[3], a[4], a[5]);
            if (sc64(39, 0, 0, 0, 0, 0, 0) != me) sc64(231, 0, 0, 0, 0, 0, 0);
            S->done++;
            if (x >= 0) S->ok++;
        }
        _exit(0);
    }
    int st;
    for (int i = 0; i < 1500; i++) { pid_t w = waitpid(p, &st, WNOHANG); if (w) { if (w == p && WIFSIGNALED(st)) S->died++; return; } usleep(i < 50 ? 300 : 2000); }
    kill(p, SIGKILL); waitpid(p, &st, 0); S->hang++;
}
static void group(int gate, L nr, int pat, const struct row* r) {
    S->at = 0;
    const int args = r ? (int)strlen(r->a) : gate ? 5 : 6, last = args * NV;
    int bad = 0;
    while (S->at < last && bad < 3) {
        const int from = S->at;
        pid_t p = fork();
        if (p < 0) { usleep(20000); bad++; continue; }
        if (!p) {
            struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = on_alarm; sigaction(SIGALRM, &sa, 0);
            struct itimerval iv = { { 0, 30000 }, { 0, 30000 } };
            setitimer(ITIMER_REAL, &iv, 0);
            const pid_t me = getpid();
            u64 a[6];
            open_all();
            for (int i = from; i < last; i++) {
                S->at = i;
                if (r) { strcpy(path, "/tmp/bp/x"); *(u64*)lenp = 64; for (int k = 0; k < 6; k++) a[k] = k < args ? word(r->a[k]) : 0; }
                else if (!base(pat, a)) { S->at = last; _exit(0); }
                a[i / NV] = val(i % NV);
                L x = gate ? sc32(nr, a[0], a[1], a[2], a[3], a[4], a[5]) : sc64(nr, a[0], a[1], a[2], a[3], a[4], a[5]);
                if (sc64(39, 0, 0, 0, 0, 0, 0) != me) sc64(231, 0, 0, 0, 0, 0, 0);
                S->done++;
                if (x >= 0) S->ok++;
            }
            S->at = last;
            _exit(0);
        }
        int st, was = S->at, still = 0;
        for (;;) {
            pid_t w = waitpid(p, &st, WNOHANG);
            if (w == p || w < 0) break;
            usleep(still ? 2000 : 200);
            if (S->at != was) { was = S->at; still = 0; }
            else if (++still > 250) { kill(p, SIGKILL); waitpid(p, &st, 0); S->hang++; break; }
        }
        if (S->at < last) { S->at++; S->died++; bad++; }
    }
}

int main(int c, char** v) {
    setvbuf(stdout, 0, _IONBF, 0);
    const int first = c > 1 ? atoi(v[1]) : 0, last = c > 2 ? atoi(v[2]) : 470, gates = c > 3 ? atoi(v[3]) : 2, thin = c > 4 ? atoi(v[4]) : 1;
    signal(SIGPIPE, SIG_IGN);
    S = mmap(0, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    setup();
    int st; pid_t p0 = fork();
    if (!p0) { open_all(); S->at = nfd; _exit(0); }
    waitpid(p0, &st, 0); nfd = S->at;
    const int pats = GENERIC + nfd * 3;
    char t[160];
    for (int i = 0; gates != 1 && i < (int)(sizeof rows / sizeof *rows); i++) {
        if (gates == 3 || gates == 5 ? i < first || i > last : first || last < 470) continue;
        snprintf(t, sizeof t, "badptr row %d (%ld %s)\n", i, rows[i].nr, rows[i].a); say(t);
        if (gates >= 4) group_gone(rows[i].nr, 0, &rows[i]); else group(0, rows[i].nr, 0, &rows[i]);
    }
    for (int gate = 0; gate < 2; gate++) {
        if (gates != 2 && gates != gate && !(gates == 4 && !gate)) continue;
        const int end = gate && last == 470 ? 913 : last;
        for (L n = first; n <= end; n++) {
            if (left_out(gate, n)) continue;
            const u64 m = ~0ull;
            if ((gate ? sc32(n, m, m, m, m, m, m) : sc64(n, m, m, m, m, m, m)) == -38 &&
                (gate ? sc32(n, 0, 0, 0, 0, 0, 0) : sc64(n, 0, 0, 0, 0, 0, 0)) == -38) continue;        // no such call
            const int h = S->hang; const unsigned d = S->done, ok = S->ok, dd = S->died;
            snprintf(t, sizeof t, "badptr %s %ld\n", gate ? "int80" : "call", n); say(t);
            for (int q = 0; q < pats; q++) if (q < GENERIC || (q + n) % thin == 0) { if (gates == 4) group_gone(n, q, 0); else group(gate, n, q, 0); }
            if (S->hang != h) { snprintf(t, sizeof t, "badptr note %s %ld: %d stuck of %u calls, %u ok, %u died\n", gate ? "int80" : "call", n, S->hang - h, S->done - d, S->ok - ok, S->died - dd); say(t); }
        }
    }
    snprintf(t, sizeof t, "badptr PASS %u calls, %u said ok, %u children died, %d stuck\n", S->done, S->ok, S->died, S->hang); say(t);
    printf("%s", t);
    return 0;
}

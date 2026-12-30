// sysbench - per-call cost of the syscall entry fast paths (kurono.sysbench=N). loops each syscall N
// times and prints the best of a few repeats as ns/call to stderr (com1 for the boot runner). every
// call goes through the raw syscall() stub, so nothing is cached or served from a libc/vdso path: the
// number is the whole entry+dispatch+return cost on this cpu.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <time.h>
#include <sys/syscall.h>

static volatile long g_sink;

static uint64_t now_us(void) {
    struct timespec ts;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static long g_n = 200000;
static struct timespec g_ts;
static char g_byte = 'x';
static int g_devnull = -1;

static int sys_write0(void) { return (int)syscall(SYS_write, g_devnull, &g_byte, 1); }
static int sys_read0(void) {
    char b;
    return (int)syscall(SYS_read, g_devnull, &b, 0);
}
static int sys_clock(void) { return (int)syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &g_ts); }
static int sys_getpid_(void)  { return (int)syscall(SYS_getpid); }
static int sys_gettid_(void)  { return (int)syscall(SYS_gettid); }
static int sys_getppid_(void) { return (int)syscall(SYS_getppid); }
static int sys_getuid_(void)  { return (int)syscall(SYS_getuid); }
static int sys_yield_(void)   { return (int)syscall(SYS_sched_yield); }

// best-of-5 wall time for one syscall, printed as ns/call.
static void bench(const char* name, int (*fn)(void)) {
    uint64_t best = ~0ull;
    for (int r = 0; r < 5; r++) {
        uint64_t t0 = now_us();
        for (long i = 0; i < g_n; i++) g_sink += fn();
        uint64_t dt = now_us() - t0;
        if (dt < best) best = dt;
    }
    uint64_t ns = (uint64_t)best * 1000ull / (uint64_t)g_n;   // best is us -> ns/call
    fprintf(stderr, "[sysbench] %-8s n=%ld ns_per_call=%llu\n",
            name, (long)g_n, (unsigned long long)ns);
}

int main(int argc, char** argv) {
    if (argc > 1) {
        long v = 0;
        for (const char* p = argv[1]; *p >= '0' && *p <= '9'; p++) v = v * 10 + (*p - '0');
        if (v > 0) g_n = v;
    }
    const char* kind = (argc > 2) ? argv[2] : "all";
    g_devnull = open("/dev/null", O_RDWR);

    fprintf(stderr, "[sysbench] start n=%ld kind=%s\n", (long)g_n, kind);
    int all = strcmp(kind, "all") == 0;
    if (all || strcmp(kind, "getpid")  == 0) bench("getpid",  sys_getpid_);
    if (all || strcmp(kind, "gettid")  == 0) bench("gettid",  sys_gettid_);
    if (all || strcmp(kind, "getppid") == 0) bench("getppid", sys_getppid_);
    if (all || strcmp(kind, "getuid")  == 0) bench("getuid",  sys_getuid_);
    if (all || strcmp(kind, "clock")   == 0) bench("clock",   sys_clock);
    if (all || strcmp(kind, "yield")   == 0) bench("yield",   sys_yield_);
    if ((all || strcmp(kind, "write")  == 0) && g_devnull >= 0) bench("write", sys_write0);
    if ((all || strcmp(kind, "read")   == 0) && g_devnull >= 0) bench("read",  sys_read0);

    fprintf(stderr, "[sysbench] done sink=%ld\n", (long)g_sink);
    return 0;
}

// programs that sleep, wake, write and fork while memory is short: every page must hold what was last written.
// a memory compressor that takes a page away while it is written, or gives an old copy back, shows here.
//   musl-gcc -O1 -static -o squeeze squeeze.c && ./squeeze HOLD_MB SECONDS
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
enum { KIDS = 6, PAGES = 2048 };                                  // 8 MB each
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static volatile unsigned* bad;                                    // shared: wrong pages, first page, had, wanted
static int check(uint64_t* m, uint64_t* want, int who) {
    int n = 0;
    for (int p = 0; p < PAGES; p++) for (int k = 0; k < 512; k += 73)
        if (m[p * 512 + k] != want[p] + (uint64_t)k) { if (!__atomic_fetch_add(&bad[0], 1, __ATOMIC_SEQ_CST)) { bad[1] = (unsigned)p; bad[2] = (unsigned)(m[p * 512 + k] - (uint64_t)k); bad[3] = (unsigned)want[p]; bad[4] = (unsigned)who; } n++; break; }
    return n;
}
static void kid(int id, double end) {
    uint64_t* m = mmap(0, PAGES * 4096ul, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint64_t* want = calloc(PAGES, 8);
    unsigned r = (unsigned)id * 7919 + 1; uint64_t gen = 1;
    for (int p = 0; p < PAGES; p++) { want[p] = gen; for (int k = 0; k < 512; k++) m[p * 512 + k] = gen + (uint64_t)k; }
    while (now() < end && !bad[0]) {
        struct timespec t = { 0, 1000000l * (5 + (r >> 20) % 400) }; nanosleep(&t, 0);        // parked: the pages look cold
        gen++;
        for (int i = 0; i < 300; i++) { r = r * 1103515245 + 12345; const int p = (int)((r >> 8) % PAGES); want[p] = gen * 1000 + (unsigned)i; for (int k = 0; k < 512; k++) m[p * 512 + k] = want[p] + (uint64_t)k; }
        if (r & 0x40000) { pid_t c = fork(); if (!c) { check(m, want, 100 + id); _exit(0); } int st; if (c > 0) waitpid(c, &st, 0); }
        if (r & 0x80000) check(m, want, id);
    }
    check(m, want, id);
    _exit(0);
}
int main(int c, char** v) {
    const long hold = c > 1 ? atol(v[1]) : 1200, secs = c > 2 ? atol(v[2]) : 30;
    bad = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    char* h = mmap(0, (size_t)hold << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (h == MAP_FAILED) { printf("squeeze NOT RUN no memory\n"); return 1; }
    for (long i = 0; i < hold << 20; i += 4096) memset(h + i, (int)(i >> 12) & 127, 4096);
    const double end = now() + secs;
    pid_t k[KIDS];
    for (int i = 0; i < KIDS; i++) { k[i] = fork(); if (!k[i]) { munmap(h, (size_t)hold << 20); kid(i, end); } }
    int died = 0;
    for (int i = 0; i < KIDS; i++) { int st = 0; if (waitpid(k[i], &st, 0) == k[i] && st) died++; }
    long wrong = 0;
    for (long i = 0; i < hold << 20; i += 4096) if (h[i] != ((i >> 12) & 127) || h[i + 4095] != ((i >> 12) & 127)) wrong++;
    printf("squeeze %s held pages wrong %ld, worked pages wrong %u (page %u has %u, wrote %u, process %u), died %d\n",
           wrong || bad[0] || died ? "FAILED" : "PASS", wrong, bad[0], bad[1], bad[2], bad[3], bad[4], died);
    return 0;
}

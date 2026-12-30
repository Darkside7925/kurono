// mmbench: what one mmap, munmap, mprotect, madvise or first touch costs.
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
static double tk = 0; static inline unsigned long tsc(void) { unsigned a, d; __asm__ volatile("rdtsc" : "=a"(a), "=d"(d)); return (unsigned long)d << 32 | a; }
static void cal(void) { struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a); unsigned long t = tsc(); do clock_gettime(CLOCK_MONOTONIC, &b); while ((b.tv_sec - a.tv_sec) * 1e6 + (b.tv_nsec - a.tv_nsec) / 1e3 < 300000); tk = (tsc() - t) / ((b.tv_sec - a.tv_sec) * 1e6 + (b.tv_nsec - a.tv_nsec) / 1e3); }
static double now(void) { return tsc() / tk; }
static volatile int spin = 0, stop = 0; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static void* sleeper(void* a) { (void)a; pthread_mutex_lock(&mu); while (!stop) pthread_cond_wait(&cv, &mu); pthread_mutex_unlock(&mu); return 0; }
static void* runner(void* a) { (void)a; unsigned long x = 0; while (!stop) x++; return (void*)x; }
static void out(const char* s) { int f = open("/dev/kmsg", O_WRONLY); if (f >= 0 && getenv("KMSG")) { char b[300]; int n = snprintf(b, sizeof b, "KT %s\n", s); (void)!write(f, b, n); } if (f >= 0) close(f); puts(s); fflush(stdout); }
#define P (PROT_READ | PROT_WRITE)
#define FL (MAP_PRIVATE | MAP_ANONYMOUS)
static void round_(const char* tag, size_t sz, int n) {
    static char* p[20000]; double t0, m, u, tm, tu = 0, tt, pr = 0, dn; char l[300];
    t0 = now(); for (int i = 0; i < n; i++) p[i] = mmap(0, sz, P, FL, -1, 0); m = (now() - t0) / n;
    if (p[n - 1] == MAP_FAILED) { out("mmap failed"); return; }
    t0 = now(); for (int i = 0; i < n; i++) munmap(p[i], sz); u = (now() - t0) / n;
    int k = n > 200 ? 200 : n; if (sz > 300000) k = 20;
    t0 = now(); for (int i = 0; i < k; i++) { p[i] = mmap(0, sz, P, FL, -1, 0); for (size_t o = 0; o < sz; o += 4096) p[i][o] = 1; } tm = now() - t0; tt = tm / k / (sz / 4096);
    t0 = now(); for (int i = 0; i < k; i++) { mprotect(p[i], sz, PROT_READ); mprotect(p[i], sz, P); } pr = (now() - t0) / k / 2;
    t0 = now(); for (int i = 0; i < k; i++) madvise(p[i], sz, MADV_DONTNEED); dn = (now() - t0) / k;
    for (int i = 0; i < k; i++) for (size_t o = 0; o < sz; o += 4096) p[i][o] = 1;
    t0 = now(); for (int i = 0; i < k; i++) munmap(p[i], sz); tu = (now() - t0) / k;
    snprintf(l, sizeof l, "%-22s %7zuK | mmap %8.2f munmap %8.2f | touch/page %6.2f mprotect %8.2f dontneed %8.2f munmap(touched) %8.2f us", tag, sz / 1024, m, u, tt, pr, dn, tu); out(l);
}
int main(int c, char** v) { cal();
    int R[] = {1, 1000, 5000}; int N = c > 1 ? atoi(v[1]) : 500; char tag[64];
    for (int th = 0; th < 3; th++) {
        pthread_t t[64]; int nt = th == 0 ? 0 : th == 1 ? 60 : 3; stop = 0;
        for (int i = 0; i < nt; i++) pthread_create(&t[i], 0, th == 2 ? runner : sleeper, 0);
        for (int r = 0; r < 3; r++) {
            if (th && r == 1) continue;
            static char* reg[5000]; int got = 0;
            for (int i = 0; i < R[r]; i++) { reg[i] = mmap(0, 8192, i & 1 ? PROT_READ : P, FL, -1, 0); if (reg[i] == MAP_FAILED) break; got++; }
            snprintf(tag, sizeof tag, "regions=%d %s", got, th == 0 ? "" : th == 1 ? "60 asleep" : "3 running");
            round_(tag, 4096, N); if (r != 1) round_(tag, 65536, N > 200 ? 200 : N); if (r == 0) round_(tag, 2 << 20, 50);
            for (int i = 0; i < got; i++) munmap(reg[i], 8192);
        }
        pthread_mutex_lock(&mu); stop = 1; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu);
        for (int i = 0; i < nt; i++) pthread_join(t[i], 0);
    }
    // a file mapped again and again, as the loader and fontconfig do
    if (c > 2) { int f = open(v[2], O_RDONLY); struct stat s; if (f >= 0 && !fstat(f, &s)) { char l[300]; size_t z = s.st_size; for (int i = 0; i < 3; i++) { double t0 = now(); char* p = mmap(0, z, PROT_READ, MAP_PRIVATE, f, 0); double a = now(); unsigned long x = 0; if (p != MAP_FAILED) for (size_t o = 0; o < z; o += 4096) x += p[o]; double b = now(); munmap(p, z); double d = now(); snprintf(l, sizeof l, "file %zuK private map %d: mmap %.0f touch all %.0f munmap %.0f us %lu", z / 1024, i, a - t0, b - a, d - b, x & 1); out(l); } } }
    return 0;
}

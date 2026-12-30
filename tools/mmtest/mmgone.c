// mmgone: a page one thread unmapped goes to another process while the first process' other
// threads still read and write the old address on other cpus.
// A: threads hammer one fixed address and must fault from the moment munmap (or a fixed map, or
//    madvise) has returned until the page is back. B, C..: take pages, must find zeros, write their
//    own mark and must find it again. mode sw: the hammering threads sleep and wake all the time,
//    so cpus enter and leave the address space while the flush looks for them.
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define V ((char*)0x700000000000ul)
#define PG 4096
enum { NP = 8, MARKA = 0x41 };
static volatile int stop, gone;      // gone: even = mapped, odd = munmap returned
static volatile long after, seen, hits, faults, sleeps; static int sw;
static __thread sigjmp_buf jb; static __thread volatile int arm;
static void h(int s) { if (arm) { arm = 0; siglongjmp(jb, 1); } signal(s, SIG_DFL); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void* hammer(void* a) {
    long id = (long)a; unsigned r = id * 7919 + 1; long hh = 0, ff = 0;
    while (!stop) {
        r = r * 1103515245 + 12345; volatile long* p = (long*)(V + ((r >> 16) % NP) * PG + 8 * (id + 1));
        int g0 = __atomic_load_n(&gone, __ATOMIC_SEQ_CST); arm = 1;
        if (!sigsetjmp(jb, 0)) {
            if (r & 0x100000) *p = 0x4141414141414141l; else (void)*p;
            __asm__ volatile("mfence"); arm = 0; hh++;
            // it went through: wrong only if the page was gone before and is still the same time gone
            if ((g0 & 1) && __atomic_load_n(&gone, __ATOMIC_SEQ_CST) == g0) __atomic_add_fetch(&after, 1, __ATOMIC_RELAXED);
        } else { ff++; }
        if (sw && !(r & 0x70000)) { struct timespec t = {0, 1000 + (r & 0x7fff)}; nanosleep(&t, 0); }
    }
    __atomic_add_fetch(&hits, hh, __ATOMIC_RELAXED); __atomic_add_fetch(&faults, ff, __ATOMIC_RELAXED); return 0;
}
static int taker(double until, int id) {   // another process: zeros in, my mark stays
    long bad = 0, n = 0; unsigned char m = 0x50 + id;
    while (now() < until) {
        enum { K = 64 }; char* p = mmap(0, K * PG, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (p == MAP_FAILED) { sched_yield(); continue; }
        for (int i = 0; i < K; i++) { long* w = (long*)(p + i * PG); for (int k = 0; k < 24; k++) if (w[k]) { if (!bad++) printf("mmgone: taker %d got a page with %lx\n", id, w[k]); break; } memset(w, m, 200); }
        for (int rep = 0; rep < 4; rep++) for (int i = 0; i < K; i++) for (int k = 0; k < 200; k++) if ((unsigned char)p[i * PG + k] != m) { if (!bad++) printf("mmgone: taker %d lost its bytes, %x\n", id, p[i * PG + k] & 255); break; }
        munmap(p, K * PG); n += K;
    }
    return bad ? 1 : 0;
}
int main(int c, char** v) {
    double secs = c > 1 ? atof(v[1]) : 3; int th = c > 2 ? atoi(v[2]) : 6, tk = c > 3 ? atoi(v[3]) : 4; sw = c > 4 && !strcmp(v[4], "sw");
    setvbuf(stdout, 0, _IOLBF, 0); double end = now() + secs; pid_t k[32];
    for (int i = 0; i < tk; i++) if (!(k[i] = fork())) _exit(taker(end, i));
    struct sigaction sa = {0}; sa.sa_handler = h; sa.sa_flags = SA_NODEFER; sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0);
    pthread_t t[64]; mmap(V, NP * PG, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    for (long i = 0; i < th; i++) pthread_create(&t[i], 0, hammer, (void*)i);
    long rounds = 0, dirty = 0; unsigned r = 5;
    while (now() < end) {
        r = r * 1103515245 + 12345;
        for (volatile int i = 0; i < (int)((r >> 16) & 4095); i++);
        munmap(V, NP * PG); __atomic_add_fetch(&gone, 1, __ATOMIC_SEQ_CST);
        for (volatile int i = 0; i < (int)((r >> 18) & 4095); i++);
        __atomic_add_fetch(&gone, 1, __ATOMIC_SEQ_CST);
        if (mmap(V, NP * PG, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) { perror("mmap"); break; }
        // nobody but our own threads may have written here, and only their word
        for (int i = 0; i < NP; i++) for (int q = 0; q < 512; q++) { long x = ((volatile long*)(V + i * PG))[q]; if (x && x != 0x4141414141414141l) { dirty++; break; } }
        rounds++;
    }
    stop = 1; for (int i = 0; i < th; i++) pthread_join(t[i], 0);
    int bad = 0; for (int i = 0; i < tk; i++) { int st = 0; waitpid(k[i], &st, 0); if (st) bad++; }
    printf("mmgone %s threads=%d takers=%d rounds=%ld hits=%ld faults=%ld | access_after_unmap=%ld dirty_pages=%ld bad_takers=%d %s\n", sw ? "sw" : "run", th, tk, rounds, hits, faults, after, dirty, bad, after || dirty || bad ? "FAIL" : "PASS");
    return 0;
}

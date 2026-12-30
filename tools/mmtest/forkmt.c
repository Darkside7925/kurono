// forkmt: fork beside running threads. a thread writes a private page after the fork and tells
// the others through a shared page; each of them must see the new value at once.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <sched.h>
#define PAGES 64
#define MAXT 32
static volatile unsigned long* pg;                 // private, copy on write after a fork
struct sh { volatile unsigned long ph; char p0[56]; volatile unsigned long idx, val; volatile unsigned long ack[MAXT][8]; volatile unsigned long stale[MAXT][8]; volatile int stop; };
static struct sh* s;
static int nt = 7, spin_us = 0;
static void* rd(void* a) {
    long me = (long)a; unsigned long seen = 0, sum = 0;
    for (;;) {
        unsigned long ph;
        while ((ph = __atomic_load_n(&s->ph, __ATOMIC_ACQUIRE)) == seen) {
            if (s->stop) return (void*)sum;
            for (int i = 0; i < PAGES; i++) sum += pg[i * 512];   // keep every page in this cpu's tlb
        }
        seen = ph;
        unsigned long v = pg[s->idx * 512], w = s->val;
        if (v != w) {   // stale: count it, and how long it lasts
            s->stale[me][0]++;
            unsigned long n = 0; while (pg[s->idx * 512] != w && ++n < 2000000000ul) {}
            if (n > s->stale[me][1]) s->stale[me][1] = n;
        }
        __atomic_store_n(&s->ack[me][0], ph, __ATOMIC_RELEASE);
    }
}
int main(int c, char** v) { int nofork = c > 3;
    int rounds = c > 1 ? atoi(v[1]) : 200; if (c > 2) nt = atoi(v[2]); if (nt > MAXT) nt = MAXT;
    pg = mmap(0, PAGES * 4096, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    s = mmap(0, (sizeof(*s) + 4095) & ~4095ul, 3, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < PAGES; i++) pg[i * 512] = 1;
    pthread_t t[MAXT];
    for (long i = 0; i < nt; i++) pthread_create(&t[i], 0, rd, (void*)i);
    unsigned long val = 1, ph = 0, handoffs = 0; int ff = 0;
    struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a);
    for (int r = 0; r < rounds; r++) {
        int pp[2]; if (pipe(pp)) return 2;
        pid_t k = nofork ? -2 : fork(); if (k == -2) { close(pp[0]); goto w; }
        if (k == 0) { char x; close(pp[1]); (void)!read(pp[0], &x, 1); _exit(0); }   // alive until the writes are done
        if (k < 0) { ff++; close(pp[0]); close(pp[1]); continue; }
        close(pp[0]);
w:      for (int i = 0; i < 16; i++) {
            unsigned long ix = (r * 16 + i) % PAGES;
            struct timespec q = {0, 20000}; if (i == 0) nanosleep(&q, 0);
            pg[ix * 512] = ++val;
            s->idx = ix; s->val = val; __atomic_store_n(&s->ph, ++ph, __ATOMIC_RELEASE); handoffs++;
            for (int j = 0; j < nt; j++) while (__atomic_load_n(&s->ack[j][0], __ATOMIC_ACQUIRE) != ph) sched_yield();
        }
        close(pp[1]); if (k > 0) waitpid(k, 0, 0);
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    s->stop = 1; for (int i = 0; i < nt; i++) pthread_join(t[i], 0);
    unsigned long st = 0, mx = 0; for (int i = 0; i < nt; i++) { st += s->stale[i][0]; if (s->stale[i][1] > mx) mx = s->stale[i][1]; }
    printf("forkmt %s rounds=%d threads=%d handoffs=%lu stale_reads=%lu longest_spin=%lu fork_failed=%d ms=%ld %s\n", nofork ? "nofork" : "fork", rounds, nt, handoffs, st, mx, ff,
           (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000, st ? "FAIL" : "PASS");
    return st != 0;
}

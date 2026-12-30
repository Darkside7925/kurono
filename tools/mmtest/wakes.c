// wakes [IDLE]: how fast a wake reaches a sleeping thread, and whether every one does, with IDLE
// other threads parked.
#define _GNU_SOURCE
#include <errno.h>
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_PRIVATE_FLAG 128
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static double tk; static inline unsigned long tsc(void) { unsigned a, d; __asm__ volatile("rdtsc" : "=a"(a), "=d"(d)); return (unsigned long)d << 32 | a; }
static double us(void) { return tsc() / tk; }
static int fw(volatile int* p, int v, struct timespec* t) { return syscall(SYS_futex, p, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, v, t, 0, 0); }
static void fk(volatile int* p, int n) { syscall(SYS_futex, p, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, n, 0, 0, 0); }
static volatile int park, a, b, stop; static int N;
static void* idle(void* x) { long i = (long)x; if (i % 3 == 0) while (!stop) fw(&park, 0, 0); else if (i % 3 == 1) { int e[2]; if (pipe(e)) return 0; struct pollfd p = {e[0], POLLIN, 0}; while (!stop) poll(&p, 1, 400); close(e[0]); close(e[1]); } else while (!stop) { struct timespec t = {0, 150000000}; nanosleep(&t, 0); } return 0; }
static void* pong(void* x) { (void)x; for (int i = 1; i <= N; i++) { while (a != i) fw(&a, i - 1, 0); b = i; fk(&b, 1); } return 0; }
static int cmp(const void* x, const void* y) { double p = *(double*)x, q = *(double*)y; return p < q ? -1 : p > q; }
static double S[200000]; static void rep(const char* n, int k, double sum) { qsort(S, k, sizeof *S, cmp); printf("wakes %-22s n=%d avg %.1f median %.1f p99 %.1f max %.0f us\n", n, k, sum / k, S[k / 2], S[k * 99 / 100], S[k - 1]); }
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t cv = PTHREAD_COND_INITIALIZER, cd = PTHREAD_COND_INITIALIZER; static int gen, left; static double slow;
static void* herd(void* x) { int g = 0; (void)x; for (;;) { pthread_mutex_lock(&mu); while (gen == g) pthread_cond_wait(&cv, &mu); g = gen; if (--left == 0) pthread_cond_signal(&cd); pthread_mutex_unlock(&mu); if (g >= N) return 0; } }
int main(int c, char** v) {
    int idlen = c > 1 ? atoi(v[1]) : 60; struct timespec p, q; clock_gettime(CLOCK_MONOTONIC, &p); unsigned long t0 = tsc(); do clock_gettime(CLOCK_MONOTONIC, &q); while ((q.tv_sec - p.tv_sec) * 1e6 + (q.tv_nsec - p.tv_nsec) / 1e3 < 200000); tk = (tsc() - t0) / ((q.tv_sec - p.tv_sec) * 1e6 + (q.tv_nsec - p.tv_nsec) / 1e3);
    pthread_t t[200], h[32]; for (long i = 0; i < idlen; i++) pthread_create(&t[i], 0, idle, (void*)i); usleep(200000);
    N = 5000; pthread_create(&h[0], 0, pong, 0); double sum = 0; for (int i = 1; i <= N; i++) { double s = us(); a = i; fk(&a, 1); while (b != i) fw(&b, i - 1, 0); S[i - 1] = us() - s; sum += S[i - 1]; } pthread_join(h[0], 0); rep("futex round trip", N, sum);
    int x[2], y[2]; pipe(x); pipe(y); pid_t k = fork(); char ch = 1; if (!k) { for (int i = 0; i < 3000; i++) { read(x[0], &ch, 1); write(y[1], &ch, 1); } _exit(0); }
    sum = 0; for (int i = 0; i < 3000; i++) { double s = us(); write(x[1], &ch, 1); read(y[0], &ch, 1); S[i] = us() - s; sum += S[i]; } waitpid(k, 0, 0); rep("pipe round trip", 3000, sum);
    int e = eventfd(0, 0); struct pollfd pf = {e, POLLIN, 0}; sum = 0; for (int i = 0; i < 100; i++) { double s = us(); poll(&pf, 1, 10); S[i] = us() - s - 10000; sum += S[i]; } rep("poll 10 ms, too long by", 100, sum);
    sum = 0; for (int i = 0; i < 200; i++) { struct timespec z = {0, 1000000}; double s = us(); nanosleep(&z, 0); S[i] = us() - s - 1000; sum += S[i]; } rep("sleep 1 ms, too long by", 200, sum);
    N = 500; for (int i = 0; i < 32; i++) pthread_create(&h[i], 0, herd, 0); double w = us(); for (int g = 1; g <= N; g++) { double s = us(); pthread_mutex_lock(&mu); left = 32; gen = g; pthread_cond_broadcast(&cv); while (left) pthread_cond_wait(&cd, &mu); pthread_mutex_unlock(&mu); s = us() - s; if (s > slow) slow = s; } printf("wakes broadcast to 32, %d rounds: %.1f us a round, slowest %.0f us\n", N, (us() - w) / N, slow);
    for (int i = 0; i < 32; i++) pthread_join(h[i], 0); double cj = us(); for (int i = 0; i < 300; i++) { pthread_create(&h[0], 0, idle, (void*)(long)999999); stop = 1; fk(&park, 999); pthread_join(h[0], 0); } printf("wakes create and join %.1f us\n", (us() - cj) / 300);
    for (int i = 0; i < idlen; i++) pthread_join(t[i], 0); puts("wakes done"); return 0;
}

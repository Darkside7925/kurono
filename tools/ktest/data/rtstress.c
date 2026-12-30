// rtstress MODE SECS: what a thread with the sound class may and may not do to the others. it gets the class
// the way firefox does, by its name ("threaded-ml"), or by sched_setscheduler. every line is judged by
// tests/t_rtclass.py.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#define FUTEX_WAIT_PRIVATE 128
#define FUTEX_WAKE_PRIVATE 129
#include <time.h>
#include <unistd.h>
static int64_t us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000ll + t.tv_nsec / 1000; }
static atomic_int stop;
static void name(const char* n) { prctl(PR_SET_NAME, n); }
static void* rt_spin(void* a) { name("threaded-ml"); while (!stop) for (volatile int i = 0; i < 1000; i++); return a; }
static void* rt_sys(void* a) { name("threaded-ml"); while (!stop) syscall(SYS_getppid); return a; }
static atomic_long work[256];
static void* plain(void* a) { long i = (long)a; while (!stop) { for (volatile int k = 0; k < 20000; k++); work[i]++; } return 0; }
// a sound thread: 10 ms period, 1 ms of work. how late it wakes
static int late[200000]; static atomic_int nlate;
static void* beat(void* a) {
    name("threaded-ml");
    int64_t next = us();
    while (!stop) {
        next += 10000;
        int64_t d = next - us();
        if (d > 0) usleep(d);
        int64_t l = us() - next;
        if (nlate < 200000) late[nlate++] = l < 0 ? 0 : (int)l;
        int64_t e = us() + 1000; while (us() < e);
        if (us() - next > 100000) next = us();
    }
    return a;
}
static int cmp(const void* a, const void* b) { return *(int*)a - *(int*)b; }
static void lateness(const char* w) {
    qsort(late, nlate, sizeof late[0], cmp);
    int n = nlate ? nlate : 1;
    printf("rts %s beats=%d p50=%d p99=%d p999=%d max=%d us\n", w, nlate, late[n / 2], late[n * 99 / 100], late[n * 999 / 1000], late[n - 1]);
}
// two threads hand a word back and forth; one with the class, one without
static atomic_int turn; static atomic_long hands;
static void fw(int v) { syscall(SYS_futex, &turn, FUTEX_WAIT_PRIVATE, v, 0, 0, 0); }
static void fk(void) { syscall(SYS_futex, &turn, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0); }
static void* ping(void* a) { int me = (int)(long)a; if (me) name("threaded-ml"); while (!stop) { int t = turn; if (t % 2 != me) { fw(t); continue; } turn = t + 1; hands++; fk(); } return 0; }

int main(int c, char** v) {
    int secs = c > 2 ? atoi(v[2]) : 10, n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n > 64) n = 64;
    pthread_t t[256]; int k = 0;
    if (!strcmp(v[1], "run")) {                   // as many runaway sound threads as cpus: do others still get their share
        for (int i = 0; i < n; i++) pthread_create(&t[k++], 0, i & 1 ? rt_sys : rt_spin, 0);
        for (long i = 0; i < n; i++) pthread_create(&t[k++], 0, plain, (void*)i);
        int64_t t0 = us(), worst = 0, last = us(); long total = 0, prev = 0;
        while (us() - t0 < secs * 1000000ll) {
            usleep(5000);
            long s = 0; for (int i = 0; i < n; i++) s += work[i];
            int64_t x = us(); if (s != prev) { prev = s; if (x - last > worst) worst = x - last; last = x; }
        }
        stop = 1; total = prev;
        for (int i = 0; i < k; i++) pthread_join(t[i], 0);
        // the same work alone, for the share
        stop = 0; memset((void*)work, 0, sizeof work); k = 0;
        for (long i = 0; i < n; i++) pthread_create(&t[k++], 0, plain, (void*)i);
        sleep(3); stop = 1; long alone = 0; for (int i = 0; i < k; i++) pthread_join(t[i], 0);
        for (int i = 0; i < n; i++) alone += work[i];
        printf("rts run cpus=%d plain_share=%ld%% longest_without=%lld ms\n", n, total * 100 * 3 / (alone * secs + 1), (long long)worst / 1000);
    } else if (!strcmp(v[1], "beat")) {           // lateness of a sound thread, idle and against 4 busy threads per cpu
        pthread_create(&t[k++], 0, beat, 0); sleep(secs); stop = 1; pthread_join(t[0], 0); lateness("idle");
        stop = 0; nlate = 0; k = 0;
        for (long i = 0; i < 4 * n && i < 200; i++) pthread_create(&t[k++], 0, plain, (void*)i);
        pthread_create(&t[k++], 0, beat, 0); sleep(secs); stop = 1; for (int i = 0; i < k; i++) pthread_join(t[i], 0);
        lateness("busy");
    } else if (!strcmp(v[1], "ping")) {
        for (long i = 0; i < 2 * n && i < 100; i++) pthread_create(&t[k++], 0, plain, (void*)i);
        pthread_create(&t[k++], 0, ping, 0); pthread_create(&t[k++], 0, ping, (void*)1);
        long prev = -1; int stuck = 0; for (int i = 0; i < secs * 2; i++) { usleep(500000); if (hands == prev) stuck++; prev = hands; }
        stop = 1; turn += 1000; for (int i = 0; i < 20; i++) { syscall(SYS_futex, &turn, FUTEX_WAKE_PRIVATE, 99, 0, 0, 0); usleep(10000); }
        for (int i = 0; i < k; i++) pthread_join(t[i], 0);
        printf("rts ping hands=%ld stuck_halfseconds=%d\n", (long)hands, stuck);
    } else if (!strcmp(v[1], "fork")) {           // children of a sound thread, short threads that name themselves
        name("threaded-ml"); int64_t t0 = us(); long f = 0, bad = 0, th = 0;
        while (us() - t0 < secs * 1000000ll) {
            pid_t p[8]; for (int i = 0; i < 8; i++) { p[i] = fork(); if (!p[i]) { name("threaded-ml"); for (volatile int q = 0; q < 100000; q++); _exit(7); } if (p[i] < 0) bad++; }
            for (int i = 0; i < 8; i++) if (p[i] > 0) { int st; if (waitpid(p[i], &st, 0) != p[i] || !WIFEXITED(st) || WEXITSTATUS(st) != 7) bad++; else f++; }
            stop = 1; for (int i = 0; i < 8; i++) if (!pthread_create(&t[i], 0, rt_spin, 0)) { pthread_join(t[i], 0); th++; } else bad++;
        }
        printf("rts fork children=%ld threads=%ld bad=%ld\n", f, th, bad);
    } else if (!strcmp(v[1], "class")) {
        struct sched_param sp = {.sched_priority = 10};
        int r = syscall(SYS_sched_setscheduler, 0, SCHED_FIFO, &sp);   // musl's own only says ENOSYS
        printf("rts class set=%d now=%d\n", r, (int)syscall(SYS_sched_getscheduler, 0));
    }
    return 0;
}

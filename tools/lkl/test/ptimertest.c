// ptimertest: the posix timer + rt_sigtimedwait paths KLS gained for LKL.
// build: musl-gcc -static -O2 -o ptimertest ptimertest.c
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>

static volatile int ticks;
static void on_tick(union sigval v) { (void)v; __atomic_add_fetch(&ticks, 1, __ATOMIC_SEQ_CST); }
static volatile int alarms;
static void on_alrm(int s, siginfo_t* si, void* u) { (void)s; (void)u; if (si->si_code == SI_TIMER) alarms++; }
static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

int main(void) {
    int fails = 0;
    // 1. SIGEV_THREAD periodic 10 ms for 1 s (musl: helper thread + SIGEV_THREAD_ID)
    struct sigevent se; memset(&se, 0, sizeof se);
    se.sigev_notify = SIGEV_THREAD; se.sigev_notify_function = on_tick;
    timer_t t1;
    if (timer_create(CLOCK_MONOTONIC, &se, &t1)) { printf("PT create errno=%d FAIL\n", errno); return 1; }
    struct itimerspec its = { .it_interval = {0, 10000000}, .it_value = {0, 10000000} };
    timer_settime(t1, 0, &its, 0);
    usleep(1000000);
    struct itimerspec cur; timer_gettime(t1, &cur);
    int n = ticks;
    printf("PT periodic ticks=%d in 1s (want ~100) interval_ns=%ld %s\n", n, cur.it_interval.tv_nsec, (n >= 80 && n <= 110) ? "ok" : "FAIL");
    if (!(n >= 80 && n <= 110)) fails++;
    timer_delete(t1);
    int after = ticks; usleep(200000);
    printf("PT after delete +%d %s\n", ticks - after, ticks - after <= 1 ? "ok" : "FAIL");
    if (ticks - after > 1) fails++;
    // 2. one-shot latency: 20 x 5 ms SIGEV_THREAD timers
    se.sigev_notify_function = on_tick;
    timer_t t2; timer_create(CLOCK_MONOTONIC, &se, &t2);
    double worst = 0;
    for (int i = 0; i < 20; i++) {
        int b = ticks; double s = now_ms();
        struct itimerspec o = { .it_value = {0, 5000000} };
        timer_settime(t2, 0, &o, 0);
        while (ticks == b && now_ms() - s < 500) usleep(200);
        double late = now_ms() - s - 5.0;
        if (late > worst) worst = late;
    }
    printf("PT oneshot worst_late_ms=%.1f %s\n", worst, worst < 20 ? "ok" : "FAIL");
    if (worst >= 20) fails++;
    timer_delete(t2);
    // 3. sigtimedwait timeout with nothing pending
    sigset_t set; sigemptyset(&set); sigaddset(&set, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &set, 0);
    struct timespec to = {0, 200000000}; double s = now_ms();
    int r = sigtimedwait(&set, 0, &to); int e = errno; double took = now_ms() - s;
    printf("PT sigtimedwait r=%d errno=%d took_ms=%.0f %s\n", r, e, took, (r < 0 && e == EAGAIN && took >= 190 && took < 400) ? "ok" : "FAIL");
    if (!(r < 0 && e == EAGAIN && took >= 190 && took < 400)) fails++;
    // 4. a pending blocked signal is taken by sigwaitinfo
    raise(SIGUSR1);
    siginfo_t si; r = sigwaitinfo(&set, &si);
    printf("PT sigwaitinfo r=%d signo=%d %s\n", r, si.si_signo, r == SIGUSR1 ? "ok" : "FAIL");
    if (r != SIGUSR1) fails++;
    // 5. SIGEV_SIGNAL SIGALRM one-shot to a handler, si_code SI_TIMER
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = on_alrm; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGALRM, &sa, 0);
    timer_t t3; timer_create(CLOCK_REALTIME, 0, &t3);
    struct itimerspec o3 = { .it_value = {0, 50000000} };
    timer_settime(t3, 0, &o3, 0);
    for (int i = 0; i < 100 && !alarms; i++) usleep(10000);
    printf("PT sigev_signal alarms=%d %s\n", alarms, alarms == 1 ? "ok" : "FAIL");
    if (alarms != 1) fails++;
    timer_delete(t3);
    printf("PT %s fails=%d\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}

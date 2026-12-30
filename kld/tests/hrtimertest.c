// hrtimertest: host-run test of the UNMODIFIED kernel/time/hrtimer.c core that
// the e1000e/i2chid/iwlwifi containers link (DDE stage 3c).
//
// No device and no broker: `make driver=hrtimertest` produces a static ELF that
// runs on Linux and drives hrtimer_init/start/start_range_ns/cancel/
// try_to_cancel/forward/active through the real (low-res) queues, expired by
// the container's periodic tick thread (lx_timerup.c calling
// hrtimer_run_queues once per jiffy).
//
//   ./build/hrtimertest/kld-hrtimertest.elf
//   [hrtimertest] N/N PASS
//
// Every wait is bounded, so a timer that never fires fails instead of hanging.
//

#include <linux/kernel.h>
#include <linux/hrtimer.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>

#include "kimpl/lx_kshim.h"

static int g_pass, g_total;

static void t(const char *name, int ok, const char *detail)
{
    g_total++;
    if (ok)
        g_pass++;
    lx_log("[hrtimertest] ");
    lx_log(name);
    lx_log(ok ? ": PASS" : ": FAIL ");
    if (!ok && detail)
        lx_log(detail);
    lx_log("\n");
}

static int wait_flag(volatile int *flag, unsigned long long timeout_ns)
{
    unsigned long long end = lx_uptime_ns() + timeout_ns;
    while (lx_uptime_ns() < end) {
        if (__atomic_load_n(flag, __ATOMIC_ACQUIRE))
            return 1;
        lx_time_sleep_ns(500000ull);
    }
    return __atomic_load_n(flag, __ATOMIC_ACQUIRE);
}

// one-shot relative timer fires, never early
static volatile int g_fired;
static ktime_t g_expiry;
static ktime_t g_fired_at;

static enum hrtimer_restart mark_cb(struct hrtimer *tmr)
{
    (void)tmr;
    g_fired_at = ktime_get();
    __atomic_store_n(&g_fired, 1, __ATOMIC_RELEASE);
    return HRTIMER_NORESTART;
}

static void test_oneshot(void)
{
    static struct hrtimer tmr;

    g_fired = 0;
    hrtimer_init(&tmr, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    tmr.function = mark_cb;
    g_expiry = ktime_get() + 30000000ull; /* 30 ms */
    hrtimer_start(&tmr, 30000000ull, HRTIMER_MODE_REL);
    t("oneshot/active_after_start", hrtimer_active(&tmr), "not active");
    t("oneshot/fired", wait_flag(&g_fired, 1000000000ull), "did not fire");
    t("oneshot/not_early", g_fired_at >= g_expiry, "fired before expiry");
    t("oneshot/inactive_after",
      !hrtimer_active(&tmr), "still active after NORESTART");
    hrtimer_cancel(&tmr);
}

// absolute expiry
static void test_absolute(void)
{
    static struct hrtimer tmr;

    g_fired = 0;
    hrtimer_init(&tmr, CLOCK_MONOTONIC, HRTIMER_MODE_ABS);
    tmr.function = mark_cb;
    g_expiry = ktime_get() + 20000000ull;
    hrtimer_start(&tmr, g_expiry, HRTIMER_MODE_ABS);
    t("absolute/fired", wait_flag(&g_fired, 1000000000ull), "did not fire");
    t("absolute/not_early", g_fired_at >= g_expiry, "fired before expiry");
    hrtimer_cancel(&tmr);
}

// cancel before expiry: it must not fire
static void test_cancel(void)
{
    static struct hrtimer tmr;
    int was;

    g_fired = 0;
    hrtimer_init(&tmr, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    tmr.function = mark_cb;
    hrtimer_start(&tmr, 50000000ull, HRTIMER_MODE_REL);
    was = hrtimer_try_to_cancel(&tmr);
    t("cancel/try_returned", was == 1, "try_to_cancel returned 0");
    t("cancel/not_active", !hrtimer_active(&tmr), "still active");
    lx_time_sleep_ns(80000000ull); /* well past the original expiry */
    t("cancel/never_fired",
      !__atomic_load_n(&g_fired, __ATOMIC_ACQUIRE), "cancelled timer fired");
    hrtimer_cancel(&tmr);
}

// restart with hrtimer_forward: runs the requested number of times
static atomic_t g_restarts;

static enum hrtimer_restart restart_cb(struct hrtimer *tmr)
{
    int n = atomic_inc_return(&g_restarts);
    if (n < 4) {
        hrtimer_forward(tmr, hrtimer_cb_get_time(tmr), 5000000ull);
        return HRTIMER_RESTART;
    }
    __atomic_store_n(&g_fired, 1, __ATOMIC_RELEASE);
    return HRTIMER_NORESTART;
}

static void test_restart(void)
{
    static struct hrtimer tmr;

    g_fired = 0;
    atomic_set(&g_restarts, 0);
    hrtimer_init(&tmr, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    tmr.function = restart_cb;
    hrtimer_start(&tmr, 5000000ull, HRTIMER_MODE_REL);
    t("restart/stopped", wait_flag(&g_fired, 1000000000ull), "never stopped");
    t("restart/count", atomic_read(&g_restarts) == 4, "wrong restart count");
    t("restart/inactive_after", !hrtimer_active(&tmr), "still active at end");
    hrtimer_cancel(&tmr);
}

// range timer: expiry falls inside [min, min+delta]
static void test_range(void)
{
    static struct hrtimer tmr;
    ktime_t lo;

    g_fired = 0;
    hrtimer_init(&tmr, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    tmr.function = mark_cb;
    lo = ktime_get() + 20000000ull;
    hrtimer_start_range_ns(&tmr, 20000000ull, 10000000ull, HRTIMER_MODE_REL);
    t("range/fired", wait_flag(&g_fired, 1000000000ull), "did not fire");
    t("range/not_early", g_fired_at >= lo, "fired before the min");
    hrtimer_cancel(&tmr);
}

// several timers at once, all fire (the apitest 20-timer shape)
struct hrt_ctx { struct hrtimer t; int idx; };
static struct hrt_ctx g_many[20];
static ktime_t g_many_at[20];
static atomic_t g_many_n;

static enum hrtimer_restart many_cb(struct hrtimer *tmr)
{
    struct hrt_ctx *c = container_of(tmr, struct hrt_ctx, t);
    g_many_at[c->idx] = ktime_get();
    atomic_inc(&g_many_n);
    return HRTIMER_NORESTART;
}

static void test_many(void)
{
    int i, ok = 1;

    atomic_set(&g_many_n, 0);
    for (i = 0; i < 20; i++) {
        g_many[i].idx = i;
        hrtimer_init(&g_many[i].t, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
        g_many[i].t.function = many_cb;
        hrtimer_start(&g_many[i].t, (ktime_t)((u64)(i + 1) * 1000000ull),
                      HRTIMER_MODE_REL);
    }
    for (i = 0; i < 400 && atomic_read(&g_many_n) < 20; i++)
        lx_time_sleep_ns(1000000ull);
    if (atomic_read(&g_many_n) != 20)
        ok = 0;
    for (i = 0; i < 20; i++)
        hrtimer_cancel(&g_many[i].t);
    t("many/all_fired", ok, "not all 20 fired");
}

int kld_test_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    lx_log("[hrtimertest] imported kernel/time/hrtimer.c core (low-res)\n");
    test_oneshot();
    test_absolute();
    test_cancel();
    test_restart();
    test_range();
    test_many();
    lx_log("[hrtimertest] ");
    lx_log_u((unsigned long)g_pass);
    lx_log("/");
    lx_log_u((unsigned long)g_total);
    lx_log(g_pass == g_total ? " PASS\n" : " FAIL\n");
    return g_pass == g_total ? 0 : 1;
}

// end of file.

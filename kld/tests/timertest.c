// timertest: host-run test of the UNMODIFIED kernel/time/timer.c timer wheel
// that the e1000e/i2chid/iwlwifi containers link (DDE stage 3a).
//
// No device and no broker are needed: `make driver=timertest` produces a static
// ELF that runs on Linux and drives timer_setup/mod_timer/add_timer_on/
// add_timer_global/timer_delete_sync and the msleep/usleep_range_state paths
// against the real wheel, with the container's tick thread (lx_timerup.c)
// providing the periodic tick.
//
//   ./build/timertest/kld-timertest.elf
//   [timertest] N/N PASS
//
// Every wait is bounded: a hang here is a failure of the tick thread or of
// schedule_timeout, which is exactly what this test exists to catch.

#include <linux/kernel.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/sched.h>

#include "kimpl/lx_kshim.h"

static int g_pass, g_total;

static void t(const char *name, int ok, const char *detail)
{
    g_total++;
    if (ok)
        g_pass++;
    lx_log("[timertest] ");
    lx_log(name);
    lx_log(ok ? ": PASS" : ": FAIL ");
    if (!ok && detail)
        lx_log(detail);
    lx_log("\n");
}

// wait until *flag becomes nonzero or timeout_ns passes; returns the flag. the
// flag is set from the tick thread's softirq, so this also proves the callback
// actually ran on the tick thread.
static int wait_flag(volatile int *flag, unsigned long long timeout_ns)
{
    unsigned long long end = lx_uptime_ns() + timeout_ns;
    while (lx_uptime_ns() < end) {
        if (__atomic_load_n(flag, __ATOMIC_ACQUIRE))
            return 1;
        lx_time_sleep_ns(1000000ull);
    }
    return __atomic_load_n(flag, __ATOMIC_ACQUIRE);
}

// one-shot and expiry ordering
static volatile int g_fired;
static unsigned long g_fire_jiffies;
static unsigned long g_expiry;

static void oneshot_fn(struct timer_list *timer)
{
    (void)timer;
    g_fire_jiffies = jiffies;
    __atomic_store_n(&g_fired, 1, __ATOMIC_RELEASE);
}

static void test_oneshot(void)
{
    static struct timer_list timer;

    g_fired = 0;
    timer_setup(&timer, oneshot_fn, 0);
    g_expiry = jiffies + msecs_to_jiffies(20);
    mod_timer(&timer, g_expiry);
    int ok = wait_flag(&g_fired, 500000000ull);
    t("oneshot/fire", ok, "callback did not run within 500 ms");
    t("oneshot/not_early", ok && time_after_eq(g_fire_jiffies, g_expiry),
      "callback ran before its expiry");
}

static void test_delete_sync(void)
{
    static struct timer_list timer;

    g_fired = 0;
    timer_setup(&timer, oneshot_fn, 0);
    mod_timer(&timer, jiffies + msecs_to_jiffies(1000));
    int pending = timer_delete_sync(&timer);
    lx_time_sleep_ns(60000000ull);   // 60 ms: far short of the 1 s expiry
    t("delete_sync/pending", pending == 1, "timer_delete_sync returned 0");
    t("delete_sync/cancelled", !__atomic_load_n(&g_fired, __ATOMIC_ACQUIRE),
      "cancelled timer ran anyway");
}

static void test_rearm(void)
{
    static struct timer_list timer;

    g_fired = 0;
    timer_setup(&timer, oneshot_fn, 0);
    mod_timer(&timer, jiffies + msecs_to_jiffies(500));
    lx_time_sleep_ns(10000000ull);
    mod_timer(&timer, jiffies + msecs_to_jiffies(20));   // move it much earlier
    int ok = wait_flag(&g_fired, 400000000ull);
    t("rearm/earlier_fires", ok, "re-armed timer did not run within 400 ms");
}

static void test_add_timer_variants(void)
{
    static struct timer_list on_cpu, global;

    g_fired = 0;
    timer_setup(&on_cpu, oneshot_fn, 0);
    on_cpu.expires = jiffies + msecs_to_jiffies(20);
    add_timer_on(&on_cpu, 0);
    t("add_timer_on/fire", wait_flag(&g_fired, 500000000ull), "did not run");

    g_fired = 0;
    timer_setup(&global, oneshot_fn, 0);
    global.expires = jiffies + msecs_to_jiffies(20);
    add_timer_global(&global);
    t("add_timer_global/fire", wait_flag(&g_fired, 500000000ull), "did not run");
}

// the schedule_timeout / hrtimeout paths timer.c now owns
static void test_sleeps(void)
{
    unsigned long j0 = jiffies;
    u64 t0, t1;

    t0 = lx_uptime_ns();
    msleep(25);
    t1 = lx_uptime_ns();
    t("msleep/at_least", t1 - t0 >= 25000000ull, "returned early");

    t0 = lx_uptime_ns();
    usleep_range_state(500, 1000, TASK_UNINTERRUPTIBLE);
    t1 = lx_uptime_ns();
    t("usleep_range/at_least", t1 - t0 >= 500000ull, "returned early");

    lx_time_sleep_ns(30000000ull);
    t("jiffies/advances", time_after_eq(jiffies, j0 + msecs_to_jiffies(25)),
      "jiffies did not advance with the tick");
}

int kld_test_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    lx_log("[timertest] imported kernel/time/timer.c wheel\n");
    test_oneshot();
    test_delete_sync();
    test_rearm();
    test_add_timer_variants();
    test_sleeps();
    lx_log("[timertest] ");
    lx_log_u((unsigned long)g_pass);
    lx_log("/");
    lx_log_u((unsigned long)g_total);
    lx_log(g_pass == g_total ? " PASS\n" : " FAIL\n");
    return g_pass == g_total ? 0 : 1;
}

// end of file.

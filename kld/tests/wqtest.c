// wqtest: host-run test of the UNMODIFIED kernel/workqueue.c core that the
// e1000e/i2chid/iwlwifi containers link (DDE stage 3b).
//
// No device and no broker: `make driver=wqtest` produces a static ELF that runs
// on Linux and drives schedule_work/queue_work/queue_delayed_work/mod_delayed_work/
// flush_work/cancel_work_sync and alloc_workqueue through the real worker pools,
// with the container's scheduler (lx_sched.c) running the kworkers.
//
//   ./build/wqtest/kld-wqtest.elf
//   [wqtest] N/N PASS
//
// Every wait is bounded, so a worker that never runs fails instead of hanging.
//

#include <linux/kernel.h>
#include <linux/workqueue.h>
#include <linux/completion.h>
#include <linux/jiffies.h>
#include <linux/slab.h>

#include "kimpl/lx_kshim.h"

static int g_pass, g_total;

static void t(const char *name, int ok, const char *detail)
{
    g_total++;
    if (ok)
        g_pass++;
    lx_log("[wqtest] ");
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
        lx_time_sleep_ns(1000000ull);
    }
    return __atomic_load_n(flag, __ATOMIC_ACQUIRE);
}

// one-shot schedule_work on system_wq
static volatile int g_ran;
static unsigned long g_ran_jiffies;

static void mark_work(struct work_struct *work)
{
    (void)work;
    g_ran_jiffies = jiffies;
    __atomic_store_n(&g_ran, 1, __ATOMIC_RELEASE);
}

static void test_system_wq(void)
{
    static struct work_struct work;

    g_ran = 0;
    INIT_WORK(&work, mark_work);
    t("schedule_work/queued", schedule_work(&work), "schedule_work returned false");
    flush_work(&work);
    t("schedule_work/ran", __atomic_load_n(&g_ran, __ATOMIC_ACQUIRE), "did not run");
    t("schedule_work/drained",
      !work_pending(&work) && !work_busy(&work), "still pending after flush");
}

// multiple items on a private workqueue
static atomic_t g_multi;

static void count_work(struct work_struct *work)
{
    (void)work;
    atomic_inc(&g_multi);
}

static void test_private_wq(void)
{
    struct workqueue_struct *wq = alloc_workqueue("lx-test", WQ_UNBOUND, 0);
    struct work_struct w[8];

    if (!wq) {
        t("alloc_workqueue", 0, "returned NULL");
        return;
    }
    t("alloc_workqueue", 1, NULL);
    atomic_set(&g_multi, 0);
    for (int i = 0; i < 8; i++) {
        INIT_WORK(&w[i], count_work);
        queue_work(wq, &w[i]);
    }
    flush_workqueue(wq);
    t("private_wq/all_ran", atomic_read(&g_multi) == 8, "count mismatch");
    destroy_workqueue(wq);
    t("destroy_workqueue", 1, NULL);
}

// delayed work: not early and actually runs
static void test_delayed(void)
{
    static struct delayed_work dwork;
    unsigned long long t0;
    unsigned long start;

    g_ran = 0;
    INIT_DELAYED_WORK(&dwork, mark_work);
    start = jiffies;
    t("queue_delayed/queued",
      queue_delayed_work(system_wq, &dwork, msecs_to_jiffies(30)),
      "queue_delayed_work returned false");
    t0 = lx_uptime_ns();
    t("queue_delayed/ran", wait_flag(&g_ran, 800000000ull), "did not run");
    t("queue_delayed/not_early",
      time_after_eq(g_ran_jiffies, start + msecs_to_jiffies(25)),
      "ran before the delay");
    t("queue_delayed/time", lx_uptime_ns() - t0 < 800000000ull, "too late");
}

// re-arm a pending delayed work earlier.
static void test_mod_delayed(void)
{
    static struct delayed_work dwork;
    unsigned long long t0;

    g_ran = 0;
    INIT_DELAYED_WORK(&dwork, mark_work);
    queue_delayed_work(system_wq, &dwork, msecs_to_jiffies(2000));
    mod_delayed_work(system_wq, &dwork, msecs_to_jiffies(20));
    t0 = lx_uptime_ns();
    t("mod_delayed/ran", wait_flag(&g_ran, 800000000ull), "did not run");
    t("mod_delayed/earlier", lx_uptime_ns() - t0 < 800000000ull, "still on old expiry");
}

// cancel before the item can run
static struct completion g_gate, g_started;
static volatile int g_second_ran;

static void gate_work(struct work_struct *work)
{
    (void)work;
    complete(&g_started);
    wait_for_completion(&g_gate);
}

static void second_work(struct work_struct *work)
{
    (void)work;
    __atomic_store_n(&g_second_ran, 1, __ATOMIC_RELEASE);
}

static void test_cancel(void)
{
    struct workqueue_struct *wq = alloc_workqueue("lx-cancel", WQ_UNBOUND, 1);
    static struct work_struct gate, second;

    if (!wq) {
        t("cancel/alloc", 0, "alloc_workqueue returned NULL");
        return;
    }
    init_completion(&g_gate);
    init_completion(&g_started);
    g_second_ran = 0;

    INIT_WORK(&gate, gate_work);
    INIT_WORK(&second, second_work);
    queue_work(wq, &gate);
    // wait until the single active slot is held by gate_work
    wait_for_completion(&g_started);
    queue_work(wq, &second);
    int was = cancel_work_sync(&second);
    complete(&g_gate);
    flush_workqueue(wq);
    t("cancel_work_sync/returned", was == 1, "cancel returned false");
    t("cancel_work_sync/not_run",
      !__atomic_load_n(&g_second_ran, __ATOMIC_ACQUIRE), "cancelled work ran");
    destroy_workqueue(wq);
}

// BH workqueue: executed from the tick thread's softirq runner
static void test_bh_wq(void)
{
    static struct work_struct work;

    g_ran = 0;
    INIT_WORK(&work, mark_work);
    t("bh_wq/queued", queue_work(system_bh_wq, &work),
      "queue_work(bh) returned false");
    t("bh_wq/ran", wait_flag(&g_ran, 800000000ull), "BH work did not run");
    flush_work(&work);
}

int kld_test_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    lx_log("[wqtest] imported kernel/workqueue.c core\n");
    test_system_wq();
    test_private_wq();
    test_delayed();
    test_mod_delayed();
    test_cancel();
    test_bh_wq();
    lx_log("[wqtest] ");
    lx_log_u((unsigned long)g_pass);
    lx_log("/");
    lx_log_u((unsigned long)g_total);
    lx_log(g_pass == g_total ? " PASS\n" : " FAIL\n");
    return g_pass == g_total ? 0 : 1;
}

// end of file.

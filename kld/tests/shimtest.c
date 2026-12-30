// shimtest: host-run tests for the hand-written lx_emul shims used by the
// non-upstream families (printk, si_meminfo, ktime, hand timer/workqueue,
// kthread park/stop, generic netlink post_doit, checked park).

#include <linux/kernel.h>
#include <linux/jiffies.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/interrupt.h>
#include <linux/netlink.h>
#include <linux/genetlink.h>
#include <linux/skbuff.h>
#include <linux/ktime.h>
#include <linux/mm.h>
#include <linux/sysinfo.h>
#include <linux/kmod.h>
#include <linux/klist.h>
#include <asm/thread_info.h>
#include <net/genetlink.h>

#include "kimpl/lx_kshim.h"

extern int lx_printk(const char *fmt, ...);
extern int dup(int);
extern int dup2(int, int);
extern int pipe(int *);
extern int close(int);
extern long read(int, void *, unsigned long);

static int g_pass, g_total;
volatile int g_req_state = 1;

static void t(const char *name, int ok, const char *detail)
{
    g_total++;
    if (ok)
        g_pass++;
    lx_log("[shimtest] ");
    lx_log(name);
    lx_log(ok ? ": PASS " : ": FAIL ");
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

// %.*s and %*d must consume the width/precision arguments, not read the next
// argument as a pointer.
static void test_printk(void)
{
    char buf[128] = {0};
    int saved = dup(2);
    int p[2];
    if (saved < 0 || pipe(p) != 0) {
        t("printk star width", 0, "pipe failed");
        return;
    }
    dup2(p[1], 2);
    close(p[1]);
    lx_printk("%*.*s|%*d|%s", 6, 3, "abcdef", 4, 7, "tail");
    dup2(saved, 2);
    close(saved);
    long n = read(p[0], buf, sizeof(buf) - 1);
    close(p[0]);
    if (n < 0) n = 0;
    buf[n] = 0;
    int ok = strstr(buf, "   abc|7|tail") != NULL;
    t("printk star width/precision", ok, buf);
}

static void test_meminfo(void)
{
    struct sysinfo si;
    si_meminfo(&si);
    unsigned long long bytes = (unsigned long long)si.totalram * (unsigned long long)si.mem_unit;
    int ok = si.mem_unit == PAGE_SIZE && bytes == (2ull << 30);
    t("si_meminfo mem_unit", ok, "unit wrong or byte total wrong");
}

static void test_ktime(void)
{
    u64 a = (u64)ktime_get();
    lx_time_sleep_ns(25000000ull);
    u64 b = (u64)ktime_get();
    u64 d = b >= a ? b - a : 0;
    int ok = a > 1000000000ull && d >= 15000000ull && d <= 500000000ull;
    t("ktime_get on CLOCK_MONOTONIC", ok, "not the system monotonic clock");
}

// a callback that re-arms itself while timer_delete_sync waits for it must not
// leave the timer pending after timer_delete_sync returns.
static struct timer_list g_rearm_timer;
static volatile int g_rearm_started, g_rearm_go, g_rearm_rearmed;
static void rearm_fn(struct timer_list *tm)
{
    if (!g_rearm_rearmed) {
        __atomic_store_n(&g_rearm_started, 1, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&g_rearm_go, __ATOMIC_ACQUIRE))
            lx_os_yield();
        mod_timer(tm, jiffies + 200);
        __atomic_store_n(&g_rearm_rearmed, 1, __ATOMIC_RELEASE);
    }
}
static void rearm_helper(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&g_rearm_started, __ATOMIC_ACQUIRE))
        lx_os_yield();
    lx_os_sleep_ns(30000000ull);
    __atomic_store_n(&g_rearm_go, 1, __ATOMIC_RELEASE);
}
static void test_timer_delete_sync(void)
{
    timer_setup(&g_rearm_timer, rearm_fn, 0);
    g_rearm_started = g_rearm_go = g_rearm_rearmed = 0;
    mod_timer(&g_rearm_timer, jiffies + 1);
    lx_task_spawn("rearm-help", rearm_helper, NULL);
    timer_delete_sync(&g_rearm_timer);
    int pending = timer_pending(&g_rearm_timer);
    if (pending)
        timer_delete_sync(&g_rearm_timer);
    t("timer_delete_sync rearmed", !pending, "timer still pending");
}

// system_wq and system_unbound_wq need separate workers: work on one may wait
// for work queued on the other.
static struct work_struct g_ws_a, g_ws_b;
static volatile int g_ws_b_ran, g_ws_a_saw_b;
static void ws_a_fn(struct work_struct *w)
{
    (void)w;

    unsigned long long end = lx_uptime_ns() + 300000000ull;
    while (!__atomic_load_n(&g_ws_b_ran, __ATOMIC_ACQUIRE) && lx_uptime_ns() < end)
        lx_time_sleep_ns(1000000ull);
    __atomic_store_n(&g_ws_a_saw_b, __atomic_load_n(&g_ws_b_ran, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);
}
static void ws_b_fn(struct work_struct *w)
{
    (void)w;

    __atomic_store_n(&g_ws_b_ran, 1, __ATOMIC_RELEASE);
}
static void test_system_wqs(void)
{
    g_ws_b_ran = g_ws_a_saw_b = 0;
    INIT_WORK(&g_ws_a, ws_a_fn);
    INIT_WORK(&g_ws_b, ws_b_fn);
    queue_work(system_unbound_wq, &g_ws_a);
    queue_work(system_wq, &g_ws_b);
    flush_work(&g_ws_a);
    flush_work(&g_ws_b);
    t("system workqueues separate workers", g_ws_a_saw_b,
      "unbound work waited for system work that could not run");
}

// kthread_stop on a thread parked in kthread_parkme must unpark it first.
static volatile int g_park_thread_done;
static int park_thread_fn(void *arg)
{
    (void)arg;
    while (!kthread_should_stop()) {
        kthread_parkme();
        if (kthread_should_stop())
            break;
        lx_os_sleep_ns(1000000ull);
    }
    __atomic_store_n(&g_park_thread_done, 1, __ATOMIC_RELEASE);
    return 0;
}
static void stop_helper(void *arg)
{
    struct task_struct *k = arg;
    kthread_stop(k);
    __atomic_store_n(&g_park_thread_done, 2, __ATOMIC_RELEASE);
}
static void test_kthread_stop_parked(void)
{
    g_park_thread_done = 0;
    struct task_struct *k = kthread_create(park_thread_fn, NULL, "parktest");
    if (IS_ERR(k)) {
        t("kthread_stop unpark", 0, "kthread_create failed");
        return;
    }
    kthread_park(k);
    lx_task_spawn("stop-helper", stop_helper, k);
    int ok = wait_flag(&g_park_thread_done, 500000000ull) && g_park_thread_done == 2;
    t("kthread_stop unpark", ok, "kthread_stop hung on a parked thread");
}

// generic netlink: post_doit must not run when pre_doit fails.
static int g_gl_pre, g_gl_doit, g_gl_post;
static int gl_pre(const struct genl_split_ops *ops, struct sk_buff *skb,
                  struct genl_info *info)
{
    (void)ops; (void)skb; (void)info;
    g_gl_pre++;
    return -EPERM;
}
static int gl_doit(struct sk_buff *skb, struct genl_info *info)
{
    (void)skb; (void)info;
    g_gl_doit++;
    return 0;
}
static void gl_post(const struct genl_split_ops *ops, struct sk_buff *skb,
                    struct genl_info *info)
{
    (void)ops; (void)skb; (void)info;
    g_gl_post++;
}
static const struct genl_split_ops g_gl_ops[] = {
    { .cmd = 1, .pre_doit = gl_pre, .doit = gl_doit, .post_doit = gl_post },
};
static struct genl_family g_gl_fam = {
    .name = "shimtest",
    .version = 1,
    .maxattr = 0,
    .split_ops = g_gl_ops,
    .n_split_ops = 1,
};
static void test_genl_post(void)
{
    if (genl_register_family(&g_gl_fam) != 0) {
        t("genl pre_doit fail skips post_doit", 0, "register failed");
        return;
    }
    struct sk_buff *skb = alloc_skb(128, GFP_KERNEL);
    if (!skb) {
        t("genl pre_doit fail skips post_doit", 0, "skb failed");
        return;
    }
    void *h = genlmsg_put(skb, 0x1000, 1, &g_gl_fam, 0, 1);
    genlmsg_end(skb, h);
    int rc = lx_genl_doit("shimtest", skb);
    kfree_skb(skb);
    genl_unregister_family(&g_gl_fam);
    int ok = rc == -EPERM && g_gl_pre == 1 && g_gl_doit == 0 && g_gl_post == 0;
    t("genl pre_doit fail skips post_doit", ok, "post_doit ran after a failed pre_doit");
}

// a driver's set_current_state() must change the state schedule() reads;
// otherwise schedule() takes its TASK_RUNNING fast path and returns at once.
static volatile int g_state_ready, g_state_done;
static unsigned long long g_state_start, g_state_end;
static int state_thread(void *arg)
{
    (void)arg;
    set_current_state(TASK_UNINTERRUPTIBLE);
    g_state_start = lx_uptime_ns();
    __atomic_store_n(&g_state_ready, 1, __ATOMIC_RELEASE);
    schedule();
    g_state_end = lx_uptime_ns();
    __atomic_store_n(&g_state_done, 1, __ATOMIC_RELEASE);
    return 0;
}
static void test_set_current_state(void)
{
    __atomic_store_n(&g_req_state, 0, __ATOMIC_RELEASE);
    g_state_ready = g_state_done = 0;
    g_state_start = g_state_end = 0;
    struct lx_task *k = lx_task_spawn("statetest", state_thread, NULL);
    if (!k) {
        t("set_current_state reaches schedule", 0, "lx_task_spawn failed");
        return;
    }
    int ready = wait_flag(&g_state_ready, 500000000ull);
    lx_time_sleep_ns(50000000ull);
    lx_task_wake(k);
    wait_flag(&g_state_done, 500000000ull);
    unsigned long long d = g_state_end > g_state_start ? g_state_end - g_state_start : 0;
    int ok = ready && g_state_done && d >= 30000000ull && d <= 500000000ull;
    lx_log("[shimtest] state wait ms=");
    lx_log_u((unsigned long)(d / 1000000ull));
    lx_log("\n");
    t("set_current_state reaches schedule", ok, "schedule returned before the wake");
}

// a served drm wait whose caller is abandoned must leave schedule() with
// TIF_SIGPENDING set, not block forever. kdri_request_state is the weak hook
// lx_sync checks; the test supplies it.
int kdri_request_state(void) { return __atomic_load_n(&g_req_state, __ATOMIC_ACQUIRE); }
static volatile int g_park_left, g_park_sig;
static int checked_park_thread(void *arg)
{
    (void)arg;
    struct task_struct *ts = lx_task_ts(lx_current());
    if (ts)
        WRITE_ONCE(ts->__state, TASK_INTERRUPTIBLE);
    schedule();
    ts = lx_task_ts(lx_current());
    __atomic_store_n(&g_park_sig, ts && test_tsk_thread_flag(ts, TIF_SIGPENDING),
                     __ATOMIC_RELEASE);
    __atomic_store_n(&g_park_left, 1, __ATOMIC_RELEASE);
    return 0;
}
static void abandon_helper(void *arg)
{
    (void)arg;
    lx_os_sleep_ns(50000000ull);
    __atomic_store_n(&g_req_state, 2, __ATOMIC_RELEASE);
}
static void test_checked_park(void)
{
    g_req_state = 1;
    g_park_left = g_park_sig = 0;
    lx_task_spawn("checked-park", checked_park_thread, NULL);
    lx_task_spawn("abandon", abandon_helper, NULL);
    int ok = wait_flag(&g_park_left, 1000000000ull) && g_park_sig;
    lx_log("[shimtest] checked park: left=");
    lx_log_u((unsigned long)g_park_left);
    lx_log(" sig=");
    lx_log_u((unsigned long)g_park_sig);
    lx_log("\n");
    t("abandoned wait returns signaled", ok, "schedule stayed parked");
}

// an uninterruptible wait must not take the abandoned-caller early return:
// it has to park until its timeout instead of spinning.
static volatile int g_ut_done, g_ut_sig;
static volatile unsigned long g_ut_ret, g_ut_ms;
static int uninterruptible_timeout_thread(void *arg)
{
    (void)arg;
    struct task_struct *ts = lx_task_ts(lx_current());
    if (ts)
        WRITE_ONCE(ts->__state, TASK_UNINTERRUPTIBLE);
    unsigned long long t0 = lx_uptime_ns();
    g_ut_ret = schedule_timeout(usecs_to_jiffies(150000));
    unsigned long long t1 = lx_uptime_ns();
    g_ut_ms = (unsigned long)((t1 - t0) / 1000000ull);
    ts = lx_task_ts(lx_current());
    g_ut_sig = ts && test_tsk_thread_flag(ts, TIF_SIGPENDING);
    __atomic_store_n(&g_ut_done, 1, __ATOMIC_RELEASE);
    return 0;
}
static void test_uninterruptible_timeout(void)
{
    g_req_state = 2;
    g_ut_done = g_ut_sig = 0;
    g_ut_ret = 1; g_ut_ms = 0;
    lx_task_spawn("ut-timeout", uninterruptible_timeout_thread, NULL);
    int ok = wait_flag(&g_ut_done, 1000000000ull) && g_ut_ms >= 80 &&
             g_ut_ms <= 1000 && !g_ut_sig && g_ut_ret == 0;
    lx_log("[shimtest] uninterruptible timeout ms=");
    lx_log_u(g_ut_ms);
    lx_log(" sig=");
    lx_log_u((unsigned long)g_ut_sig);
    lx_log("\n");
    t("uninterruptible wait times out", ok, "returned early or signaled");
}

// klist_remove stores the waiting task in waiter.process; with the shared dummy
// current its wake went nowhere and the waiter hung.
static struct klist g_kl;
static struct klist_node g_kn;
static struct klist_iter g_kl_it;
static volatile int g_kl_done, g_kl_started;
static int klist_remove_thread(void *arg)
{
    (void)arg;
    __atomic_store_n(&g_kl_started, 1, __ATOMIC_RELEASE);
    klist_remove(&g_kn);
    __atomic_store_n(&g_kl_done, 1, __ATOMIC_RELEASE);
    return 0;
}
static void klist_release_helper(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&g_kl_started, __ATOMIC_ACQUIRE))
        lx_time_sleep_ns(1000000ull);
    lx_os_sleep_ns(200000000ull);
    klist_iter_exit(&g_kl_it);
}
static void test_klist_remove(void)
{
    klist_init(&g_kl, NULL, NULL);
    klist_add_tail(&g_kn, &g_kl);
    klist_iter_init(&g_kl, &g_kl_it);
    struct klist_node *held = klist_next(&g_kl_it);
    g_kl_done = 0;
    g_kl_started = 0;
    if (!held) {
        t("klist_remove wakes its waiter", 0, "klist_next failed");
        return;
    }
    lx_task_spawn("klist-rm", klist_remove_thread, NULL);
    lx_task_spawn("klist-rel", klist_release_helper, NULL);
    int ok = wait_flag(&g_kl_done, 1500000000ull);
    t("klist_remove wakes its waiter", ok, "klist_remove stayed parked");
}

int kld_test_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    lx_log("[shimtest] lx_emul hand shim tests\n");
    test_printk();
    test_meminfo();
    test_ktime();
    test_timer_delete_sync();
    test_system_wqs();
    test_kthread_stop_parked();
    test_genl_post();
    test_checked_park();
    test_uninterruptible_timeout();
    test_klist_remove();
    test_set_current_state();
    lx_log("[shimtest] ");
    lx_log_u((unsigned long)g_pass);
    lx_log("/");
    lx_log_u((unsigned long)g_total);
    lx_log(g_pass == g_total ? " PASS\n" : " FAIL\n");
    return g_pass == g_total ? 0 : 1;
}

// end of file.

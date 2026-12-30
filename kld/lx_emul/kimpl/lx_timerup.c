// lx_emul: the bottom layer under the upstream kernel/time/timer.c core.
//
// kernel/time/timer.c is the real, unmodified timer wheel: it owns
// timer_list, mod_timer/add_timer_on/timer_delete_sync, msleep,
// schedule_timeout and update_process_times. What it expects from the platform
// is small and fixed, and this file is exactly that:
//
//   softirq      open_softirq / raise_softirq* and a runner. The container has
//                no softirq thread and no IRQ tail, so the tick thread below
//                drains the pending vector inline.
//   tick         the container has no clock-event device. The tick thread
//                advances jiffies and runs the timer softirq once per HZ
//                period - a plain periodic tick, which is the exact model the
//                timer wheel is written for.
//   nohz/tmigr   one cpu and no idle tick, so every timer-migration entry
//                point is the single-cpu answer: there is no remote event.
//   scheduler    update_process_tick's accounting hooks are no-ops; the
//                container accounts nothing to tasks.
//
// jiffies itself stays in lx_data.c and is advanced by lx_time.c.
//

#include <linux/kernel.h>
#include <linux/interrupt.h>
#include <linux/init.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/sched.h>
#include <linux/sched/nohz.h>
#include <linux/kernel_stat.h>
#include <linux/posix-timers.h>
#include <linux/rcupdate.h>
#include <linux/irq_work.h>
#include <kernel/time/timer_migration.h>

#include "lx_kshim.h"

// softirq
// one vector per container (one cpu). the bits are raised by timer.c's
// next_timer_interrupt and drained by the tick thread, in order.
static struct softirq_action lx_softirq_vec[NR_SOFTIRQS];
static volatile unsigned int lx_softirq_pending;

void open_softirq(int nr, void (*action)(void))
{
    if (nr >= 0 && nr < NR_SOFTIRQS)
        lx_softirq_vec[nr].action = action;
}

void raise_softirq_irqoff(unsigned int nr)
{
    __atomic_fetch_or(&lx_softirq_pending, 1u << nr, __ATOMIC_RELEASE);
}

// no softirqd thread: the tick thread is the only runner, and it notices the
// new bit on its next pass (<= one jiffy).
void raise_softirq(unsigned int nr)
{
    raise_softirq_irqoff(nr);
}

// run every pending vector, bracketed with the shim's softirq context so
// in_softirq()/local_bh counters behave the way callbacks expect. a handler may
// re-raise (the timer wheel does when the next timer is one jiffy out), so
// drain a bounded number of passes.
static void lx_softirq_run(void)
{
    for (int pass = 0; pass < 10; pass++) {
        unsigned int pend = __atomic_exchange_n(&lx_softirq_pending, 0,
                                                __ATOMIC_ACQ_REL);
        if (!pend)
            return;
        for (int i = 0; i < NR_SOFTIRQS; i++) {
            if (!(pend & (1u << i)))
                continue;
            void (*fn)(void) = lx_softirq_vec[i].action;
            if (!fn)
                continue;
            lx_softirq_enter();
            fn();
            lx_softirq_exit();
        }
    }
}

// a periodic tick at HZ (1000) advances jiffies and runs the timer softirq. an empty wheel
// still costs one wake per period, keeping new timers within a jiffy without a reprogram hook.
static struct lx_task *lx_tick_task;

static int lx_tick_thread(void *arg)
{
    (void)arg;
    lx_log("[lx_timer] periodic tick online (HZ=1000)\n");
    for (;;) {
        lx_jiffies_update();
        /* the low-res hrtimer queues ride this tick (stage 3c): run them the way
         * a real timer interrupt's run_local_timers() would, before the timer
         * wheel, then drain whatever softirq either one raised. */
        hrtimer_run_queues();
        raise_softirq_irqoff(TIMER_SOFTIRQ);
        lx_softirq_run();
        lx_time_sleep_ns(1000000ull);
    }
    return 0;
}

// called from lx_corelib_init(), before any driver init: init_timers() is
// init/main.c's job on a real boot. the wheel must exist before the first
// mod_timer, and the tick thread must start only after the softirq handler is
// registered.
void lx_timers_start(void)
{
    lx_jiffies_update();
    init_timers();
#ifdef KLD_HRT_UPSTREAM
    // init/main.c calls hrtimers_init() right after init_timers(): cpu 0's base
    // must be prepared and online, and the HRTIMER_SOFTIRQ handler registered,
    // before the tick thread below starts expiring the hrtimer queues.
    lx_hrtimer_start();
#endif
    if (!__atomic_load_n(&lx_tick_task, __ATOMIC_ACQUIRE))
        __atomic_store_n(&lx_tick_task,
                         lx_task_spawn("kld-tick", lx_tick_thread, NULL),
                         __ATOMIC_RELEASE);
}

// timer.c's msleep and usleep path needs these three when the upstream hrtimer core is not
// linked. schedule_hrtimeout_range sleeps on the monotonic clock and never returns early.
#ifndef KLD_HRT_UPSTREAM
u64 hrtimer_get_next_event(void)
{
    return KTIME_MAX;
}

void hrtimer_run_queues(void)
{
}

int schedule_hrtimeout_range(ktime_t *expires, u64 delta,
                             const enum hrtimer_mode mode)
{
    u64 exp = (u64)*expires;
    (void)delta;   // slack: returning later than the deadline is allowed
    if (mode & HRTIMER_MODE_REL)
        exp += lx_mono_ns();
    for (;;) {
        u64 now = lx_mono_ns();
        if (now >= exp)
            break;
        u64 rem = exp - now;
        if (rem > 1000000000ull)
            rem = 1000000000ull;
        lx_time_sleep_ns(rem);
    }
    return 0;
}
#endif // !KLD_HRT_UPSTREAM

// tick/scheduler accounting hooks
// timer.c's update_process_times() is only called from a real tick handler,
// which the container does not have. The tick thread drains the wheel directly,
// so these remain real no-ops rather than stubs that abort if a future tick
// path ever calls them.
void account_process_tick(struct task_struct *p, int user_tick)
{
    (void)p; (void)user_tick;
}

void sched_tick(void)
{
}

void run_posix_cpu_timers(void)
{
}

void posix_cputimers_init_work(void)
{
}

void rcu_sched_clock_irq(int user)
{
    (void)user;
}

void irq_work_tick(void)
{
}

// the timer wheel asks whether it must wake an idle cpu: nothing here is idle
// or remote, so the answer is silence.
void wake_up_nohz_cpu(int cpu)
{
    (void)cpu;
}

// kernel/time/tick-internal.h: read by timer.c's sysctl work. no nohz tick in
// the container, so it is permanently off.
unsigned long tick_nohz_active;

// one cpu and no remote events: returning the candidate expiry matches the !SMP fallback,
// so the local wheel sees every timer and nothing migrates.
u64 tmigr_cpu_new_timer(u64 nextevt)  { return nextevt; }
u64 tmigr_cpu_deactivate(u64 nextevt) { return nextevt; }
u64 tmigr_quick_check(u64 nextevt)    { return nextevt; }
void tmigr_handle_remote(void)        { }
bool tmigr_requires_handle_remote(void) { return false; }
void tmigr_cpu_activate(void)         { }

// end of file.

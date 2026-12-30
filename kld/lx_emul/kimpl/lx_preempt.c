// lx_preempt: storage for the per-thread preempt count.
//
// one word per container thread, initialised to PREEMPT_ENABLED exactly like a
// boot cpu's pcpu_hot.preempt_count. the accessors live in the shim's
// asm/preempt.h so every inline preempt_disable/enable, local_bh_disable and
// this_cpu read of the count sees the calling thread's word.

#include <asm/preempt.h>
#include <linux/preempt.h>
#include <linux/jiffies.h>
#include "lx_kshim.h"

__thread volatile int lx_preempt_count_word = (int)PREEMPT_ENABLED;

volatile unsigned long lx_softirq_bad_after;

// kernel/sched/core.c migrate_disable()/migrate_enable(): a nesting section
// that keeps the task on its cpu. The container's threads are pthreads that
// the host scheduler may move, but between a non-zero preempt count and its
// enable the thread is not slept, so the observable contract here is the
// per-thread depth plus the preempt count (this_cpu readers rely on that).
// A __thread word, because `current` is the one shared dummy task (lx_sched.c).
static __thread unsigned short lx_migration_disabled;

void migrate_disable(void)
{
    if (lx_migration_disabled) {
        lx_migration_disabled++;
        return;
    }
    preempt_disable();
    lx_migration_disabled = 1;
}

void migrate_enable(void)
{
    if (lx_migration_disabled > 1) {
        lx_migration_disabled--;
        return;
    }
    lx_migration_disabled = 0;
    preempt_enable();
}

void lx_softirq_enter(void)
{
    if (lx_stats_on()) {
        unsigned long long now_ns = lx_uptime_ns();
        unsigned long long j_ns =
            (unsigned long long)(jiffies - INITIAL_JIFFIES) * (1000000000ull / HZ);
        lx_stats_jiffies(now_ns > j_ns ? now_ns - j_ns : 0);
    }
    preempt_count_add(SOFTIRQ_OFFSET);
}

void lx_softirq_exit(void)
{
    preempt_count_sub(SOFTIRQ_OFFSET);
    if (preempt_count() != 0)
        lx_softirq_bad_after++;
}

// end of file.

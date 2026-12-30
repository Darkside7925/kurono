
#include <linux/kernel.h>
#include <linux/cpumask.h>
#include <linux/nodemask.h>
#include <linux/topology.h>
#include <linux/sched.h>
#include <linux/sched/topology.h>
#include <linux/sched/isolation.h>
#include <linux/kthread.h>
#include <linux/rcuwait.h>
#include <linux/irq_work.h>
#include <linux/cpu.h>
#include <linux/bitmap.h>
#include <linux/uaccess.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/moduleparam.h>
#include <linux/interrupt.h>
#include <asm/smp.h>

#include "lx_kshim.h"

// one-cpu topology DATA
// __cpu_online_mask/__cpu_possible_mask/__cpu_active_mask/nr_cpu_ids live in
// lx_data.c (they are generic, not workqueue-specific). cpumask_of(cpu)'s
// cpu_bit_bitmap is there too: it is generic kernel/cpu.c data, and a two-row
// copy here duplicated it for every container that filters this file in.

// x86's topology_sibling_cpumask() is per_cpu(cpu_sibling_map, cpu).
DEFINE_PER_CPU_READ_MOSTLY(cpumask_var_t, cpu_sibling_map);

unsigned int nr_node_ids = 1;
cpumask_var_t node_to_cpumask_map[MAX_NUMNODES];

// workqueue_init() derives the cpu-intensive threshold from this; the value
// itself only has to be nonzero (lx_time.c's delays do not use it).
unsigned long loops_per_jiffy = 1;

// housekeeping
// CONFIG_CPU_ISOLATION is on in the pinned config, so these are real calls.
// one cpu, nothing isolated.
int housekeeping_any_cpu(enum hk_type type)
{
    (void)type;
    return 0;
}

const struct cpumask *housekeeping_cpumask(enum hk_type type)
{
    (void)type;
    return cpu_possible_mask;
}

bool housekeeping_enabled(enum hk_type type)
{
    (void)type;
    return true;
}

bool housekeeping_test_cpu(int cpu, enum hk_type type)
{
    (void)type;
    return cpu == 0;
}

// kernel/cgroup/cpuset.c: the cgroup cpuset controller marks CPUs isolated for
// realtime/housekeeping purposes. this is the CONFIG_CPUSETS=y path, and the
// container has no cgroup controller at all, so no cpu is cpuset-isolated -
// the same truth as the !CONFIG_CPUSETS inline. lib/group_cpus.c (used by the
// block mq cpu map) consults it through cpu_is_isolated().
bool cpuset_cpu_is_isolated(int cpu)
{
    (void)cpu;
    return false;
}

// cpu hotplug / sharing
void cpus_read_lock(void) { }
void cpus_read_unlock(void) { }

bool cpus_share_cache(int this_cpu, int that_cpu)
{
    return this_cpu == that_cpu;
}

unsigned int cpumask_any_and_distribute(const struct cpumask *src1p,
                                        const struct cpumask *src2p)
{
    return cpumask_first_and(src1p, src2p);
}

// scheduler hooks
void set_user_nice(struct task_struct *p, long nice)
{
    (void)p; (void)nice;
}

int set_cpus_allowed_ptr(struct task_struct *p, const struct cpumask *new_mask)
{
    (void)p; (void)new_mask;
    return 0;
}

// rcuwait is a single waiter task; workqueue uses it for its release worker.
// the task pointer is the real per-thread task in workqueue TUs (shim-timer),
// so wake_up_process reaches the same lx_task schedule() parks.
int rcuwait_wake_up(struct rcuwait *w)
{
    struct task_struct *task = READ_ONCE(w->task);
    if (!task)
        return 0;
    return wake_up_process(task);
}

void finish_rcuwait(struct rcuwait *w)
{
    rcu_assign_pointer(w->task, NULL);
}

// kthread helpers workqueue calls on its own workers
void *kthread_data(struct task_struct *k)
{
    return lx_task_arg(k);
}

void *kthread_probe_data(struct task_struct *k)
{
    return lx_task_arg(k);
}

void kthread_bind_mask(struct task_struct *k, const struct cpumask *mask)
{
    (void)k; (void)mask;
}

void kthread_set_per_cpu(struct task_struct *k, int cpu)
{
    (void)k; (void)cpu;
}

int kthread_stop_put(struct task_struct *k)
{
    int rc = kthread_stop(k);
    return rc;
}

// irq work
// see the file comment: on one cpu kick_bh_pool() raises the softirq itself, so this path is not
// taken. Running the callback inline is correct for the only user, which just raises a softirq.
bool irq_work_queue_on(struct irq_work *work, int cpu)
{
    (void)cpu;
    if (work && work->func)
        work->func(work);
    return true;
}

// misc kernel services workqueue references
// copy_from_kernel_nofault moved to lx_corehelpers.c: every family needs it
// (405 drivers reference it), not only the workqueue ones.

void __printk_deferred_enter(void) { }
void __printk_deferred_exit(void) { }

// module_param_named(..., ulong) stores this pointer. The ops live in lx_data.c, which every family
// compiles, and a second definition here would collide with the copy in lx_drm_data.c.

// lib/string.c owns strncasecmp upstream and is deliberately not imported (it
// would also define strcpy/strcmp that musl owns in the container). workqueue's
// default_affinity_scope parameter still needs it. the ACPICA families already
// get this implementation from lx_acpi_power.c.
#ifndef KLD_ACPI_BUILD
int strncasecmp(const char *s1, const char *s2, size_t n)
{
    while (n--) {
        unsigned char c1 = (unsigned char)*s1++;
        unsigned char c2 = (unsigned char)*s2++;
        if (c1 != c2) {
            if (c1 >= 'A' && c1 <= 'Z')
                c1 = (unsigned char)(c1 + ('a' - 'A'));
            if (c2 >= 'A' && c2 <= 'Z')
                c2 = (unsigned char)(c2 + ('a' - 'A'));
            if (c1 != c2)
                return (int)c1 - (int)c2;
        }
        if (!c1)
            break;
    }
    return 0;
}
#endif

// bitmap list parsing (cpulist_parse for workqueue.unbound_cpus=). The __setup() entry keeps
// the reference alive even though the container never parses a kernel command line through
// it. A real parser avoids importing lib/bitmap-str.c and its string dependencies.
static unsigned long lx_dec(const char **pp, bool *ok)
{
    const char *p = *pp;
    unsigned long v = 0;
    *ok = false;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (unsigned long)(*p - '0');
        p++;
        *ok = true;
    }
    *pp = p;
    return v;
}

int bitmap_parselist(const char *buf, unsigned long *maskp, int nmaskbits)
{
    bitmap_zero(maskp, nmaskbits);
    while (*buf) {
        bool ok;
        unsigned long start, end;
        while (*buf == ' ' || *buf == '\t')
            buf++;
        if (!*buf)
            break;
        start = lx_dec(&buf, &ok);
        if (!ok)
            return -EINVAL;
        end = start;
        if (*buf == '-') {
            buf++;
            end = lx_dec(&buf, &ok);
            if (!ok)
                return -EINVAL;
        }
        if (end < start || end >= (unsigned long)nmaskbits)
            return -EINVAL;
        for (unsigned long i = start; i <= end; i++)
            set_bit(i, maskp);
        while (*buf == ' ' || *buf == '\t')
            buf++;
        if (*buf == ',') {
            buf++;
            continue;
        }
        if (*buf)
            return -EINVAL;
    }
    return 0;
}

// kernel/softirq.c is not imported, so BH workqueues would never run. these two handlers cover
// the missing half; the tick thread's softirq runner drains the raised vector.
extern void workqueue_softirq_action(bool highpri);

static void lx_bh_softirq_normal(void)
{
    workqueue_softirq_action(false);
}

static void lx_bh_softirq_highpri(void)
{
    workqueue_softirq_action(true);
}

// bring-up
// init/main.c's three-stage order, on one cpu. called from lx_corelib_init
// after the timer core and before any driver init.
void lx_workqueue_core_start(void)
{
    static int done;
    if (done)
        return;
    done = 1;

    cpumask_set_cpu(0, cpumask_of_node(0));
    cpumask_set_cpu(0, per_cpu(cpu_sibling_map, 0));

    workqueue_init_early();
    open_softirq(TASKLET_SOFTIRQ, lx_bh_softirq_normal);
    open_softirq(HI_SOFTIRQ, lx_bh_softirq_highpri);
    workqueue_init();
    workqueue_init_topology();
}

// end of file.

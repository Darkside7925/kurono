// kernel functions i915 reaches once its gt is alive: contexts, waits and resets. the
// display path never calls them.
#include <linux/kernel.h>
#include <linux/jiffies.h>
#include <linux/sched.h>
#include <linux/delay.h>
#include <linux/wait_bit.h>
#include <linux/workqueue.h>
#include <linux/rcupdate.h>
#include <linux/srcu.h>
#include <linux/interrupt.h>
#include <linux/stop_machine.h>
#include <linux/cpufreq.h>
#include <linux/pagemap.h>
#include <linux/shmem_fs.h>
#include <linux/anon_inodes.h>
#include <linux/module.h>

unsigned long nsecs_to_jiffies(u64 n)
{
    return (unsigned long)nsecs_to_jiffies64(n);
}

// the page behind a shmem file (context images, gsc and huc copies)
struct page *shmem_read_mapping_page_gfp(struct address_space *mapping, pgoff_t index, gfp_t gfp)
{
    struct folio *f = shmem_read_folio_gfp(mapping, index, gfp);
    return IS_ERR(f) ? ERR_CAST(f) : folio_page(f, index - f->index);
}

void synchronize_srcu_expedited(struct srcu_struct *ssp)
{
    synchronize_srcu(ssp);
}

bool synchronize_hardirq(unsigned int irq)
{
    synchronize_irq(irq);        // waits for a running handler, which is all the callers need
    return true;
}

static void rcu_work_ready(struct rcu_head *h)
{
    struct rcu_work *w = container_of(h, struct rcu_work, rcu);
    queue_work_on(WORK_CPU_UNBOUND, w->wq, &w->work);
}

bool queue_rcu_work(struct workqueue_struct *wq, struct rcu_work *w)
{
    if (test_and_set_bit(WORK_STRUCT_PENDING_BIT, work_data_bits(&w->work)))
        return false;
    clear_bit(WORK_STRUCT_PENDING_BIT, work_data_bits(&w->work));
    w->wq = wq;
    call_rcu(&w->rcu, rcu_work_ready);
    return true;
}

// the bit belongs to a reset in progress; a 1 ms poll needs no waitqueue and cannot lose a wake
int out_of_line_wait_on_bit(void *word, int bit, wait_bit_action_f *action, unsigned int mode)
{
    while (test_bit(bit, (unsigned long *)word)) {
        if (signal_pending_state(mode, current))
            return -EINTR;
        usleep_range(1000, 1100);
    }
    return 0;
}

void wake_up_bit(void *word, int bit)
{
}

// one address space, and the callers only want nobody else inside fn
int stop_machine(cpu_stop_fn_t fn, void *data, const struct cpumask *cpus)
{
    static DEFINE_MUTEX(one);
    int rc;
    mutex_lock(&one);
    rc = fn(data);
    mutex_unlock(&one);
    return rc;
}

// no cpufreq driver in a container: upstream answers NULL then too, and i915 uses the tsc rate
struct cpufreq_policy *cpufreq_cpu_get(unsigned int cpu)
{
    return NULL;
}
void cpufreq_cpu_put(struct cpufreq_policy *policy)
{
}

// no other module is loaded next to i915
void *__symbol_get(const char *symbol)
{
    return NULL;
}
void __symbol_put(const char *symbol)
{
}

// i915 perf streams: their fd reads and polls inside the container, which /dev/dri cannot serve. refused, or
// one program that asks would end the driver for everybody.
int anon_inode_getfd(const char *name, const struct file_operations *fops, void *priv, int flags)
{
    return -EOPNOTSUPP;
}

int __cond_resched_lock(spinlock_t *lock)
{
    return 0;
}

// userptr needs the caller's own pages in the container (mmu notifiers, page pinning): refused like a kernel
// without CONFIG_DRM_I915_USERPTR. Mesa then copies instead.
long kdri_family_refuse(unsigned int cmd)
{
    switch (cmd & 0xFF) {
    case 0x40 + 0x33:            // DRM_I915_GEM_USERPTR
    case 0x40 + 0x36:            // DRM_I915_PERF_OPEN
    case 0x40 + 0x37:            // DRM_I915_PERF_ADD_CONFIG
    case 0x40 + 0x38:            // DRM_I915_PERF_REMOVE_CONFIG
        return -ENODEV;
    }
    return 0;
}

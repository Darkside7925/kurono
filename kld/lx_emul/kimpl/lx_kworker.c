// lx_emul: the kthread worker API on the container's threads.
//
// Moved out of lx_drm_kapi.c (where it was drm-family-only) because the
// upstream workqueue core and any driver that uses kthread_work need it in
// every family. Semantics are unchanged: a worker is one real container
// thread that drains a FIFO of kthread_work; flush is a completion work item;
// cancel unlinks and then flushes.
//
// end

#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/workqueue.h>
#include <linux/completion.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "lx_kshim.h"

static int lx_kworker_fn(void *arg)
{
    struct kthread_worker *w = arg;
    for (;;) {
        struct kthread_work *work = NULL;
        if (kthread_should_stop())
            break;
        raw_spin_lock_irq(&w->lock);
        if (!list_empty(&w->work_list)) {
            work = list_first_entry(&w->work_list, struct kthread_work, node);
            list_del_init(&work->node);
        }
        w->current_work = work;
        raw_spin_unlock_irq(&w->lock);
        if (work) {
            work->func(work);
            raw_spin_lock_irq(&w->lock);
            w->current_work = NULL;
            raw_spin_unlock_irq(&w->lock);
            continue;
        }
        lx_task_park(-1);
    }
    return 0;
}

#ifdef KLD_LX618
#undef kthread_create_worker
struct kthread_worker *kthread_create_worker_on_node(unsigned int flags, int node, const char namefmt[], ...)
#else
struct kthread_worker *kthread_create_worker(unsigned int flags, const char namefmt[], ...)
#endif
{
    char name[TASK_COMM_LEN];
    va_list ap;
    struct kthread_worker *w = kzalloc(sizeof(*w), GFP_KERNEL);
    struct task_struct *t;
    if (!w)
        return ERR_PTR(-ENOMEM);
    w->flags = flags;
    raw_spin_lock_init(&w->lock);
    INIT_LIST_HEAD(&w->work_list);
    INIT_LIST_HEAD(&w->delayed_work_list);
    va_start(ap, namefmt);
    vsnprintf(name, sizeof(name), namefmt, ap);
    va_end(ap);
    t = kthread_create_on_node(lx_kworker_fn, w, NUMA_NO_NODE, "%s", name);
    if (IS_ERR(t)) {
        kfree(w);
        return ERR_CAST(t);
    }
    w->task = t;
    wake_up_process(t);
    return w;
}

bool kthread_queue_work(struct kthread_worker *worker, struct kthread_work *work)
{
    unsigned long flags;
    bool ret = false;
    raw_spin_lock_irqsave(&worker->lock, flags);
    if (list_empty(&work->node) && !work->canceling) {
        work->worker = worker;
        list_add_tail(&work->node, &worker->work_list);
        ret = true;
    }
    raw_spin_unlock_irqrestore(&worker->lock, flags);
    if (ret)
        wake_up_process(worker->task);
    return ret;
}

struct lx_kflush { struct kthread_work work; struct completion done; };
static void lx_kflush_fn(struct kthread_work *work)
{
    complete(&container_of(work, struct lx_kflush, work)->done);
}

void kthread_flush_worker(struct kthread_worker *worker)
{
    struct lx_kflush f;
    kthread_init_work(&f.work, lx_kflush_fn);
    init_completion(&f.done);
    kthread_queue_work(worker, &f.work);
    wait_for_completion(&f.done);
}

// waits for the work if it is queued or running; works queued behind it are
// not waited for (upstream inserts the barrier right after it, same effect for
// the work itself).
void kthread_flush_work(struct kthread_work *work)
{
    struct kthread_worker *w = work->worker;
    bool busy;
    if (!w)
        return;
    for (;;) {
        raw_spin_lock_irq(&w->lock);
        busy = !list_empty(&work->node) || w->current_work == work;
        raw_spin_unlock_irq(&w->lock);
        if (!busy)
            return;
        lx_os_yield();
    }
}

bool kthread_cancel_work_sync(struct kthread_work *work)
{
    struct kthread_worker *w = work->worker;
    bool pending = false;
    if (!w)
        return false;
    raw_spin_lock_irq(&w->lock);
    work->canceling++;
    if (!list_empty(&work->node)) {
        list_del_init(&work->node);
        pending = true;
    }
    raw_spin_unlock_irq(&w->lock);
    kthread_flush_work(work);
    raw_spin_lock_irq(&w->lock);
    work->canceling--;
    raw_spin_unlock_irq(&w->lock);
    return pending;
}

void kthread_destroy_worker(struct kthread_worker *worker)
{
    kthread_flush_worker(worker);
    kthread_stop(worker->task);
    kfree(worker);
}

// end of file.

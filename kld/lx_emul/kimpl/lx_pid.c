// lx_emul: the pid helpers, shared by every family. There is one address space and a few shim threads.
// The container has no pid namespace and no pid bitmap. Drivers call these while they record who
// opened a device (sound/core/ pcm_native.c stores get_task_pid() in the substream and releases it
// with put_pid() when the stream closes). The answer only has to name a live task and must not leak.

#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/pid.h>

#include "lx_kshim.h"

struct task_struct *pid_task(struct pid *pid, enum pid_type type)
{
    (void)pid; (void)type;
    return lx_task_ts(lx_current());
}

pid_t pid_vnr(struct pid *pid)
{
    (void)pid;
    return (pid_t)lx_os_gettid();
}

pid_t __task_pid_nr_ns(struct task_struct *task, enum pid_type type,
                       struct pid_namespace *ns)
{
    (void)task; (void)type; (void)ns;
    return (pid_t)lx_os_gettid();
}

void put_pid(struct pid *pid)
{
    (void)pid;
}

struct pid *get_task_pid(struct task_struct *task, enum pid_type type)
{
    (void)task; (void)type;
    return NULL;
}

// end of file.

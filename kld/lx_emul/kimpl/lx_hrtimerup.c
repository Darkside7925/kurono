// lx_emul: the bottom layer under the upstream kernel/time/hrtimer.c core.
//
// hrtimer.c is compiled in the LOW-RES view (see lx_undef_hrtimer.h): the
// container has no clock-event device, so there is no high-resolution mode and
// no programmable oneshot event. The periodic tick thread in lx_timerup.c calls
// the real hrtimer_run_queues() once per HZ, which expires whatever is due and
// raises HRTIMER_SOFTIRQ for the soft bases; the same thread drains that vector.
// The answers below are the exact ones a one-cpu, no-clockevent kernel gives:
//
//   clock events   tick_program_event / tick_init_highres /
//                  tick_check_oneshot_change / tick_setup_sched_timer are not
//                  referenced at all in this view (the !ONESHOT/!HIGHRES
//                  inlines in tick-internal.h take over). Nothing to write.
//   retrigger      clock_was_set() fans retrigger_next_event() out over the
//                  online cpus with smp_call_function_many(); on one cpu that
//                  is a single inline call, and smp_call_function_single* are
//                  the same inline answer (the "remote" cpu is always this one).
//   timekeeping    ktime_get_update_offsets_now(): no timekeeper core, so the
//                  monotonic clock is lx_mono_ns() and the realtime/boottime/
//                  tai offsets are the zero the shim's ktime_get_real etc. add.
//   timespec copy  get/put_timespec64 and the 32-bit variants over memcpy: the
//                  only callers are the nanosleep copyin/copyout, and user
//                  pointers are host pointers in a container.
//
// hrtimers_prepare_cpu()/hrtimers_cpu_starting() (init/main.c's hrtimers_init)
// are driven from lx_hrtimer_start(), called from lx_corelib_init() right after
// the timer wheel.

#include <linux/kernel.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/tick.h>
#include <linux/smp.h>
#include <linux/sched.h>
#include <linux/sched/nohz.h>
#include <linux/restart_block.h>
#include <linux/compat.h>
#include <linux/uaccess.h>
#include <linux/time64.h>
#include <linux/string.h>
#include <linux/kstrtox.h>
#include <linux/interrupt.h>

#include "lx_kshim.h"

// one-cpu smp fan-out
// clock_was_set() iterates online cpus and asks every other one to retrigger;
// migration and the nanosleep restart path call the single variants. one cpu
// means "remote" is always this cpu, so run the callback inline and claim it
// ran. func is never NULL here (upstream always passes a real helper).
int smp_call_function_single(int cpu, smp_call_func_t func, void *info, int wait)
{
    (void)cpu; (void)wait;
    func(info);
    return 0;
}

int smp_call_function_single_async(int cpu, struct __call_single_data *csd)
{
    (void)cpu;
    if (csd && csd->func)
        csd->func(csd->info);
    return 0;
}

void smp_call_function_many(const struct cpumask *mask, smp_call_func_t func,
                            void *info, bool wait)
{
    (void)wait;
    // cpumask_empty() on the retrigger mask means "no cpu needs it"; a set mask
    // here can only be cpu 0, so honour it by running inline.
    if (!mask || !cpumask_empty(mask))
        func(info);
}

// timekeeping for hrtimer_update_base(). monotonic time comes from lx_mono_ns and all
// offsets are zero, so the sequence word never changes the answer.
ktime_t ktime_get_update_offsets_now(unsigned int *cwsseq, ktime_t *offs_real,
                                     ktime_t *offs_boot, ktime_t *offs_tai)
{
    (void)cwsseq;
    if (offs_real)
        *offs_real = 0;
    if (offs_boot)
        *offs_boot = 0;
    if (offs_tai)
        *offs_tai = 0;
    return (ktime_t)lx_mono_ns();
}

// scheduler hook for add_timer_on / hrtimer start
// hrtimer_suitable_target() asks which cpu should host a remote timer: there is
// only cpu 0, and nothing idles.
int get_nohz_timer_target(void)
{
    return 0;
}

// timespec copyin/copyout (nanosleep)
// these run on user pointers the container's syscall path never actually gets
// from a real task; a container "user" pointer is a host pointer, so the copies
// are plain. CONFIG_COMPAT_32BIT_TIME is off, so the "old" variants are the
// 64-bit ones (COMPAT_USE_64BIT_TIME), same as upstream's fast path.
int get_timespec64(struct timespec64 *ts, const struct __kernel_timespec __user *uts)
{
    struct __kernel_timespec kts;

    if (copy_from_user(&kts, uts, sizeof(kts)))
        return -EFAULT;
    ts->tv_sec = kts.tv_sec;
    ts->tv_nsec = kts.tv_nsec;
    return 0;
}

int put_timespec64(const struct timespec64 *ts,
                   struct __kernel_timespec __user *uts)
{
    struct __kernel_timespec kts = {
        .tv_sec = ts->tv_sec,
        .tv_nsec = ts->tv_nsec,
    };

    return copy_to_user(uts, &kts, sizeof(kts)) ? -EFAULT : 0;
}

int get_old_timespec32(struct timespec64 *ts, const void __user *uts)
{
    return copy_from_user(ts, uts, sizeof(*ts)) ? -EFAULT : 0;
}

int put_old_timespec32(const struct timespec64 *ts, void __user *uts)
{
    return copy_to_user(uts, ts, sizeof(*ts)) ? -EFAULT : 0;
}

// nanosleep restart
// hrtimer_nanosleep stores this in current->restart_block.fn so a signal can
// restart the sleep; with no signal handling in the container it is never
// called, but the address must exist.
long do_no_restart_syscall(struct restart_block *param)
{
    (void)param;
    return 0;
}

// /sys/.../timer_migration or the setup_hrtimer_hres parser
// the __setup("highres=") hook stores into hrtimer_hres_enabled through
// kstrtobool; lib/kstrtox.c is not imported whole (it would also define the
// kstrto* family musl does not have). e1000e already links lib/kstrtox.c via
// CORELIB_COMMON, so kstrtobool comes from there; nothing to add here.

// bring-up
// init/main.c's hrtimers_init(): prepare the per-cpu base and mark it online.
// called from lx_corelib_init() right after init_timers().
void lx_hrtimer_start(void)
{
    static int done;
    if (done)
        return;
    done = 1;

    // init/main.c's hrtimers_init(): prepare cpu 0's base, mark it online, and
    // register the HRTIMER_SOFTIRQ handler the tick thread drains.
    hrtimers_init();
}

// end of file.

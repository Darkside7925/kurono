// lx_emul: time, delays, jiffies, timers, timecounter. The most referenced group in the e1000e census
// (usleep_range_state 8, __const_udelay 8, msleep 5) because hardware bring-up is mostly "poke a
// register, wait, read it back". Delays must be real. A no-op delay is a common foreign-driver shim
// bug:

#include <linux/kernel.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/timekeeping.h>
#include <linux/timer.h>
#include <linux/timecounter.h>
#include <linux/sched.h>

#include "lx_kshim.h"

// the host clock
// clock_gettime(CLOCK_MONOTONIC) via a direct syscall. We cannot call musl's
// wrapper from kernel-context code (the headers collide), so issue it raw.
//
struct lx_timespec { long tv_sec; long tv_nsec; };

static long lx_clock_gettime(struct lx_timespec *ts)
{
    long ret;
    register long r10 __asm__("r10");
    (void)r10;
    __asm__ __volatile__("syscall"
                         : "=a"(ret)
                         : "a"(228L) /* SYS_clock_gettime */,
                           "D"(1L)   /* CLOCK_MONOTONIC */,
                           "S"(ts)
                         : "rcx", "r11", "memory");
    return ret;
}

static u64 lx_now_ns(void)
{
    struct lx_timespec ts = { 0, 0 };
    if (lx_clock_gettime(&ts) != 0)
        return 0;
    return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
}

static u64 lx_boot_ns;

static void lx_time_init_once(void)
{
    if (!lx_boot_ns)
        lx_boot_ns = lx_now_ns();
}

// monotonic ns since the first call, for the shim's own elapsed times.
u64 lx_uptime_ns(void)
{
    lx_time_init_once();
    u64 n = lx_now_ns();
    return n > lx_boot_ns ? (n - lx_boot_ns) : 0;
}

// Linux's CLOCK_MONOTONIC counts from system boot, not container start:
// drivers stamp frames and requests with it and user space compares them to
// its own CLOCK_MONOTONIC.
u64 lx_mono_ns(void)
{
    lx_time_init_once();
    return lx_now_ns();
}

// keep the jiffies DATA symbol (lx_data.c) tracking real time. Anything that
// reads jiffies for a timeout comparison depends on it advancing.
void lx_jiffies_update(void)
{
    jiffies = INITIAL_JIFFIES + (unsigned long)(lx_uptime_ns() / (1000000000ull / HZ));
    // x86 aliases the two in the linker script; the container keeps them as
    // two objects (lx_data.c) and every reader must see the same time.
    //
    jiffies_64 = jiffies;
}

// busy delays
// udelay() expands to __const_udelay(usecs * 0x10C7) on x86, where the constant
// is 2**32 / 1000000. Recover the microseconds from it rather than guessing.
//
#define LX_UDELAY_MULT 0x10c7ul

void lx_cpu_relax_tick(void)
{
    // keep jiffies fresh inside cpu_relax/udelay busy loops without a syscall
    // per iteration: refresh at most every ~200k cycles (tens of us).
    static u64 last;
    u32 lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    u64 now = ((u64)hi << 32) | lo;
    if (now - last > 200000ull) {
        last = now;
        lx_jiffies_update();
    }
}

static void lx_busy_wait_ns(u64 ns)
{
    u64 end = lx_uptime_ns() + ns;
    while (lx_uptime_ns() < end) {
        lx_cpu_relax_tick();
        __asm__ __volatile__("pause" ::: "memory");
    }
}

void __const_udelay(unsigned long xloops)
{
    lx_busy_wait_ns((u64)(xloops / LX_UDELAY_MULT) * 1000ull);
}

void __udelay(unsigned long usecs)
{
    lx_busy_wait_ns((u64)usecs * 1000ull);
}

void __ndelay(unsigned long nsecs)
{
    lx_busy_wait_ns((u64)nsecs);
}

// sleeping delays are real nanosleep so the container yields the cpu. Kurono turns sub-ms sleeps
// into a yield and truncates longer ones to whole milliseconds, so a sleep can return early;
// sleep the whole ms, then yield-spin the rest against the clock.
static u64 g_lx_spin_max_ns;
u64 lx_time_spin_max_ns(void) { return g_lx_spin_max_ns; }

static void lx_nanosleep_ns(u64 ns)
{
    u64 end = lx_uptime_ns() + ns;
    for (;;) {
        u64 now = lx_uptime_ns();
        if (now >= end)
            break;
        u64 rem = end - now;
        if (rem >= 1000000ull) {
            // Sleep in <=1 s chunks: the kernel's x64 nanosleep truncates and
            // caps around 5 s, and a long yield-spin is a real CPU bug. Only
            // the final sub-millisecond tail is spun.
            u64 chunk = rem > 1000000000ull ? 1000000000ull : rem;
            u64 ms_part = chunk - (chunk % 1000000ull);
            struct lx_timespec req;
            long ret;
            req.tv_sec  = (long)(ms_part / 1000000000ull);
            req.tv_nsec = (long)(ms_part % 1000000000ull);
            __asm__ __volatile__("syscall"
                                 : "=a"(ret)
                                 : "a"(35L) /* SYS_nanosleep */, "D"(&req), "S"(0L)
                                 : "rcx", "r11", "memory");
            (void)ret;
        } else {
            // sub-millisecond remainder: block for one poll tick instead of a yield-spin. a yield
            // loop here burns the shared app cpu and starves the threads a driver sleep waits for;
            // the oversleep is bounded by the 1 ms poll tick and never returns early.
            u64 spin0 = lx_uptime_ns();
            lx_os_idle_ms(1);
            u64 spun = lx_uptime_ns() - spin0;
            if (spun > g_lx_spin_max_ns)
                g_lx_spin_max_ns = spun;
            break;
        }
    }
    lx_jiffies_update();
}

// the timer core's tick thread needs the same never-early sleep; it lives here
// because this file owns the monotonic clock.
void lx_time_sleep_ns(u64 ns)
{
    lx_nanosleep_ns(ns);
}

// msleep/usleep_range_state/round_jiffies are defined by the real
// kernel/time/timer.c in the TIMER_UPCORE_FAMILIES; do not define them twice.
#ifndef KLD_TIMER_UPSTREAM
void msleep(unsigned int msecs)
{
    lx_nanosleep_ns((u64)msecs * 1000000ull);
    lx_jiffies_update();
}

unsigned long msleep_interruptible(unsigned int msecs)
{
    msleep(msecs);
    return 0;   // never interrupted: the container has no signal delivery here
}

void usleep_range_state(unsigned long min, unsigned long max, unsigned int state)
{
    (void)max;
    (void)state;
    lx_nanosleep_ns((u64)min * 1000ull);
    lx_jiffies_update();
}
#endif // !KLD_TIMER_UPSTREAM

// ktime / timekeeping
void ktime_get_ts64(struct timespec64 *ts)
{
    u64 ns = lx_mono_ns();
    ts->tv_sec  = (time64_t)(ns / 1000000000ull);
    ts->tv_nsec = (long)(ns % 1000000000ull);
}

void ktime_get_raw_ts64(struct timespec64 *ts)
{
    ktime_get_ts64(ts);
}

// no RTC in the container: report uptime rather than a fabricated wall clock, so
// anything that logs a timestamp is obviously relative instead of wrong.
void ktime_get_real_ts64(struct timespec64 *ts)
{
    ktime_get_ts64(ts);
}

time64_t ktime_get_seconds(void)
{
    return (time64_t)(lx_mono_ns() / 1000000000ull);
}

time64_t ktime_get_real_seconds(void)
{
    return ktime_get_seconds();
}

ktime_t ktime_get_with_offset(enum tk_offsets offs)
{
    (void)offs;
    return (ktime_t)lx_mono_ns();
}

// cfg80211's net/wireless/sysfs.c reads ktime_get_boottime_seconds() directly
// (and that is ktime_get_coarse_with_offset(TK_OFFS_BOOT)>>30): the coarse
// variant differs from ktime_get_with_offset only by sub-tick resolution,
// which the container's uptime base does not have either way.
ktime_t ktime_get_coarse_with_offset(enum tk_offsets offs)
{
    (void)offs;
    return (ktime_t)lx_mono_ns();
}

struct timespec64 ns_to_timespec64(s64 nsec)
{
    struct timespec64 ts;
    if (nsec >= 0) {
        ts.tv_sec  = (time64_t)(nsec / 1000000000ll);
        ts.tv_nsec = (long)(nsec % 1000000000ll);
    } else {
        ts.tv_sec  = (time64_t)(-((-nsec + 999999999ll) / 1000000000ll));
        ts.tv_nsec = (long)(nsec - ts.tv_sec * 1000000000ll);
    }
    return ts;
}

#ifndef KLD_TIMER_UPSTREAM
unsigned long round_jiffies(unsigned long j)
{
    return j;   // rounding is a power-saving hint, not semantics
}

unsigned long round_jiffies_up(unsigned long j)
{
    unsigned long r = j % HZ;
    return r ? j + (HZ - r) : j;
}

unsigned long round_jiffies_relative(unsigned long j)
{
    unsigned long now = jiffies;
    return round_jiffies(now + j) - now;
}
#endif // !KLD_TIMER_UPSTREAM

ktime_t ktime_get(void)
{
    return (ktime_t)lx_mono_ns();
}

u64 ktime_get_mono_fast_ns(void)
{
    return lx_mono_ns();
}

// kernel/sched/clock.c sched_clock(): ns since boot, the clock the kernel uses
// for random seeds and printk timestamps. The container's monotonic uptime is
// that clock; it is not the scheduler's per-cpu offset machinery, but every
// caller only needs "a monotonic ns reading that moves".
u64 sched_clock(void)
{
    return lx_mono_ns();
}

ktime_t ktime_mono_to_any(ktime_t tmono, enum tk_offsets offs)
{
    (void)offs;
    return tmono;
}

// timecounter (used by e1000e's PTP path)
#ifdef KLD_LX618
void timecounter_init(struct timecounter *tc, struct cyclecounter *cc,
#else
void timecounter_init(struct timecounter *tc, const struct cyclecounter *cc,
#endif
                      u64 start_tstamp)
{
    tc->cc = cc;
    tc->cycle_last = cc->read(cc);
    tc->nsec = start_tstamp;
    tc->mask = cc->mask;
    tc->frac = 0;
}

u64 timecounter_read(struct timecounter *tc)
{
    u64 now = tc->cc->read(tc->cc);
    u64 delta = (now - tc->cycle_last) & tc->mask;
    tc->cycle_last = now;
    tc->nsec += ((delta * tc->cc->mult) + tc->frac) >> tc->cc->shift;
    return tc->nsec;
}

u64 timecounter_cyc2time(const struct timecounter *tc, u64 cycle_tstamp)
{
    u64 delta = (cycle_tstamp - tc->cycle_last) & tc->mask;
    return tc->nsec + ((delta * tc->cc->mult) >> tc->cc->shift);
}

// crosststamp needs a hardware-correlated clock pair we do not have; refuse
// rather than invent a correlation. e1000e treats the error as "no PTP
// crosststamp support" and continues.
int get_device_system_crosststamp(int (*get_time_fn)(ktime_t *, struct system_counterval_t *, void *),
                                  void *ctx, struct system_time_snapshot *history,
                                  struct system_device_crosststamp *xtstamp)
{
    (void)get_time_fn; (void)ctx; (void)history; (void)xtstamp;
    return -ENODEV;
}

// jiffies conversions (kernel/time/time.c)
// HZ is 1000 in the pinned config, so these are exact.
unsigned int jiffies_to_msecs(const unsigned long j)
{
    return (unsigned int)(j * (MSEC_PER_SEC / HZ));
}

unsigned int jiffies_to_usecs(const unsigned long j)
{
    return (unsigned int)(j * (USEC_PER_SEC / HZ));
}

unsigned long __usecs_to_jiffies(const unsigned int u)
{
    return (u + (USEC_PER_SEC / HZ) - 1) / (USEC_PER_SEC / HZ);
}

unsigned long __msecs_to_jiffies(const unsigned int m)
{
    return (unsigned long)m * HZ / MSEC_PER_SEC;
}

// set_normalized_timespec64 (kernel/time/time.c)
// pure arithmetic; the empty asm() keeps gcc from turning each loop into a
// division, exactly as upstream does.
void set_normalized_timespec64(struct timespec64 *ts, time64_t sec, s64 nsec)
{
    while (nsec >= NSEC_PER_SEC) {
        __asm__("" : "+rm"(nsec));
        nsec -= NSEC_PER_SEC;
        ++sec;
    }
    while (nsec < 0) {
        __asm__("" : "+rm"(nsec));
        nsec += NSEC_PER_SEC;
        --sec;
    }
    ts->tv_sec = sec;
    ts->tv_nsec = nsec;
}

// end of file.

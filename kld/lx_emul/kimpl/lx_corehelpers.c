// lx_corehelpers: the generic bottom-layer helpers that every family needs, in one place. Nothing here
// is specific to a family: no ACPI handle, no drm object, no PCI device. A driver core, a HID driver
// and a display driver all call sysfs_emit, add_uevent_var and memdup_user. Keep such helpers out of
// the drm-only and acpi-only files, because the build filters those out for other families.

#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/pseudo_fs.h>
#include <linux/mm.h>
#include <linux/uaccess.h>

#include "lx_kshim.h"

// sysfs attribute formatting (fs/sysfs/file.c)
// upstream returns 0 and warns on an invalid buffer; a container has no sysfs
// inode, so the only real check is the page offset, which the caller controls.
// The size argument is PAGE_SIZE because that is what upstream passes.

// vscnprintf returns at most size - 1 bytes, unlike libc vsnprintf. callers use the
// return as bytes written, and this tree links no lib/vsprintf.c.
int vscnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
    int n = vsnprintf(buf, size, fmt, ap);

    if (n < 0)
        return 0;
    return (size_t)n >= size ? (int)size - 1 : n;
}

int sysfs_emit(char *buf, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (!buf || offset_in_page(buf))
        return 0;
    va_start(ap, fmt);
    n = vscnprintf(buf, PAGE_SIZE, fmt, ap);
    va_end(ap);
    return n;
}

int sysfs_emit_at(char *buf, int at, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (!buf || offset_in_page(buf) || at < 0 || at >= PAGE_SIZE)
        return 0;
    va_start(ap, fmt);
    n = vscnprintf(buf + at, PAGE_SIZE - at, fmt, ap);
    va_end(ap);
    return n;
}

// lib/vsprintf.c formatting entry points
// the container's libc already prints (%d/%x/%s/...) with C99 semantics, which
// is a superset of what a driver uses these for (hda_codec's codec name,
// device-name composition). upstream vsprintf() is exactly "vsnprintf() with
// no bound"; vscnprintf() is the bounded wrapper above (sysfs_emit uses it).
// snprintf/scnprintf/sprintf come from libc and lx_device.c; only vsprintf was
// an abort stub (hda_codec's codec-name probe was the first to hit it).
//
int vsprintf(char *buf, const char *fmt, va_list args)
{
    return vsnprintf(buf, INT_MAX, fmt, args);
}

// lib/string.c: the truncating appends
// sound/core/jack.c builds a control element's name with strlcat (it takes a
// jack status string and appends " <event>"); the container has no libc
// strlcat - it is a BSD/kernel extension. upstream bodies from lib/string.c,
// with upstream's BUG_ON(dsize >= count) treated as "there is no room to
// append" (a caller that passes a full buffer must not corrupt memory; the
// return is still the length the caller would have needed).
size_t strlcat(char *dest, const char *src, size_t count)
{
    size_t dsize = strlen(dest);
    size_t len = strlen(src);
    size_t res = dsize + len;

    if (dsize >= count)
        return res;
    dest += dsize;
    count -= dsize;
    if (len >= count)
        len = count - 1;
    memcpy(dest, src, len);
    dest[len] = 0;
    return res;
}

char *strncat(char *dest, const char *src, size_t count)
{
    char *tmp = dest;

    if (count) {
        while (*dest)
            dest++;
        while ((*dest++ = *src++) != 0) {
            if (--count == 0) {
                *dest = '\0';
                break;
            }
        }
    }
    return tmp;
}

// kernel/time/clocksource.c: scaled-math factors
// azx_timecounter_init() (sound/hda/hdac_stream.c) converts the 24 MHz HDA
// wall clock to nanoseconds, so it asks for the best mult/shift pair. This is
// upstream's body verbatim: pure integer arithmetic, no clock source involved.
//
void clocks_calc_mult_shift(u32 *mult, u32 *shift, u32 from, u32 to, u32 maxsec)
{
    u64 tmp;
    u32 sft, sftacc = 32;

    /*
     * Calculate the shift factor which is limiting the conversion
     * range:
     */
    tmp = ((u64)maxsec * from) >> 32;
    while (tmp) {
        tmp >>= 1;
        sftacc--;
    }

    /*
     * Find the conversion shift/mult pair which has the best
     * accuracy and fits the maxsec conversion range:
     */
    for (sft = 32; sft > 0; sft--) {
        tmp = (u64) to << sft;
        tmp += from / 2;
        do_div(tmp, from);
        if ((tmp >> sftacc) == 0)
            break;
    }
    *mult = tmp;
    *shift = sft;
}

// uevents
// no udev runs in the container and nothing consumes an event; a driver that
// builds one (ACPI's MODALIAS, the driver core's add/bind) just needs the
// call to succeed and the buffer to be filled the way upstream fills it.
//
int kobject_uevent_env(struct kobject *kobj, enum kobject_action action,
                        char *envp[])
{
    (void)kobj; (void)action; (void)envp;
    return 0;
}

// lib/kobject_uevent.c, verbatim contract: append into buf, record the
// pointer in envp, -ENOMEM if either runs out.
int add_uevent_var(struct kobj_uevent_env *env, const char *format, ...)
{
    va_list args;
    int len;

    if (!env || env->envp_idx >= ARRAY_SIZE(env->envp))
        return -ENOMEM;
    va_start(args, format);
    len = vsnprintf(&env->buf[env->buflen],
                    sizeof(env->buf) - env->buflen, format, args);
    va_end(args);
    if (len < 0 || len >= (int)(sizeof(env->buf) - env->buflen))
        return -ENOMEM;
    env->envp[env->envp_idx++] = &env->buf[env->buflen];
    env->buflen += len + 1;
    return 0;
}

// device PM wakeup (drivers/base/power/wakeup.c)
// device_init_wakeup() is an inline over these two. There is no suspend in a
// container, so a device can be marked wake-capable but no wakeup source is
// ever created.
void device_set_wakeup_capable(struct device *dev, bool capable)
{
    if (dev)
        dev->power.can_wakeup = capable;
}

void device_wakeup_disable(struct device *dev)
{
    (void)dev;
}

// drivers/base/core.c: log unless the error is one of the "already reported"
// ones, and always return it so the caller's error path is unchanged.
int dev_err_probe(const struct device *dev, int err, const char *fmt, ...)
{
    va_list ap;

    if (err == -ENOMEM)
        return err;
    if (err != -EPROBE_DEFER) {
        va_start(ap, fmt);
        dev_err(dev, "error %d: %pV", err, &(struct va_format){ fmt, &ap });
        va_end(ap);
    }
    return err;
}

// user copies (mm/util.c)
// a __user pointer is an ordinary pointer in most containers. a drm container serves other
// processes (/dev/dri): there it belongs to the caller and only the uaccess hook can read it. a
// plain memcpy read the container's own memory at that number: garbage or a crash.
extern unsigned long (*lx_uaccess_hook)(int dir, unsigned long uptr, void *kbuf, unsigned long n);
static int lx_copy_from_user_ptr(void *to, const void __user *from,
                                 unsigned long n)
{
    if (n && !access_ok(from, n))
        return -EFAULT;
    if (lx_uaccess_hook)
        return lx_uaccess_hook(1, (unsigned long)from, to, n) ? -EFAULT : 0;
    memcpy(to, (const void *)from, n);
    return 0;
}

long strnlen_user(const char __user *s, long n)
{
    long i = 0;

    if (n <= 0)
        return 0;
    while (i < n) {
        char c;
        if (lx_copy_from_user_ptr(&c, s + i, 1))
            return 0;
        if (!c)
            break;
        i++;
    }
    // upstream counts the NUL; a string with no NUL in range reports n + 1
    // so the callers' "did it fit" test still fails.
    return i + 1;
}

void *memdup_user(const void __user *src, size_t len)
{
    void *p = kmalloc(len ? len : 1, GFP_KERNEL);

    if (!p)
        return ERR_PTR(-ENOMEM);
    if (len && lx_copy_from_user_ptr(p, src, len)) {
        kfree(p);
        return ERR_PTR(-EFAULT);
    }
    return p;
}

void *memdup_user_nul(const void __user *src, size_t len)
{
    char *p = kmalloc(len + 1, GFP_KERNEL);

    if (!p)
        return ERR_PTR(-ENOMEM);
    if (len && lx_copy_from_user_ptr(p, src, len)) {
        kfree(p);
        return ERR_PTR(-EFAULT);
    }
    p[len] = 0;
    return p;
}

char *strndup_user(const char __user *s, long n)
{
    long len;
    char *p;

    if (n < 0)
        return ERR_PTR(-EINVAL);
    len = strnlen_user(s, n);
    if (!len)
        return ERR_PTR(-EFAULT);
    if (len > n)
        return ERR_PTR(-EINVAL);
    p = memdup_user_nul(s, len - 1);
    return p;
}

// the pseudo-filesystem trio (fs/libfs.c)
// importing fs/libfs.c itself drags the real inode and mount allocators in.
// These three are the whole surface the drm core (and any seq_file user)
// touches.
int simple_open(struct inode *inode, struct file *file)
{
    if (inode && inode->i_private)
        file->private_data = inode->i_private;
    return 0;
}

ssize_t simple_read_from_buffer(void __user *to, size_t count, loff_t *ppos,
                                const void *from, size_t available)
{
    loff_t pos = *ppos;
    size_t ret;

    if (pos < 0)
        return -EINVAL;
    if ((unsigned long long)pos >= available || !count)
        return 0;
    if (count > available - (size_t)pos)
        count = available - (size_t)pos;
    ret = count;
    memcpy((void *)to, (const char *)from + pos, count);
    *ppos = pos + ret;
    return (ssize_t)ret;
}

struct pseudo_fs_context *init_pseudo(struct fs_context *fc, unsigned long magic)
{
    // never reached: nothing in the container mounts a real fs.
    struct pseudo_fs_context *ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);

    if (ctx) {
        ctx->magic = magic;
        fc->fs_private = ctx;
    }
    return ctx;
}

// nothing in a container can hotplug a cpu, so these locks are no-ops. they must
// exist and not abort, and the guard avoids a family seeing both copies.
#ifndef KLD_WQ_UPSTREAM
void cpus_read_lock(void) { }
void cpus_read_unlock(void) { }
int cpus_read_trylock(void) { return 1; }
#endif

// cpumask_next_wrap (lib/cpumask.c)
// virtio_net's rss setup walks for_each_cpu_wrap over the online mask. The
// out-of-line copy is used because NR_CPUS is 64 (no inlined one-cpu body);
// upstream's body only needs cpumask_next and nr_cpumask_bits, so it lives
// here rather than pulling lib/cpumask.c (which wants memblock/__init).
#ifndef KLD_LX618
unsigned int cpumask_next_wrap(int n, const struct cpumask *mask, int start, bool wrap)
{
    unsigned int next;

again:
    next = cpumask_next(n, mask);
    if (wrap && n < start && next >= start)
        return nr_cpumask_bits;
    if (next >= nr_cpumask_bits) {
        wrap = true;
        n = -1;
        goto again;
    }
    return next;
}
#endif

// file_path() moved to lx_seqbase.c: it is a d_path() wrapper, and only the
// families that link fs/d_path.c (the seq ones) can provide d_path for it.
// Defined here it would force every family to link d_path; leave it out and
// the auto-stub covers the families whose lib/string_helpers.c references it.
//

// every kernel pointer a driver hands in here is always mapped, so this is memcpy and returns 0.
long copy_from_kernel_nofault(void *dst, const void *src, size_t size)
{
    memcpy(dst, src, size);
    return 0;
}

// end of file.

// lx_emul: generic kernel-library helpers the container must provide. These symbols live in files the
// real kernel always links (lib/string.c, mm/util.c, kernel/locking/mutex.c, lib/iomap_copy.c,
// kernel/params.c), so a driver can reference them without a core of ours defining them. Implement
// them once here, with the upstream semantics, so every container gets the real thing.

#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/io.h>
#include <linux/sched.h>
#include <linux/overflow.h>
#include <linux/fs.h>
#include <linux/uaccess.h>

#include "lx_kshim.h"

// lib/string.c: memchr_inv (copied from the pinned tree)
static void *lx_check_bytes8(const u8 *start, u8 value, unsigned int bytes)
{
    while (bytes) {
        if (*start != value)
            return (void *)start;
        start++;
        bytes--;
    }
    return NULL;
}

void *memchr_inv(const void *start, int c, size_t bytes)
{
    u8 value = c;
    u64 value64;
    unsigned int words, prefix;

    if (bytes <= 16)
        return lx_check_bytes8(start, value, bytes);

    value64 = value;
#if defined(CONFIG_ARCH_HAS_FAST_MULTIPLIER) && BITS_PER_LONG == 64
    value64 *= 0x0101010101010101ULL;
#elif defined(CONFIG_ARCH_HAS_FAST_MULTIPLIER)
    value64 *= 0x01010101;
    value64 |= value64 << 32;
#else
    value64 |= value64 << 8;
    value64 |= value64 << 16;
    value64 |= value64 << 32;
#endif

    prefix = (unsigned long)start % 8;
    if (prefix) {
        u8 *r;

        prefix = 8 - prefix;
        r = lx_check_bytes8(start, value, prefix);
        if (r)
            return r;
        start += prefix;
        bytes -= prefix;
    }

    words = bytes / 8;

    while (words) {
        if (*(u64 *)start != value64)
            return lx_check_bytes8(start, value, 8);
        start += 8;
        words--;
    }

    return lx_check_bytes8(start, value, bytes % 8);
}
// mmio accessors for drivers. a granted BAR is a user address, so a volatile load
// or store is the real access. under KLD_MMIO_SIM_IOMAP these are macros instead.
#ifndef KLD_MMIO_SIM_IOMAP
unsigned int ioread8(const void __iomem *addr)  { return *(const volatile u8 *)addr; }
unsigned int ioread16(const void __iomem *addr) { return *(const volatile u16 *)addr; }
unsigned int ioread32(const void __iomem *addr) { return *(const volatile u32 *)addr; }
u64 ioread64(const void __iomem *addr) { return *(const volatile u64 *)addr; }
u64 ioread64_lo_hi(const void __iomem *addr) { return *(const volatile u64 *)addr; }
u64 ioread64_hi_lo(const void __iomem *addr) { return *(const volatile u64 *)addr; }
void iowrite8(u8 v, void __iomem *addr)   { *(volatile u8 *)addr = v; }
void iowrite16(u16 v, void __iomem *addr) { *(volatile u16 *)addr = v; }
void iowrite32(u32 v, void __iomem *addr) { *(volatile u32 *)addr = v; }
void iowrite64(u64 v, void __iomem *addr) { *(volatile u64 *)addr = v; }
#endif /* !KLD_MMIO_SIM_IOMAP : the i915 seam provides these as macros */
// as x86 linux does it (arch/x86/lib/iomem.c): bytes only up to a 4 byte boundary on the device side
// and for the tail, 32 bit accesses between. byte loops made every gpu channel four times slower to
// open.
void memcpy_toio(volatile void __iomem *dst, const void *src, size_t count)
{
    volatile u8 *d = dst;
    const u8 *s = src;
    for (; count && ((unsigned long)d & 3); count--)
        *d++ = *s++;
    for (; count >= 4; count -= 4, d += 4, s += 4) {
        u32 v;
        __builtin_memcpy(&v, s, 4);
        *(volatile u32 *)d = v;
    }
    while (count--)
        *d++ = *s++;
}
void memcpy_fromio(void *dst, const volatile void __iomem *src, size_t count)
{
    u8 *d = dst;
    const volatile u8 *s = src;
    for (; count && ((unsigned long)s & 3); count--)
        *d++ = *s++;
    for (; count >= 4; count -= 4, d += 4, s += 4) {
        u32 v = *(const volatile u32 *)s;
        __builtin_memcpy(d, &v, 4);
    }
    while (count--)
        *d++ = *s++;
}
void memset_io(volatile void __iomem *dst, int c, size_t count)
{
    volatile u8 *d = dst;
    const u32 v = 0x01010101u * (u8)c;
    for (; count && ((unsigned long)d & 3); count--)
        *d++ = (u8)c;
    for (; count >= 4; count -= 4, d += 4)
        *(volatile u32 *)d = v;
    while (count--)
        *d++ = (u8)c;
}

// lib/iomap_copy.c: __ioread32_copy
// x86 ioread32 is a volatile 32-bit load; do that directly so the helper does
// not depend on a family providing ioread32.
void __ioread32_copy(void *to, const void __iomem *from, size_t count)
{
    u32 *dst = to;
    const volatile u32 *src = from;
    while (count--)
        *dst++ = *src++;
}

// kernel/params.c: the built-in parameters lock
// CONFIG_MODULES=y: a driver holding a module pointer locks its own param_lock,
// a NULL module (built-in) locks the global one, exactly as KPARAM_MUTEX does.
// nothing in a container can reach sysfs to contend, but the lock is real.
//
static DEFINE_MUTEX(lx_param_lock);

void kernel_param_lock(struct module *mod)
{
    mutex_lock(mod ? &mod->param_lock : &lx_param_lock);
}

void kernel_param_unlock(struct module *mod)
{
    mutex_unlock(mod ? &mod->param_lock : &lx_param_lock);
}

// lib/iomap.c: the 16-bit repeated accessors
// the container's MMIO is ordinary cached-off memory, so a rep ins/outs is a
// plain volatile word loop.
void ioread16_rep(const void __iomem *addr, void *buf, unsigned long count)
{
    u16 *dst = buf;
    const volatile u16 *src = addr;

    while (count--)
        *dst++ = *src++;
}

void iowrite16_rep(void __iomem *addr, const void *buf, unsigned long count)
{
    volatile u16 *dst = addr;
    const u16 *src = buf;

    while (count--)
        *dst++ = *src++;
}

// kernel/sched/core.c: sched_set_fifo_low. the shim scheduler has no rt priority model
// (see sched_set_fifo in lx_drm_misc.c); ordering follows the caller's wait, which is
// what a driver asking for fifo wants in this container.
void sched_set_fifo_low(struct task_struct *p)
{
    (void)p;
}

// fs/read_write.c: the two generic llseek implementations
// a container file is a real descriptor, so f_pos is a real position and the
// upstream bodies apply unchanged. noop_llseek returns the position and ignores
// the request: it is for devices that cannot seek but whose userspace expects
// the call to succeed. default_llseek is the size-aware one.
loff_t noop_llseek(struct file *file, loff_t offset, int whence)
{
    return file->f_pos;
}

loff_t default_llseek(struct file *file, loff_t offset, int whence)
{
    struct inode *inode = file_inode(file);
    loff_t retval;

    inode_lock(inode);
    switch (whence) {
    case SEEK_END:
        offset += i_size_read(inode);
        break;
    case SEEK_CUR:
        if (offset == 0) {
            retval = file->f_pos;
            goto out;
        }
        offset += file->f_pos;
        break;
    case SEEK_DATA:
        /* the whole file is data: only the end is a hole */
        if (offset >= inode->i_size) {
            retval = -ENXIO;
            goto out;
        }
        break;
    case SEEK_HOLE:
        /* the virtual hole is at the end */
        if (offset >= inode->i_size) {
            retval = -ENXIO;
            goto out;
        }
        offset = inode->i_size;
        break;
    }
    /* vfs_setpos, inlined: it is a static-helper wrapper around exactly this.
     * 6.12 moved the "negative offsets are legal" flag to f_op->fop_flags. */
    retval = -EINVAL;
    if (offset < 0 && !(file->f_op->fop_flags & FOP_UNSIGNED_OFFSET))
        goto out;
    if (offset > inode->i_sb->s_maxbytes)
        goto out;
    file->f_pos = offset;
    retval = offset;

out:
    inode_unlock(inode);
    return retval;
}

// fs/open.c: stream_open
// a stream file is not seekable and has no random access; this is exactly the
// f_mode bit manipulation upstream does.
int stream_open(struct inode *inode, struct file *filp)
{
    filp->f_mode &= ~(FMODE_LSEEK | FMODE_PREAD | FMODE_PWRITE | FMODE_ATOMIC_POS);
    filp->f_mode |= FMODE_STREAM;
    return 0;
}

// mm/util.c: get_cmdline Upstream copies the argv of task->mm from the task's user address space. The
// container's kernel-side tasks have no user mm (get_task_mm() returns NULL), so upstream takes its
// `if (!mm) goto out;` path and returns 0, which means no cmdline.
int get_cmdline(struct task_struct *task, char *buffer, int buflen)
{
    (void)task;
    (void)buffer;
    (void)buflen;
    return 0;
}

// end of file.

// lib/memweight.c: count set bits over an unaligned byte range.
size_t memweight(const void *ptr, size_t bytes)
{
    const unsigned char *p = ptr;
    size_t ret = 0;

    for (; bytes > 0; bytes--, p++)
        ret += (size_t)__builtin_popcount((unsigned int)*p);
    return ret;
}

// lx_emul: the busy-range registry behind request_region()/request_mem_region.
//
// A driver claims an I/O-port or MMIO range before touching it so that a second
// driver (or the same one twice) cannot take an overlapping range. That is the
// whole of the contract the container needs: the broker already owns the real
// device, so the claim is bookkeeping, but it has to be *correct* bookkeeping -
// bochs and cirrus probe paths bail out with -EBUSY when a range is taken, and
// a shim that answers every claim with success hides a real double claim.
//
// The algorithm is Linux's own (kernel/resource.c, GPL-2.0): siblings sorted by
// start, never overlapping, a conflict descends into a non-busy parent and
// otherwise fails, and __release_region only frees an exact match. Copied at
// this granularity so the observable behaviour matches the kernel; the pieces
// the container cannot have (the revoke hook, the muxed wait queue, sysfs
// export) are left out.
//
// end

#include <linux/ioport.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/printk.h>

#include "lx_kshim.h"

// the two roots every claim hangs from. iomem_resource.end is -1 because the
// container has no phys address map of its own to bound it with.
struct resource iomem_resource = {
    .name = "PCI mem", .start = 0, .end = -1, .flags = IORESOURCE_MEM
};
struct resource ioport_resource = {
    .name = "PCI IO", .start = 0, .end = 0xffff, .flags = IORESOURCE_IO
};

static DEFINE_SPINLOCK(lx_resource_lock);

// insert @new under @root. returns the resource it conflicts with, or NULL.
// (linux: __request_resource)
static struct resource *lx_request_resource(struct resource *root,
                                            struct resource *new)
{
    resource_size_t start = new->start;
    resource_size_t end = new->end;
    struct resource *tmp, **p;

    if (end < start)
        return root;
    if (start < root->start)
        return root;
    if (end > root->end)
        return root;
    p = &root->child;
    for (;;) {
        tmp = *p;
        if (!tmp || tmp->start > end) {
            new->sibling = tmp;
            *p = new;
            new->parent = root;
            return NULL;
        }
        p = &tmp->sibling;
        if (tmp->end < start)
            continue;
        return tmp;
    }
}

// (linux: __request_region_locked, minus the muxed wait queue - a container
// must never sleep here, so a muxed conflict is simply -EBUSY)
static int lx_request_region_locked(struct resource *res,
                                    struct resource *parent,
                                    resource_size_t start, resource_size_t n,
                                    const char *name, int flags)
{
    res->name = name;
    res->start = start;
    res->end = start + n - 1;

    for (;;) {
        struct resource *conflict;

        res->flags = resource_type(parent) | resource_ext_type(parent);
        res->flags |= IORESOURCE_BUSY | flags;
        res->desc = parent->desc;

        conflict = lx_request_resource(parent, res);
        if (!conflict)
            return 0;
        if (conflict != parent && !(conflict->flags & IORESOURCE_BUSY)) {
            parent = conflict;
            continue;
        }
        return -EBUSY;
    }
}

struct resource *__request_region(struct resource *parent,
                                  resource_size_t start, resource_size_t n,
                                  const char *name, int flags)
{
    struct resource *res;
    unsigned long irqflags;
    int ret;

    res = kzalloc(sizeof(*res), GFP_KERNEL);
    if (!res)
        return NULL;

    spin_lock_irqsave(&lx_resource_lock, irqflags);
    ret = lx_request_region_locked(res, parent, start, n, name, flags);
    spin_unlock_irqrestore(&lx_resource_lock, irqflags);

    if (ret) {
        kfree(res);
        return NULL;
    }
    return res;
}

// (linux: __release_region) only an exact start/end match is freed; a partial or
// unknown range is a driver bug and only warns.
void __release_region(struct resource *parent, resource_size_t start,
                      resource_size_t n)
{
    struct resource **p;
    resource_size_t end;

    p = &parent->child;
    end = start + n - 1;

    spin_lock_irq(&lx_resource_lock);

    for (;;) {
        struct resource *res = *p;

        if (!res)
            break;
        if (res->start <= start && res->end >= end) {
            if (!(res->flags & IORESOURCE_BUSY)) {
                p = &res->child;
                continue;
            }
            if (res->start != start || res->end != end)
                break;
            *p = res->sibling;
            spin_unlock_irq(&lx_resource_lock);
            kfree(res);
            return;
        }
        p = &res->sibling;
    }

    spin_unlock_irq(&lx_resource_lock);

    pr_warn("Trying to free nonexistent resource <%llx-%llx>\n",
            (unsigned long long)start, (unsigned long long)end);
}

// end of file.

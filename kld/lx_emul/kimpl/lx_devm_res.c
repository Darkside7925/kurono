// lx_emul: the managed-resource seam between lib/devres.c and the arch code.
//
// The real drivers/base/devres.c is linked into every family (CORELIB_STORE
// and the e1000e/drm core sets), and the drm families also link lib/devres.c.
// lib/devres.c owns the devm_* wrappers but calls out to code upstream keeps in
// other translation units:
//
//   devm_ioremap_resource -> devm_request_mem_region -> __devm_request_region
//                           (kernel/resource.c)
//   devm_ioport_map       -> ioport_map / ioport_unmap (lib/iomap.c, under
//                           CONFIG_GENERIC_IOMAP)
//   devm_arch_io_reserve_memtype_wc -> arch_io_reserve_memtype_wc /
//                           arch_io_free_memtype_wc (arch/x86/mm/pat/memtype.c)
//
// devm_ioremap_resource is the ordinary "claim the BAR and map it" step of a
// drm probe, so the first two are reachable today; the third is only in an
// unused wrapper. Implemented from upstream so the managed path stays real
// instead of aborting at the first user.
//
// The container has no PAT: every mapping the broker hands out has the
// attribute the BAR was granted with, and the busy-range registry already
// refuses a conflicting resource claim, so there is no memtype conflict to
// report and the reserve succeeds.

#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/ioport.h>
#include <linux/io.h>
#include <linux/types.h>

// __devm_request_region / __devm_release_region: kernel/resource.c, including
// its devres release and match callbacks.
struct lx_region_devres {
    struct resource *parent;
    resource_size_t start;
    resource_size_t n;
};

static void lx_devm_region_release(struct device *dev, void *res)
{
    struct lx_region_devres *this = res;

    (void)dev;
    __release_region(this->parent, this->start, this->n);
}

static int lx_devm_region_match(struct device *dev, void *res, void *match_data)
{
    struct lx_region_devres *this = res, *match = match_data;

    (void)dev;
    return this->parent == match->parent &&
           this->start == match->start && this->n == match->n;
}

struct resource *__devm_request_region(struct device *dev,
                                       struct resource *parent,
                                       resource_size_t start, resource_size_t n,
                                       const char *name)
{
    struct lx_region_devres *dr;
    struct resource *res;

    dr = devres_alloc(lx_devm_region_release, sizeof(*dr), GFP_KERNEL);
    if (!dr)
        return NULL;

    dr->parent = parent;
    dr->start = start;
    dr->n = n;

    res = __request_region(parent, start, n, name, 0);
    if (res)
        devres_add(dev, dr);
    else
        devres_free(dr);

    return res;
}

void __devm_release_region(struct device *dev, struct resource *parent,
                           resource_size_t start, resource_size_t n)
{
    struct lx_region_devres match_data = { parent, start, n };

    __release_region(parent, start, n);
    WARN_ON(devres_destroy(dev, lx_devm_region_release,
                           lx_devm_region_match, &match_data));
}

// lib/iomap.c, CONFIG_GENERIC_IOMAP. PIO_OFFSET/PIO_MASK are that file's own
// constants: a cookie above the 16-bit port space is invalid, a valid one is
// just the port biased past the low addresses. In this container an ioport
// cookie is an opaque handle - legacy port I/O goes through inb/outb (the
// KLD_DRM_PORTIO seam), never through a readb() on this pointer.
#define LX_PIO_OFFSET 0x10000UL
#define LX_PIO_MASK   0x0ffffUL

void __iomem *ioport_map(unsigned long port, unsigned int nr)
{
    (void)nr;
    if (port > LX_PIO_MASK)
        return NULL;
    return (void __iomem *)(unsigned long)(port + LX_PIO_OFFSET);
}

void ioport_unmap(void __iomem *addr)
{
    (void)addr;
}

// arch/x86/mm/pat/memtype.c. There is no PAT state in the container to
// reserve: ioremap() hands out the broker's mapping with its granted
// attributes, so the WC reservation always succeeds and its release frees
// nothing.
int arch_io_reserve_memtype_wc(resource_size_t start, resource_size_t size)
{
    (void)start;
    (void)size;
    return 0;
}

void arch_io_free_memtype_wc(resource_size_t start, resource_size_t size)
{
    (void)start;
    (void)size;
}

// end of file.

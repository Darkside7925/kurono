// a small irq-domain core for irq_sim and gpiolib. a virtual irq is one of the
// software slots, and firing it raises that slot.

#include <linux/kernel.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/irqdomain.h>
#include <linux/interrupt.h>
#include <linux/irq_work.h>
#include <linux/gpio/driver.h>
#include <linux/slab.h>
#include <linux/preempt.h>

#include "lx_kshim.h"

// gpiolib is only linked into the families that carry a gpio chip; the others
// must still link this irq domain.
int gpiochip_lock_as_irq(struct gpio_chip *gc, unsigned int offset)
    __attribute__((weak));
void gpiochip_unlock_as_irq(struct gpio_chip *gc, unsigned int offset)
    __attribute__((weak));

#define LX_SIM_MAX 16

struct lx_sim_desc {
    // irq_common_data MUST stay first: a flow handler receives
    // (struct irq_desc *)p and its accessors (irq_desc_get_handler_data,
    // irq_desc_get_chip_data, irq_data_to_desc) read through the same layout
    // as struct irq_desc, whose first member is irq_common_data.
    struct irq_common_data common;
    struct irq_data data;
    // __irq_set_handler's state: the flow handler and whether it was installed
    // as a chained handler (irq_set_chained_handler_and_data). A chained parent
    // has no request handler; lx_irq.c asks this file to run it.
    irq_flow_handler_t flow_handler;
    unsigned int chained;
    unsigned int parent_irq;
    unsigned int wake_depth;
    int level_masked;   // masked by the dispatch, unmasked after the handler
};

static struct lx_sim_desc *lx_sim_descs[LX_SIM_MAX];
static unsigned int lx_sim_virq[LX_SIM_MAX];

// every instantiated domain, so irq_create_fwspec_mapping() can find one by
// its fwnode (kernel/irq/irqdomain.c irq_domain_list).
static LIST_HEAD(lx_domain_list);
static DEFINE_MUTEX(lx_domain_lock);

static struct lx_sim_desc *lx_sim_get(unsigned int virq)
{
    for (int i = 0; i < LX_SIM_MAX; i++)
        if (lx_sim_virq[i] == virq)
            return lx_sim_descs[i];
    return NULL;
}

// one free software slot as an irq_data/irq_desc (the mapping layer's unit).
static struct lx_sim_desc *lx_sim_new(unsigned int *out_irq)
{
    for (int i = 0; i < LX_SIM_MAX; i++) {
        if (lx_sim_descs[i])
            continue;
        unsigned int virq;
        struct lx_sim_desc *p;

        if (lx_irq_alloc_soft(&virq))
            return NULL;
        p = kzalloc(sizeof(*p), GFP_KERNEL);
        if (!p) {
            lx_irq_free_soft(virq);
            return NULL;
        }
        p->data.irq = virq;
        p->data.common = &p->common;
        lx_sim_descs[i] = p;
        lx_sim_virq[i] = virq;
        if (out_irq)
            *out_irq = virq;
        return p;
    }
    return NULL;
}

// drop a mapping and its slot; the revmap entry is cleared only when it still
// points at this irq_data (a re-mapped hwirq may have replaced it).
static void lx_sim_free(struct lx_sim_desc *p)
{
    struct irq_domain *d = p->data.domain;

    if (d && p->data.hwirq < d->revmap_size &&
        d->revmap[p->data.hwirq] == &p->data) {
        d->revmap[p->data.hwirq] = NULL;
        if (d->mapcount)
            d->mapcount--;
    }
    for (int i = 0; i < LX_SIM_MAX; i++)
        if (lx_sim_descs[i] == p) {
            lx_sim_descs[i] = NULL;
            lx_sim_virq[i] = 0;
            break;
        }
    lx_irq_free_soft(p->data.irq);
    kfree(p);
}

struct irq_domain *irq_domain_instantiate(const struct irq_domain_info *info)
{
    unsigned int size = info && info->size ? info->size : 1;
    struct irq_domain *d;

    d = kzalloc(sizeof(*d) + (size_t)size * sizeof(d->revmap[0]), GFP_KERNEL);
    if (!d)
        return ERR_PTR(-ENOMEM);
    INIT_LIST_HEAD(&d->link);
    mutex_init(&d->mutex);
    d->ops = info->ops;
    d->host_data = info->host_data;
    d->fwnode = info->fwnode;
    d->hwirq_max = info->hwirq_max ? info->hwirq_max : size;
    d->revmap_size = size;
    d->exit = info->exit;
    d->flags = info->domain_flags;
    d->bus_token = info->bus_token;
    d->parent = info->parent;
    d->root = info->parent ? (info->parent->root ? info->parent->root : info->parent) : d;
    mutex_lock(&lx_domain_lock);
    list_add_tail(&d->link, &lx_domain_list);
    mutex_unlock(&lx_domain_lock);
    return d;
}

// (linux: kernel/irq/irqdomain.c) a hierarchy domain is one with a parent; the
// parent is what irq_domain_alloc_irqs_parent() allocates through.
#ifndef KLD_LX618
struct irq_domain *irq_domain_create_hierarchy(struct irq_domain *parent,
                                               unsigned int flags,
                                               unsigned int size,
                                               struct fwnode_handle *fwnode,
                                               const struct irq_domain_ops *ops,
                                               void *host_data)
{
    struct irq_domain_info info = {
        .fwnode = fwnode,
        .domain_flags = flags,
        .size = size,
        .hwirq_max = size,
        .ops = ops,
        .host_data = host_data,
        .parent = parent,
    };
    struct irq_domain *d;

    if (!info.size)
        info.hwirq_max = ~0U;
    d = irq_domain_instantiate(&info);
    return IS_ERR(d) ? NULL : d;
}
#endif

// gpiolib's generic irqchip creates its domain this way (gpiochip_irqchip_add).
struct irq_domain *irq_domain_create_simple(struct fwnode_handle *fwnode,
                                            unsigned int size,
                                            unsigned int first_irq,
                                            const struct irq_domain_ops *ops,
                                            void *host_data)
{
    struct irq_domain_info info = {
        .fwnode = fwnode,
        .size = size,
        .hwirq_max = size,
        .ops = ops,
        .host_data = host_data,
    };

    (void)first_irq;
    return irq_domain_instantiate(&info);
}

void irq_domain_remove(struct irq_domain *domain)
{
    if (!domain)
        return;
    if (domain->exit)
        domain->exit(domain);
    mutex_lock(&lx_domain_lock);
    list_del(&domain->link);
    mutex_unlock(&lx_domain_lock);
    kfree(domain);
}

struct irq_desc *irq_to_desc(unsigned int irq)
{
    struct lx_sim_desc *p = lx_sim_get(irq);
    return (struct irq_desc *)p;
}

struct irq_desc *__irq_resolve_mapping(struct irq_domain *domain,
                                       irq_hw_number_t hwirq,
                                       unsigned int *irq)
{
    if (!domain || hwirq >= domain->revmap_size || !domain->revmap[hwirq])
        return NULL;
    struct irq_data *data = domain->revmap[hwirq];
    if (irq)
        *irq = data->irq;
    return irq_to_desc(data->irq);
}

unsigned int irq_create_mapping_affinity(struct irq_domain *domain,
                                         irq_hw_number_t hwirq,
                                         const struct irq_affinity_desc *affinity)
{
    struct lx_sim_desc *p;
    unsigned int virq;

    (void)affinity;
    if (!domain || hwirq >= domain->revmap_size)
        return 0;
    if (domain->revmap[hwirq])
        return domain->revmap[hwirq]->irq;
    p = lx_sim_new(&virq);
    if (!p)
        return 0;
    p->data.hwirq = hwirq;
    p->data.domain = domain;
    domain->revmap[hwirq] = &p->data;
    domain->mapcount++;
    if (domain->ops && domain->ops->map) {
        if (domain->ops->map(domain, virq, hwirq)) {
            lx_sim_free(p);
            return 0;
        }
    }
    // the chip's unmask/startup belongs to the request path (the irq core
    // calls it after irq_request_resources), not to mapping.
    return virq;
}

void irq_dispose_mapping(unsigned int virq)
{
    struct lx_sim_desc *p = lx_sim_get(virq);
    if (!p)
        return;
    struct irq_domain *d = p->data.domain;
    if (d && d->ops && d->ops->unmap)
        d->ops->unmap(d, virq);
    if (d && p->data.hwirq < d->revmap_size && d->revmap[p->data.hwirq] == &p->data) {
        d->revmap[p->data.hwirq] = NULL;
        d->mapcount--;
    }
    for (int i = 0; i < LX_SIM_MAX; i++)
        if (lx_sim_descs[i] == p) {
            lx_sim_descs[i] = NULL;
            lx_sim_virq[i] = 0;
            break;
        }
    lx_irq_free_soft(virq);
    kfree(p);
}

// irq_find_mapping() is an inline in irqdomain.h over __irq_resolve_mapping()
// above; the shim has no revmap_tree, so a size-0 domain cannot map a hwirq.
//
// (linux: kernel/irq/irqdomain.c irq_find_matching_fwspec) domain lookup by
// firmware node. the select/match hooks are the controller's own; without one
// a domain matches when its fwnode is the spec's (and the bus token agrees).
struct irq_domain *irq_find_matching_fwspec(struct irq_fwspec *fwspec,
                                            enum irq_domain_bus_token bus_token)
{
    struct fwnode_handle *fwnode = fwspec ? fwspec->fwnode : NULL;
    struct irq_domain *h, *found = NULL;
    int rc;

    mutex_lock(&lx_domain_lock);
    list_for_each_entry(h, &lx_domain_list, link) {
        if (h->ops && h->ops->select && bus_token != DOMAIN_BUS_ANY) {
            rc = h->ops->select(h, fwspec, bus_token);
        } else if (h->ops && h->ops->match) {
            rc = h->ops->match(h, to_of_node(fwnode), bus_token);
        } else {
            rc = fwnode && h->fwnode == fwnode &&
                 (bus_token == DOMAIN_BUS_ANY || h->bus_token == bus_token);
        }
        if (rc) {
            found = h;
            break;
        }
    }
    mutex_unlock(&lx_domain_lock);
    return found;
}

// (linux: kernel/irq/irqdomain.c irq_domain_translate)
static int lx_domain_translate(struct irq_domain *d,
                               struct irq_fwspec *fwspec,
                               irq_hw_number_t *hwirq, unsigned int *type)
{
#ifdef CONFIG_IRQ_DOMAIN_HIERARCHY
    if (d->ops && d->ops->translate)
        return d->ops->translate(d, fwspec, hwirq, type);
#endif
    if (d->ops && d->ops->xlate)
        return d->ops->xlate(d, to_of_node(fwspec->fwnode), fwspec->param,
                             fwspec->param_count, hwirq, type);
    // no translation: the spec is a bare interrupt line (upstream's rule).
    *hwirq = fwspec->param[0];
    return 0;
}

// (linux: kernel/irq/irqdomain.c __irq_domain_alloc_irqs) allocate virq slots,
// let the domain's .alloc install the hwirq/chip/flow handler through
// irq_domain_set_info(), then publish each hwirq in the revmap. A hierachical
// parent's .alloc gets the same virq (upstream's one virq, several irq_data
// levels); the shim has one irq_data per virq, so the outermost set_info wins.
int __irq_domain_alloc_irqs(struct irq_domain *domain, int irq_base,
                            unsigned int nr_irqs, int node, void *arg,
                            bool realloc,
                            const struct irq_affinity_desc *affinity)
{
    struct lx_sim_desc *ps[LX_SIM_MAX];
    unsigned int first = 0;
    int i, ret;

    (void)node;
    (void)affinity;
    if (!domain || !nr_irqs || nr_irqs > LX_SIM_MAX)
        return -EINVAL;
    if (realloc && irq_base >= 0) {
        // legacy pre-allocated descriptors: nothing in the container takes
        // this path, and the shim has no fixed-numbered slot to hand back.
        return irq_base;
    }

    for (i = 0; i < (int)nr_irqs; i++) {
        ps[i] = lx_sim_new(i ? NULL : &first);
        if (!ps[i]) {
            while (i--)
                lx_sim_free(ps[i]);
            return -ENOMEM;
        }
    }

    if (!domain->ops || !domain->ops->alloc) {
        ret = -ENOSYS;
        goto fail;
    }
    ret = domain->ops->alloc(domain, first, nr_irqs, arg);
    if (ret)
        goto fail;

    for (i = 0; i < (int)nr_irqs; i++) {
        struct lx_sim_desc *p = ps[i];

        if (!p->data.domain)
            p->data.domain = domain;
        if (p->data.hwirq >= domain->revmap_size) {
            ret = -EINVAL;
            goto fail;
        }
        domain->revmap[p->data.hwirq] = &p->data;
        domain->mapcount++;
    }
    return (int)first;

fail:
    for (i = 0; i < (int)nr_irqs; i++)
        lx_sim_free(ps[i]);   // clears any revmap entry it had published
    return ret;
}

// (linux: kernel/irq/irqdomain.c irq_create_fwspec_mapping) firmware spec ->
// virq. A hierarchy domain allocates through its .alloc (where the gpio
// controller installs the pad's hwirq); a simple domain creates a mapping.
unsigned int irq_create_fwspec_mapping(struct irq_fwspec *fwspec)
{
    struct irq_domain *domain;
    struct irq_data *irq_data;
    irq_hw_number_t hwirq;
    unsigned int type = IRQ_TYPE_NONE;
    unsigned int virq;

    if (!fwspec)
        return 0;
    if (fwspec->fwnode) {
        domain = irq_find_matching_fwspec(fwspec, DOMAIN_BUS_WIRED);
        if (!domain)
            domain = irq_find_matching_fwspec(fwspec, DOMAIN_BUS_ANY);
    } else {
        // the shim has no irq_default_domain; a spec without a node cannot be
        // resolved (nothing in the container creates one).
        domain = NULL;
    }
    if (!domain) {
        pr_warn("no irq domain found for the firmware node\n");
        return 0;
    }
    if (lx_domain_translate(domain, fwspec, &hwirq, &type))
        return 0;
    type &= IRQ_TYPE_SENSE_MASK;

    virq = irq_find_mapping(domain, hwirq);
    if (virq) {
        // already mapped: keep it when the type agrees or is unset, else set
        // it once; a conflicting type is refused, as upstream does.
        u32 cur = irq_get_trigger_type(virq);

        if (type == IRQ_TYPE_NONE || type == cur)
            return virq;
        if (cur == IRQ_TYPE_NONE) {
            irq_data = irq_get_irq_data(virq);
            if (!irq_data)
                return 0;
            irqd_set_trigger_type(irq_data, type);
            return virq;
        }
        pr_warn("type mismatch, failed to map hwirq-%lu\n",
                (unsigned long)hwirq);
        return 0;
    }

    if (irq_domain_is_hierarchy(domain)) {
        int r = __irq_domain_alloc_irqs(domain, -1, 1, -1, fwspec, false, NULL);

        if (r <= 0)
            return 0;
        virq = (unsigned int)r;
    } else {
        virq = irq_create_mapping_affinity(domain, hwirq, NULL);
        if (!virq)
            return 0;
    }

    irq_data = irq_get_irq_data(virq);
    if (!irq_data)
        return 0;
    irqd_set_trigger_type(irq_data, type);
    return virq;
}

int irq_set_chip(unsigned int irq, const struct irq_chip *chip)
{
    struct lx_sim_desc *p = lx_sim_get(irq);
    if (!p)
        return -EINVAL;
    p->data.chip = (struct irq_chip *)chip;
    return 0;
}

int irq_set_chip_data(unsigned int irq, void *data)
{
    struct lx_sim_desc *p = lx_sim_get(irq);
    if (!p)
        return -EINVAL;
    p->data.chip_data = data;
    return 0;
}

// (linux: kernel/irq/chip.c) the chip and the flow handler are set together;
// a caller that installs handle_edge_irq/handle_level_irq expects it to run.
void irq_set_chip_and_handler_name(unsigned int irq, const struct irq_chip *chip,
                                   irq_flow_handler_t handle, const char *name)
{
    irq_set_chip(irq, chip);
    __irq_set_handler(irq, handle, 0, name);
}

void __irq_set_handler(unsigned int irq, irq_flow_handler_t handle, int is_chained,
                       const char *name)
{
    struct lx_sim_desc *p = lx_sim_get(irq);

    (void)name;
    if (!p)
        return;
    p->flow_handler = handle;
    p->chained = is_chained ? 1 : 0;
}

// (linux: kernel/irq/manage.c irq_set_chained_handler_and_data) a chained
// handler owns the parent line: it dispatches the child domain's irqs itself,
// so the line carries no request handler of its own.
void irq_set_chained_handler_and_data(unsigned int irq, irq_flow_handler_t handle,
                                      void *data)
{
    struct lx_sim_desc *p = lx_sim_get(irq);

    if (!p)
        return;
    p->common.handler_data = data;
    __irq_set_handler(irq, handle, 1, NULL);
}

// runs a chained parent's handler from the irq thread (lx_irq.c). returns 1
// when a handler ran, so the caller does not run the (absent) request chain.
int lx_irqdomain_run_chained(unsigned int irq)
{
    struct lx_sim_desc *p = lx_sim_get(irq);

    if (!p || !p->chained || !p->flow_handler)
        return 0;
    preempt_count_add(HARDIRQ_OFFSET);
    p->flow_handler((struct irq_desc *)p);
    preempt_count_sub(HARDIRQ_OFFSET);
    return 1;
}

// (linux: kernel/irq/manage.c irq_set_handler_data)
int irq_set_handler_data(unsigned int irq, void *data)
{
    struct lx_sim_desc *p = lx_sim_get(irq);

    if (!p)
        return -EINVAL;
    p->common.handler_data = data;
    return 0;
}

// (linux: kernel/irq/irqdomain.c irq_domain_set_info) point the irq at its
// hwirq, chip and flow handler. gpiolib's hierarchical map path is the caller.
void irq_domain_set_info(struct irq_domain *domain, unsigned int virq,
                         irq_hw_number_t hwirq, const struct irq_chip *chip,
                         void *chip_data, irq_flow_handler_t handler,
                         void *handler_data, const char *handler_name)
{
    struct lx_sim_desc *p = lx_sim_get(virq);

    if (!p)
        return;
    p->data.domain = domain;
    p->data.hwirq = hwirq;
    p->data.chip = (struct irq_chip *)chip;
    p->data.chip_data = chip_data;
    p->common.handler_data = handler_data;
    __irq_set_handler(virq, handler, 0, handler_name);
}

// (linux: kernel/irq/irqdomain.c) direct two-cell firmware translation.
int irq_domain_translate_twocell(struct irq_domain *d, struct irq_fwspec *fwspec,
                                 unsigned long *out_hwirq, unsigned int *out_type)
{
    (void)d;
    if (fwspec->param_count < 2)
        return -EINVAL;
    *out_hwirq = fwspec->param[0];
    *out_type = fwspec->param[1] & IRQ_TYPE_SENSE_MASK;
    return 0;
}

// (linux: kernel/irq/irqdomain.c) allocate the parent domain's irqs for a
// hierarchy child. without a parent (or a parent that cannot allocate) this is
// -ENOSYS, which is what an unrouted hierarchy reports upstream too.
int irq_domain_alloc_irqs_parent(struct irq_domain *domain, unsigned int irq_base,
                                 unsigned int nr_irqs, void *arg)
{
    if (!domain || !domain->parent)
        return -ENOSYS;
    if (!domain->parent->ops || !domain->parent->ops->alloc)
        return -ENOSYS;
    return domain->parent->ops->alloc(domain->parent, irq_base, nr_irqs, arg);
}

// (linux: kernel/irq/manage.c irq_set_parent)
int irq_set_parent(int irq, int parent_irq)
{
    struct lx_sim_desc *p = lx_sim_get(irq);

    if (!p)
        return -EINVAL;
    p->parent_irq = (unsigned int)parent_irq;
    return 0;
}

static int lx_set_irq_wake_real(struct lx_sim_desc *p, unsigned int on)
{
    if (!p->data.chip)
        return -ENXIO;
    if (p->data.chip->flags & IRQCHIP_SKIP_SET_WAKE)
        return 0;
    if (p->data.chip->irq_set_wake)
        return p->data.chip->irq_set_wake(&p->data, on);
    return -ENXIO;
}

// (linux: kernel/irq/manage.c irq_set_irq_wake) reference-counted so two users
// of one shared line do not disable each other's wakeup.
int irq_set_irq_wake(unsigned int irq, unsigned int on)
{
    struct lx_sim_desc *p = lx_sim_get(irq);
    int ret = 0;

    if (!p)
        return -EINVAL;
    if (on) {
        if (p->wake_depth++ == 0) {
            ret = lx_set_irq_wake_real(p, 1);
            if (ret)
                p->wake_depth = 0;
        }
    } else {
        if (p->wake_depth == 0) {
            pr_warn("Unbalanced IRQ %u wake disable\n", irq);
        } else if (--p->wake_depth == 0) {
            ret = lx_set_irq_wake_real(p, 0);
            if (ret)
                p->wake_depth = 1;
        }
    }
    return ret;
}

// (linux: kernel/irq/irqdesc.c generic_handle_irq_safe) run a mapped irq from
// any context. handle_irq_desc() runs the action before it returns, so an irq
// with an action is injected in place; a mapped irq with no action still has a
// flow handler (a chained parent dispatches its children there).
int generic_handle_irq_safe(unsigned int irq)
{
    struct lx_sim_desc *p = lx_sim_get(irq);

    if (!p)
        return -EINVAL;
    if (lx_irq_inject(p->data.irq) == 0)
        return 0;
    if (p->flow_handler) {
        preempt_count_add(HARDIRQ_OFFSET);
        p->flow_handler((struct irq_desc *)p);
        preempt_count_sub(HARDIRQ_OFFSET);
    }
    return 0;
}

void irq_modify_status(unsigned int irq, unsigned long clr, unsigned long set)
{
    (void)irq; (void)clr; (void)set;
}

struct irq_data *irq_domain_get_irq_data(struct irq_domain *domain,
                                         unsigned int virq)
{
    (void)domain;
    struct lx_sim_desc *p = lx_sim_get(virq);
    return p ? &p->data : NULL;
}

void irq_domain_reset_irq_data(struct irq_data *irq_data)
{
    if (irq_data)
        memset(irq_data, 0, sizeof(*irq_data));
}

struct irq_data *irq_get_irq_data(unsigned int irq)
{
    struct lx_sim_desc *p = lx_sim_get(irq);
    return p ? &p->data : NULL;
}

int irq_set_irq_type(unsigned int irq, unsigned int type)
{
    struct lx_sim_desc *p = lx_sim_get(irq);
    if (!p)
        return 0;
    p->common.state_use_accessors = type & IRQD_TRIGGER_MASK;
    // the pad is programmed here, as __irq_set_trigger does
    if (type && p->data.chip && p->data.chip->irq_set_type) {
        const int rc = p->data.chip->irq_set_type(&p->data, type);
        return rc < 0 ? rc : 0;
    }
    return 0;
}

int irq_set_irqchip_state(unsigned int irq, enum irqchip_irq_state which, bool state)
{
    struct lx_sim_desc *p = lx_sim_get(irq);
    if (!p || !p->data.chip || !p->data.chip->irq_set_irqchip_state)
        return -EINVAL;
    return p->data.chip->irq_set_irqchip_state(&p->data, which, state);
}

// the irq core calls the chip's request/release resource hooks around a
// request; gpiolib uses them to mark the line used as IRQ (gpiochip_lock_as_irq).
int lx_irqdomain_request_resources(unsigned int irq)
{
    struct lx_sim_desc *p = lx_sim_get(irq);

    if (!p || !p->data.chip)
        return 0;
    if (p->data.chip->irq_request_resources)
        return p->data.chip->irq_request_resources(&p->data);
    // an IRQCHIP_IMMUTABLE gpiolib chip (pinctrl-intel) leaves this hook to
    // the core; the core's job is to lock the line as IRQ.
    if (p->data.chip_data && gpiochip_lock_as_irq)
        return gpiochip_lock_as_irq(p->data.chip_data,
                                    irqd_to_hwirq(&p->data));
    return 0;
}

int lx_irqdomain_activate(unsigned int irq)
{
    struct lx_sim_desc *p = lx_sim_get(irq);

    if (!p || !p->data.chip)
        return 0;
    p->level_masked = 0;
    // __setup_irq: no type from the caller means the one the firmware gave
    if (p->common.state_use_accessors & IRQD_TRIGGER_MASK)
        irq_set_irq_type(irq, p->common.state_use_accessors & IRQD_TRIGGER_MASK);
    if (p->data.chip->irq_startup)
        return p->data.chip->irq_startup(&p->data);
    if (p->data.chip->irq_enable)
        p->data.chip->irq_enable(&p->data);
    else if (p->data.chip->irq_unmask)
        p->data.chip->irq_unmask(&p->data);
    return 0;
}

void lx_irqdomain_deactivate(unsigned int irq)
{
    struct lx_sim_desc *p = lx_sim_get(irq);

    if (!p || !p->data.chip)
        return;
    if (p->data.chip->irq_disable)
        p->data.chip->irq_disable(&p->data);
    else if (p->data.chip->irq_mask)
        p->data.chip->irq_mask(&p->data);
}

void lx_irqdomain_release_resources(unsigned int irq)
{
    struct lx_sim_desc *p = lx_sim_get(irq);

    if (!p || !p->data.chip)
        return;
    if (p->data.chip->irq_release_resources) {
        p->data.chip->irq_release_resources(&p->data);
        return;
    }
    if (p->data.chip_data && gpiochip_unlock_as_irq)
        gpiochip_unlock_as_irq(p->data.chip_data, irqd_to_hwirq(&p->data));
}

// pinctrl-intel's shared handler dispatches each pending pad to the child
// domain's irq; raising the container's software line runs that irq's action.
int generic_handle_domain_irq(struct irq_domain *domain, unsigned int hwirq)
{
    unsigned int virq;

    if (!domain || !__irq_resolve_mapping(domain, hwirq, &virq))
        return -EINVAL;
    // handle_level_irq masks and acks before the action, and a oneshot irq is unmasked only
    // after its thread. without that a real pad, held low until its report is read, fires
    // without end.
    struct lx_sim_desc *p = lx_sim_get(virq);
    if (p && p->data.chip) {
        struct irq_chip *c = p->data.chip;
        if (p->common.state_use_accessors & IRQ_TYPE_LEVEL_MASK) {
            __atomic_store_n(&p->level_masked, 1, __ATOMIC_RELEASE);
            if (c->irq_mask)
                c->irq_mask(&p->data);
        }
        if (c->irq_ack)
            c->irq_ack(&p->data);
    }
    lx_irq_raise_soft(virq);
    return 0;
}

// the irq thread is done with this one (lx_irq.c)
void lx_irqdomain_done(unsigned int irq)
{
    struct lx_sim_desc *p = lx_sim_get(irq);

    if (p && p->data.chip && __atomic_exchange_n(&p->level_masked, 0, __ATOMIC_ACQ_REL) &&
        p->data.chip->irq_unmask)
        p->data.chip->irq_unmask(&p->data);
}

void handle_simple_irq(struct irq_desc *desc)
{
    struct lx_sim_desc *p = (struct lx_sim_desc *)desc;
    if (p)
        lx_irq_raise_soft(p->data.irq);
}

__attribute__((weak)) bool irq_work_queue(struct irq_work *work)
{
    if (work && work->func)
        work->func(work);
    return true;
}

__attribute__((weak)) void irq_work_sync(struct irq_work *work)
{
    (void)work;
}

// end of file.

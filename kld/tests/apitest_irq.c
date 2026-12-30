// apitest_irq: the irq-domain and irq-desc core that the gpio and pinctrl cores drive. The container
// has no interrupt controller. A domain virq is one of lx_irq.c's software slots: mapping allocates
// it, request_irq runs the action on the slot's irq thread, and a chained parent's flow handler runs
// from lx_irqdomain_run_chained() as soon as the line is raised.

#include <linux/kernel.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/irqdomain.h>
#include <linux/preempt.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "kimpl/lx_kshim.h"

static int ai_pass, ai_total;

static void ai_result(const char *name, int ok, const char *detail)
{
    lx_log("[apitest] ");
    lx_log(name);
    lx_log(ok ? ": PASS " : ": FAIL ");
    if (detail && detail[0])
        lx_log(detail);
    lx_log("\n");
    ai_total++;
    if (ok)
        ai_pass++;
}

#define AT(name, cond, ...) do { \
    char b_[192]; \
    snprintf(b_, sizeof(b_), __VA_ARGS__); \
    ai_result(name, (cond), b_); \
} while (0)

static int wake_calls, wake_last;

static int ai_set_wake(struct irq_data *d, unsigned int on)
{
    (void)d;
    wake_calls++;
    wake_last = (int)on;
    return 0;
}

static const struct irq_chip ai_chip = {
    .name = "ai-irq",
    .irq_set_wake = ai_set_wake,
};

static irq_hw_number_t ai_map_hwirq;
static void *ai_map_chip_data;

static int ai_map(struct irq_domain *d, unsigned int virq, irq_hw_number_t hwirq)
{
    ai_map_hwirq = hwirq;
    irq_domain_set_info(d, virq, hwirq, &ai_chip, ai_map_chip_data,
                        handle_simple_irq, ai_map_chip_data, "ai-map");
    return 0;
}

static const struct irq_domain_ops ai_map_ops = {
    .map = ai_map,
};

static volatile int ai_action_hits;

static irqreturn_t ai_action(int irq, void *dev)
{
    (void)irq;
    (void)dev;
    ai_action_hits++;
    return IRQ_HANDLED;
}

static int ai_chain_hits;
static int ai_chain_hardirq;
static void *ai_chain_data;
static unsigned int ai_chain_irq;
static void *ai_chain_chip_data;

static void ai_chain_flow(struct irq_desc *desc)
{
    ai_chain_hits++;
    ai_chain_hardirq = in_hardirq() ? 1 : 0;
    ai_chain_data = irq_desc_get_handler_data(desc);
    ai_chain_chip_data = irq_desc_get_chip_data(desc);
    ai_chain_irq = irq_desc_get_irq_data(desc)->irq;
}

static unsigned int ai_pa_irq, ai_pa_nr;
static void *ai_pa_arg;

static int ai_parent_alloc(struct irq_domain *d, unsigned int irq,
                           unsigned int nr_irqs, void *arg)
{
    (void)d;
    ai_pa_irq = irq;
    ai_pa_nr = nr_irqs;
    ai_pa_arg = arg;
    return 0;
}

static const struct irq_domain_ops ai_parent_ops = {
    .alloc = ai_parent_alloc,
};

// a hierarchy domain's .alloc: translate the spec and publish the pad's
// hwirq/chip/flow handler with irq_domain_set_info, like gpiolib does.
static int ai_tree_alloc(struct irq_domain *d, unsigned int irq,
                         unsigned int nr_irqs, void *arg)
{
    struct irq_fwspec *f = arg;
    unsigned long hwirq;
    unsigned int type;

    (void)nr_irqs;
    if (!f || irq_domain_translate_twocell(d, f, &hwirq, &type))
        return -EINVAL;
    irq_domain_set_info(d, irq, hwirq, &ai_chip, NULL, handle_simple_irq,
                        NULL, "ai-tree");
    return 0;
}

static const struct irq_domain_ops ai_tree_ops = {
    .alloc = ai_tree_alloc,
    .translate = irq_domain_translate_twocell,
};

static void test_mapping(void)
{
    int cookie = 0x1234;
    struct irq_domain *d;
    unsigned int virq, again, v = 0;
    struct irq_desc *desc;

    d = irq_domain_create_simple(NULL, 4, 0, &ai_map_ops, NULL);
    AT("irqdom/create_simple", d != NULL, "domain=%p", d);
    if (!d)
        return;

    ai_map_hwirq = ~0UL;
    ai_map_chip_data = &cookie;
    virq = irq_create_mapping(d, 2);
    AT("irqdom/map", virq != 0 && ai_map_hwirq == 2,
       "virq=%u map_hwirq=%lu", virq, (unsigned long)ai_map_hwirq);
    if (!virq) {
        irq_domain_remove(d);
        return;
    }

    AT("irqdom/set_info", irq_get_irq_data(virq) &&
       irq_get_irq_data(virq)->hwirq == 2 &&
       irq_get_irq_data(virq)->domain == d &&
       irq_get_irq_data(virq)->chip_data == &cookie,
       "irq_data hwirq/domain/chip_data");

    again = irq_create_mapping(d, 2);
    AT("irqdom/map_cached", again == virq, "first=%u again=%u", virq, again);

    desc = __irq_resolve_mapping(d, 2, &v);
    AT("irqdom/revmap", desc != NULL && v == virq, "desc=%p virq=%u", desc, v);

    AT("irqdom/map_out_of_range", irq_create_mapping(d, 9) == 0,
       "hwirq 9 outside revmap_size 4");

    // a chip re-installed with a flow handler replaces both in one call.
    irq_set_chip_and_handler_name(virq, &ai_chip, handle_simple_irq, "ai");
    AT("irqdom/set_chip_and_handler",
       irq_get_irq_data(virq)->chip == &ai_chip, "chip re-installed");

    // the action runs in place: generic_handle_irq_safe is synchronous.
    ai_action_hits = 0;
    int req = request_irq(virq, ai_action, 0, "ai-action", &cookie);
    AT("irqdom/request_irq", req == 0, "rc=%d", req);
    if (req == 0) {
        int hrc = generic_handle_irq_safe(virq);
        AT("irqdom/generic_handle_safe",
           hrc == 0 && ai_action_hits == 1,
           "rc=%d hits=%d", hrc, ai_action_hits);
        free_irq(virq, &cookie);
    }

    // a mapped irq with no action is a chained parent: the flow handler runs
    // on the raise, in hardirq context, and the desc accessors read the data
    // irq_set_chained_handler_and_data stored.
    ai_chain_hits = 0;
    ai_chain_hardirq = 0;
    ai_chain_data = NULL;
    ai_chain_irq = 0;
    ai_chain_chip_data = NULL;
    irq_set_chained_handler_and_data(virq, ai_chain_flow, &cookie);
    lx_irq_raise_soft(virq);
    AT("irqdom/chained_accessors",
       ai_chain_hits == 1 && ai_chain_data == &cookie &&
       ai_chain_chip_data == &cookie && ai_chain_irq == virq,
       "hits=%d data=%p chip_data=%p irq=%u", ai_chain_hits, ai_chain_data,
       ai_chain_chip_data, ai_chain_irq);
    AT("irqdom/chained_hardirq", ai_chain_hardirq == 1, "in_hardirq=%d",
       ai_chain_hardirq);

    // wake enable/disable is reference counted, as upstream for shared lines.
    wake_calls = 0;
    wake_last = -1;
    int w1 = irq_set_irq_wake(virq, 1);
    int w2 = irq_set_irq_wake(virq, 1);
    int w3 = irq_set_irq_wake(virq, 0);
    int w4 = irq_set_irq_wake(virq, 0);
    AT("irqdom/wake_refcount",
       w1 == 0 && w2 == 0 && w3 == 0 && w4 == 0 &&
       wake_calls == 2 && wake_last == 0,
       "rc=%d/%d/%d/%d calls=%d last=%d", w1, w2, w3, w4, wake_calls, wake_last);

    irq_dispose_mapping(virq);
    irq_domain_remove(d);
}

static void test_hierarchy(void)
{
    struct irq_domain *parent, *child;
    unsigned long hwirq = 0;
    unsigned int type = 0;
    struct irq_fwspec spec = {
        .fwnode = NULL,
        .param_count = 2,
        .param = { 7, IRQ_TYPE_LEVEL_HIGH | 0x100 },
    };
    int rc;

    parent = irq_domain_create_simple(NULL, 4, 0, &ai_parent_ops, NULL);
    child = parent ? irq_domain_create_hierarchy(parent,
                                                 IRQ_DOMAIN_FLAG_HIERARCHY,
                                                 4, NULL, NULL, NULL) : NULL;
    AT("irqdom/create_hierarchy",
       parent && child && child->parent == parent &&
       child->root == (parent->root ? parent->root : parent),
       "parent=%p child=%p", parent, child);
    if (!parent || !child) {
        if (child)
            irq_domain_remove(child);
        if (parent)
            irq_domain_remove(parent);
        return;
    }

    ai_pa_irq = 0;
    ai_pa_nr = 0;
    ai_pa_arg = NULL;
    rc = irq_domain_alloc_irqs_parent(child, 0x1234, 1, &spec);
    AT("irqdom/alloc_irqs_parent",
       rc == 0 && ai_pa_irq == 0x1234 && ai_pa_nr == 1 && ai_pa_arg == &spec,
       "rc=%d irq=%u nr=%u", rc, ai_pa_irq, ai_pa_nr);

    rc = irq_domain_alloc_irqs_parent(parent, 0x1234, 1, &spec);
    AT("irqdom/alloc_irqs_parent_none", rc == -ENOSYS,
       "no parent -> %d", rc);

    rc = irq_domain_translate_twocell(parent, &spec, &hwirq, &type);
    AT("irqdom/translate_twocell",
       rc == 0 && hwirq == 7 && type == IRQ_TYPE_LEVEL_HIGH,
       "rc=%d hwirq=%lu type=%#x", rc, hwirq, type);

    spec.param_count = 1;
    hwirq = 0;
    rc = irq_domain_translate_twocell(parent, &spec, &hwirq, &type);
    AT("irqdom/translate_short", rc == -EINVAL, "one cell -> %d", rc);

    irq_domain_remove(child);
    irq_domain_remove(parent);
}

// fwspec mapping and the alloc API: what gpiolib's to_irq does for a
// hierarchical gpio domain (translate the pad, allocate the virq, set info).
static void test_fwspec_mapping(void)
{
    struct fwnode_handle *node;
    struct irq_domain *parent, *child, *bare;
    struct irq_fwspec spec = {
        .param_count = 2,
        .param = { 5, IRQ_TYPE_EDGE_RISING },
    };
    struct irq_data *d;
    unsigned int virq, again, v2 = 0;
    int rc;

    node = fwnode_create_software_node(NULL, NULL);
    AT("irqdom/fwspec_node", !IS_ERR(node), "node=%p", node);
    if (IS_ERR(node))
        return;
    spec.fwnode = node;

    parent = irq_domain_create_simple(NULL, 4, 0, &ai_parent_ops, NULL);
    child = parent ? irq_domain_create_hierarchy(parent,
                                                 IRQ_DOMAIN_FLAG_HIERARCHY,
                                                 8, node, &ai_tree_ops, NULL)
                   : NULL;
    AT("irqdom/fwspec_domain", parent && child, "parent=%p child=%p",
       parent, child);
    if (!parent || !child) {
        if (child)
            irq_domain_remove(child);
        if (parent)
            irq_domain_remove(parent);
        fwnode_remove_software_node(node);
        return;
    }

    virq = irq_create_fwspec_mapping(&spec);
    d = virq ? irq_get_irq_data(virq) : NULL;
    AT("irqdom/fwspec_map",
       virq != 0 && d && d->hwirq == 5 && d->domain == child,
       "virq=%u hwirq=%lu", virq, d ? (unsigned long)d->hwirq : 0);
    AT("irqdom/fwspec_type",
       virq && irq_get_trigger_type(virq) == IRQ_TYPE_EDGE_RISING,
       "trigger=%#x", virq ? irq_get_trigger_type(virq) : 0);

    again = irq_create_fwspec_mapping(&spec);
    AT("irqdom/fwspec_cached", again == virq, "first=%u again=%u", virq, again);

    spec.param[1] = IRQ_TYPE_LEVEL_LOW;
    AT("irqdom/fwspec_type_mismatch", irq_create_fwspec_mapping(&spec) == 0,
       "a second trigger type on a mapped line is refused");
    spec.param[1] = IRQ_TYPE_EDGE_RISING;

    // the exported allocation entry point, on another pad of the same domain.
    spec.param[0] = 6;
    rc = __irq_domain_alloc_irqs(child, -1, 1, -1, &spec, false, NULL);
    // resolve first: the detail string is built before the condition is
    // evaluated, so v2 must be a real read, not a side effect of AT().
    int found = rc > 0 && __irq_resolve_mapping(child, 6, &v2) != NULL;
    AT("irqdom/alloc_irqs", rc > 0 && found && v2 == (unsigned)rc,
       "rc=%d revmap=%u", rc, v2);
    if (rc > 0)
        irq_dispose_mapping((unsigned int)rc);

    // a domain with no .alloc cannot allocate (upstream: -ENOSYS).
    bare = irq_domain_create_simple(NULL, 2, 0, NULL, NULL);
    spec.param[0] = 1;
    rc = bare ? __irq_domain_alloc_irqs(bare, -1, 1, -1, &spec, false, NULL)
              : -ENODEV;
    AT("irqdom/alloc_irqs_none", rc == -ENOSYS, "no .alloc -> %d", rc);

    irq_dispose_mapping(virq);
    if (bare)
        irq_domain_remove(bare);
    irq_domain_remove(child);
    irq_domain_remove(parent);
    fwnode_remove_software_node(node);
}

void apitest_irq_run(int *pass, int *total)
{
    lx_log("[apitest] irq: domain core, chained parent, wake refcount\n");

    test_mapping();
    test_hierarchy();
    test_fwspec_mapping();

    *pass += ai_pass;
    *total += ai_total;
}

// end of file.


#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/irq.h>
#include <linux/fwnode.h>
#include <linux/jump_label.h>
#include <linux/kobject_ns.h>
#include <linux/moduleparam.h>
#include <linux/static_call.h>
#include <net/flow_dissector.h>


// data objects: real type, real initial value
// drivers/acpi/utils.c walks its bus list only from the (uncompiled) linux
// acpi core. an empty, self-linked list is the correct "no devices" state.
struct list_head acpi_bus_id_list = { &acpi_bus_id_list, &acpi_bus_id_list };
struct list_head acpi_bus_type    = { &acpi_bus_type, &acpi_bus_type };

// the linux acpi core is not linked; the shim's ACPICA answers the namespace,
// so acpi_disabled stays 0 exactly as on a boot with firmware ACPI present.
int acpi_disabled;
DEFINE_MUTEX(acpi_device_lock);

// upstream kernel/irq/dummychip.c: fixed-vector controllers. the callbacks are
// its noop/noop_ret/ack_bad shapes; the ack path logs instead of printing the
// irq descriptor (the container has no desc printer).
static void aux_noop(struct irq_data *d) { (void)d; }
static unsigned int aux_noop_ret(struct irq_data *d) { (void)d; return 0; }
static void aux_ack_bad(struct irq_data *d)
{
    lx_log("[kld-stub-data] dummy_irq_chip ack on irq ");
    lx_log_u((unsigned long)d->irq);
    lx_log("\n");
}
struct irq_chip dummy_irq_chip = {
    .name        = "dummy",
    .irq_startup = aux_noop_ret,
    .irq_shutdown = aux_noop,
    .irq_ack     = aux_ack_bad,
    .irq_mask    = aux_noop,
    .irq_unmask  = aux_noop,
};

// kernel/bpf/syscall.c DEFINE_STATIC_KEY_FALSE(bpf_stats_enabled_key): the BPF
// program-statistics switch. No BPF program is ever attached in the container,
// so disabled is the true state; net/core/flow_dissector.c's inlined
// bpf_prog_run() reads it as data.
struct static_key_false bpf_stats_enabled_key;

// net/core/filter.c DEFINE_STATIC_KEY_FALSE(bpf_master_redirect_enabled_key):
// raised by bonding when an XDP program on a master device redirects to it.
// include/net/xdp.h's xdp_do_redirect() inline tests it, which is how igb's
// transmit path references it; no master device exists here, so disabled is
// the true state.
struct static_key_false bpf_master_redirect_enabled_key;

// eth.o only takes the address. When net/core/flow_dissector.c is linked
// (CORELIB_COMMON), its initialized dissector wins. Otherwise this zeroed "no keys
// programmed" state is used. It is weak for that reason. It is a data symbol, so
// it must never be a function stub.
__attribute__((weak)) struct flow_dissector flow_keys_basic_dissector;

// gpiolib stores this as the irqchip fwnode identity. The shim's irqdomain never
// creates a fwnode of this type, so no callback is ever called. Using the real type
// keeps the pointer arithmetic and comparisons correct.
const struct fwnode_operations irqchip_fwnode_ops = { };

// kernel/params.c owns the real get/set helpers, but the container has no
// sysfs/module store: __param only stores these pointers, and nothing can
// read or write the parameter. set/get/free are therefore deliberately NULL
// (never dereferenced); the alternative was reading stub code bytes.
__attribute__((weak)) const struct kernel_param_ops param_ops_bool  = { };
const struct kernel_param_ops param_ops_charp = { };
// net/wireless/sysfs.c stores this pointer in class.ns_type (R_X86_64_64 in
// the ieee80211_class data). class_register is the shim's no-op and no sysfs
// class core exists, so the pointer is stored and never dereferenced. the real
// type (and the NET type tag) keeps any future comparison meaningful.
const struct kobj_ns_type_operations net_ns_type_operations = {
    .type = KOBJ_NS_TYPE_NET,
};

// the pinned config has CONFIG_HAVE_STATIC_CALL_INLINE=y: might_resched is a
// NULL static call (DEFINE_STATIC_CALL_NULL), so the key is func=NULL,type=1
// and a conditional call is skipped. a zero array would make the key look
// non-NULL and dereference garbage.
struct static_call_key __SCK__might_resched = { .func = NULL, .type = 1 };

// kernel/time/timer.c reaches preempt_schedule/cond_resched through static
// calls. the call itself goes through lx_sc.c's __SCT__* no-ops; these keys
// only have to exist as DATA (the inline static-call form takes their address).
//
struct static_call_key __SCK__preempt_schedule = { .func = NULL, .type = 1 };
struct static_call_key __SCK__cond_resched = { .func = NULL, .type = 1 };

// end of file.

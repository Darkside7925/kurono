// lx_emul: DATA symbols.
//
// These are the dangerous ones. An auto-generated stub is a zero-arg FUNCTION,
// which satisfies the linker for a data reference but makes the driver read the
// stub's code bytes as if they were the value. That is silent corruption, not a
// loud abort - so every data symbol the census turns up must land here as real
// storage before anything else is trusted.
//
// Compiled in KERNEL context, so the types below are checked against the real
// upstream declarations. A mismatch is a build error rather than a mystery.
//
// end

#include <linux/kernel.h>
#include <linux/utsname.h>
#include <linux/hex.h>
#include <linux/bitrev.h>
#include <linux/crash_dump.h>
#include <linux/kstrtox.h>
#include <linux/ratelimit.h>
#include <linux/sprintf.h>
#include <net/net_namespace.h>
#include <linux/module.h>
#include <linux/jiffies.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/workqueue.h>
#include <linux/cpumask.h>
#include <linux/moduleparam.h>
#include <linux/netdevice.h>
#include <asm/processor.h>
#include <asm/current.h>
#include <linux/jump_label.h>
#include <linux/sched.h>
#include <linux/suspend.h>
#include <net/udp_tunnel.h>
#include <linux/device/class.h>
#include <linux/list.h>
#include <linux/refcount.h>
#include <net/netns/generic.h>
#include <asm/pgtable_types.h>
#include <linux/sched/task.h>
#include <linux/user_namespace.h>
#include <linux/console.h>

// time base
// the real jiffies counter. lx_time.c advances it from the monotonic clock;
// declaring it here keeps all shim DATA in one place.
unsigned long volatile __jiffy_arch_data jiffies = INITIAL_JIFFIES;
// arch/x86/kernel/vmlinux.lds.S aliases the two (`jiffies = jiffies_64;`); a
// container has no such linker script, so jiffies_64 gets its own storage and
// lx_jiffies_update() (lx_time.c) writes both. Weak: a family that links
// kernel/time/timer.c keeps the upstream jiffies_64 (the timer wheel's clock);
// the update still writes it, so the two never disagree.
__attribute__((weak)) u64 jiffies_64 = INITIAL_JIFFIES;

// module identity
// THIS_MODULE resolves to &__this_module. Drivers pass it around as an owner
// token and read .name; they must never get a code-bytes-as-struct read.
struct module __this_module = {
    .name  = KBUILD_MODNAME,
    .state = MODULE_STATE_LIVE,
};

// address-space bases so the driver's virt_to_phys and page_to_virt macros work
// in a container with no direct map. dma must go through the broker, not these.
unsigned long phys_base        = 0;
unsigned long page_offset_base = 0;
unsigned long vmemmap_base     = 0;

// the uaccess range check that access_ok() expands inline. it lives here because
// every driver family needs it, and user pointers stay below the 47-bit boundary.
unsigned long USER_PTR_MAX = (1ul << 47) - PAGE_SIZE;

// the container has one cpu online and one network and uts namespace.

// net_namespace_list is walked by for_each_net()/for_each_net_rcu(): mac80211_
// hwsim's per-group frame delivery iterates it, and the netlink listeners do
// too. it must therefore be REAL DATA that actually contains init_net, not a
// generated stub (which would be code bytes read as a list_head).
// lx_netns_init() (below) links init_net into it at load time.
LIST_HEAD(net_namespace_list);

struct net init_net;

// link the one namespace into the list and give it a perns generic table before
// any driver runs. a constructor is the earliest point: the hwsim family's
// pernet registration allocates into init_net.gen, and every for_each_net()
// walk must see init_net. idempotent, because a statically linked container can
// run it once but a second call costs nothing.
__attribute__((constructor)) static void lx_netns_init(void)
{
    if (!list_empty(&net_namespace_list))
        return;
    INIT_LIST_HEAD(&init_net.list);
    list_add_tail(&init_net.list, &net_namespace_list);
    INIT_LIST_HEAD(&init_net.exit_list);
    refcount_set(&init_net.passive, 1);
}
struct uts_namespace init_uts_ns;
enum system_states system_state = SYSTEM_RUNNING;
atomic_t __num_online_cpus = ATOMIC_INIT(1);
const char hex_asc[] = "0123456789abcdef";
const char hex_asc_upper[] = "0123456789ABCDEF";
char __start_rodata[] = { 0 };
char __end_rodata[] = { 0 };

struct cpumask __cpu_online_mask = { .bits = { 1 } };
// lib/group_cpus.c walks cpu_present_mask when it groups queues across CPUs;
// on a one-cpu container present == online.
struct cpumask __cpu_present_mask = { .bits = { 1 } };
// one shim cpu. a generated stub here was read as code bytes by
// num_possible_cpus()/for_each_possible_cpu.
struct cpumask __cpu_possible_mask = { .bits = { 1 } };
// read by for_each_cpu/for_each_possible_cpu and every per-cpu array sizing.
// one cpu, like the masks above; the drm shim's constructor may raise it to the
// host count for its own arrays, which is why it lives here rather than in a
// family-only file.
unsigned int nr_cpu_ids = 1;
// read by cpumask_any_and_distribute/for_each_cpu loops in the timer/workqueue/
// hrtimer cores. it is the same one-cpu answer as online/possible above and is
// not specific to any one core, so it lives with them rather than in a
// family-only bottom-layer file (timertest links hrtimer without workqueue).
//
struct cpumask __cpu_active_mask = { .bits = { 1 } };
// kernel/cpu.c: no cpu is ever going offline in a container, so the dying mask
// is empty. read by for_each_cpu loops via cpumask_andnot.
struct cpumask __cpu_dying_mask;
// per_cpu_ptr() adds __per_cpu_offset[cpu]; all zero means the single copy
// pcpu_alloc_noprof() returns is every "cpu's" copy.
unsigned long __per_cpu_offset[64];

// boot_cpu_data is read for cache line size / capability bits. zeroed with a
// sane cache alignment so alignment maths does not divide by zero.
struct cpuinfo_x86 boot_cpu_data = {
    .x86_clflush_size    = 64,
    .x86_cache_alignment = 64,
};

// arch/x86/kernel/cpu/common.c: the per-cpu copy modules read through
// per_cpu(cpu_info, cpu). One cpu, so one copy; zeroed (the CPU features a
// container may branch on are answered by the shim's cpu_has helpers).
//
DEFINE_PER_CPU_READ_MOSTLY(struct cpuinfo_x86, cpu_info);

// per-cpu offset: single cpu, no per-cpu area, so zero.
unsigned long this_cpu_off = 0;

// the per-cpu block x86 reads for current and preempt_count. if this is a function
// stub, probe reads code bytes as this struct and crashes.
static struct task_struct lx_shared_current;
static struct signal_struct lx_dummy_signal;
static struct pid lx_dummy_pid;

// what `current` is in files built without shim-timer, in either kernel version
struct task_struct *lx_shared_task(void) { return &lx_shared_current; }

// the shared `current` has to be plausible enough for header-inline code that
// dereferences it. drm_file_alloc() is the first such user: task_tgid(current)
// reads current->signal->pids[PIDTYPE_TGID]. fill in a one-process signal/pid
// pair once, before any driver code runs.
void lx_task_shared_init(void)
{
    if (lx_shared_current.signal)
        return;
    refcount_set(&lx_dummy_pid.count, 1);
    lx_dummy_signal.pids[PIDTYPE_PID] = &lx_dummy_pid;
    lx_dummy_signal.pids[PIDTYPE_TGID] = &lx_dummy_pid;
    lx_shared_current.signal = &lx_dummy_signal;
    lx_shared_current.group_leader = &lx_shared_current;
    lx_shared_current.real_parent = &lx_shared_current;
    lx_shared_current.pid = 1;
    lx_shared_current.tgid = 1;
}

#ifdef KLD_LX618
// 6.18 split pcpu_hot into plain per-cpu variables. same values: the shared
// dummy task, cpu 0.
DEFINE_PER_CPU_CACHE_HOT(struct task_struct *, current_task) = &lx_shared_current;
DEFINE_PER_CPU_CACHE_HOT(int, __preempt_count) = 0;
DEFINE_PER_CPU_CACHE_HOT(int, cpu_number) = 0;
DEFINE_PER_CPU_CACHE_HOT(unsigned long, cpu_current_top_of_stack) = 0;
#else
struct pcpu_hot pcpu_hot = {
    .current_task    = &lx_shared_current,
    .preempt_count   = 0,
    .cpu_number      = 0,
    .top_of_stack    = NULL,
};
#endif

// the const alias of the per-cpu block that 6.12's get_current() reads. it must be
// real data, and the assembler alias has to sit in the object that defines the block.
#ifdef KLD_LX618
__asm__(".globl const_current_task\n.set const_current_task, current_task\n"
        ".globl const_cpu_current_top_of_stack\n"
        ".set const_cpu_current_top_of_stack, cpu_current_top_of_stack\n");
#else
__asm__(".globl const_pcpu_hot\n.set const_pcpu_hot, pcpu_hot\n");
#endif

// the pci bus type is a real data object shared by every family: lx_pci.c
// points its synthetic pci_dev's dev.bus at &pci_bus_type, which is what
// dev_is_pci() and the drm core compare against. platform_bus_type lives in
// lx_device.c with its match/probe/remove callbacks (the touchpad family
// binds platform drivers to it).
struct bus_type pci_bus_type = {
    .name = "pci",
};

// softnet_data is per-cpu NAPI/backlog state. Real storage so napi_schedule and
// friends have something valid to touch.
struct softnet_data softnet_data;

// a static_key the vmemmap-optimisation checks expand into. Zeroed = disabled,
// which is correct: there is no hugetlb vmemmap optimisation in a container.
// Must be DATA - a stub here is read as a key value, not called.
struct static_key_false hugetlb_optimize_vmemmap_key;

// workqueues
// system_wq and friends now live in lx_work.c next to the real workqueue
// implementation they point at.

// power management
// DATA: pm_suspend_global_flags is read by drivers' suspend paths. zero = no
// suspend-to-idle / no firmware-assisted suspend, which is the truth here.
unsigned int pm_suspend_global_flags;
// read by usbcore's hcd-pci and pm paths, and by the drm core's power nodes. The container never
// suspends, so ON (0) is the value. pm_wq is the async suspend queue owned by kernel/power/main.c. The
// usb hcd registers work on it at removal time only, but it has to be a real pointer (system_wq), not
// code bytes. Both are defined here so every family links them.
suspend_state_t pm_suspend_target_state;
struct workqueue_struct *pm_wq;
// drivers/base/power/sysfs.c: the attribute-group name every device PM node
// uses; the container's sysfs is inert but the pointer is data.
const char power_group_name[] = "power";

// slab
// kmalloc_caches is indexed by kmalloc's inlined size lookup. All-NULL is safe
// because lx_mem.c implements the allocation entry points directly rather than
// walking these caches.
struct kmem_cache *kmalloc_caches[NR_KMALLOC_TYPES][KMALLOC_SHIFT_HIGH + 1];

// module parameters
// e1000e declares module_param arrays. The ops structs are only invoked when
// parameters are actually parsed from a command line, which a container does
// not do - but they must EXIST as data because the param tables point at them.
const struct kernel_param_ops param_ops_int   = { 0 };
const struct kernel_param_ops param_ops_uint  = { 0 };
const struct kernel_param_ops param_array_ops = { 0 };

// param_get_int is address-taken by param_ops_bint (and by the STANDARD_PARAM_DEF
// family), so it must be a real function, not a generated stub. upstream body
// from kernel/params.c's STANDARD_PARAM_DEF(int, int, "%d", kstrtoint).
int param_set_int(const char *val, const struct kernel_param *kp)
{
    return kstrtoint(val, 0, kp->arg);
}
int param_get_int(char *buffer, const struct kernel_param *kp)
{
    return scnprintf(buffer, PAGE_SIZE, "%d\n", *(int *)kp->arg);
}
int param_set_bint(const char *val, const struct kernel_param *kp)
{
    bool v;
    if (!val) val = "1";
    int ret = kstrtobool(val, &v);
    if (!ret)
        *(int *)kp->arg = v;
    return ret;
}
const struct kernel_param_ops param_ops_bint = {
    .flags = KERNEL_PARAM_OPS_FL_NOARG,
    .set = param_set_bint,
    .get = param_get_int,
};
// STANDARD_PARAM_DEF(ulong, unsigned long, "%lu", kstrtoul).
int param_set_ulong(const char *val, const struct kernel_param *kp)
{
    return kstrtoul(val, 0, kp->arg);
}
int param_get_ulong(char *buffer, const struct kernel_param *kp)
{
    return scnprintf(buffer, PAGE_SIZE, "%lu\n", *(unsigned long *)kp->arg);
}
const struct kernel_param_ops param_ops_ulong = {
    .set = param_set_ulong,
    .get = param_get_ulong,
};

// ullong/ushort are the same story but get real bodies: they are cheap, and a
// driver that reads them through sysfs/module_param would otherwise get the
// stub's code byte as a function pointer. Upstream bodies from kernel/params.c.
//
static int lx_param_set_ullong(const char *val, const struct kernel_param *kp)
{
    return kstrtoull(val, 0, kp->arg);
}

static int lx_param_get_ullong(char *buffer, const struct kernel_param *kp)
{
    return scnprintf(buffer, PAGE_SIZE, "%llu\n", *(unsigned long long *)kp->arg);
}

const struct kernel_param_ops param_ops_ullong = {
    .set = lx_param_set_ullong,
    .get = lx_param_get_ullong,
};

static int lx_param_set_ushort(const char *val, const struct kernel_param *kp)
{
    return kstrtou16(val, 0, kp->arg);
}

static int lx_param_get_ushort(char *buffer, const struct kernel_param *kp)
{
    return scnprintf(buffer, PAGE_SIZE, "%hu\n", *(unsigned short *)kp->arg);
}

const struct kernel_param_ops param_ops_ushort = {
    .set = lx_param_set_ushort,
    .get = lx_param_get_ushort,
};

// block/disk-events.c also stores param_get_ulong in its own param_ops struct
// (events_dfl_poll_msecs). The body is the STANDARD_PARAM_DEF(ulong) above -
// a second definition here is a duplicate-symbol build error.

// the module parameter callbacks that the firmware loader and usbcore reference.
// nothing in a container parses a module parameter.
int param_set_copystring(const char *val, const struct kernel_param *kp)
{
    const struct kparam_string *kps = kp->str;

    if (!val)
        return 0;
    if (strnlen(val, kps->maxlen) == kps->maxlen) {
        pr_err("%s: string doesn't fit in %u chars.\n",
               kp->name, kps->maxlen - 1);
        return -ENOSPC;
    }
    strcpy(kps->string, val);
    return 0;
}

int param_get_string(char *buffer, const struct kernel_param *kp)
{
    const struct kparam_string *kps = kp->str;

    return scnprintf(buffer, PAGE_SIZE, "%s\n", kps->string);
}

const struct kernel_param_ops param_ops_string = {
    .set = param_set_copystring,
    .get = param_get_string,
};

// kernel/printk/printk.c: the ratelimit state behind printk_ratelimit()
// ___ratelimit() (lx_device.c) always lets the message through because the
// container log is the only sink, but the state object is still real DATA that
// __printk_ratelimit() hands it. 5s/10 = upstream printk_ratelimit_state.
DEFINE_RATELIMIT_STATE(printk_ratelimit_state, 5 * HZ, 10);

// kernel/cpu.c: the compressed cpumask_of() table
// One entry per single-bit mask. cpumask_of(cpu) returns &cpu_bit_bitmap[1 +
// cpu % BITS_PER_LONG][0]; a generated function stub read as a table is silent
// corruption, so this must be real storage. Copied from the pinned tree;
// NR_CPUS is 64 and BITS_TO_LONGS(64) is 1.
#define MASK_DECLARE_1(x) [x+1][0] = (1UL << (x))
#define MASK_DECLARE_2(x) MASK_DECLARE_1(x), MASK_DECLARE_1(x+1)
#define MASK_DECLARE_4(x) MASK_DECLARE_2(x), MASK_DECLARE_2(x+2)
#define MASK_DECLARE_8(x) MASK_DECLARE_4(x), MASK_DECLARE_4(x+4)

const unsigned long cpu_bit_bitmap[BITS_PER_LONG + 1][BITS_TO_LONGS(NR_CPUS)] = {
    MASK_DECLARE_8(0),  MASK_DECLARE_8(8),
    MASK_DECLARE_8(16), MASK_DECLARE_8(24),
#if BITS_PER_LONG > 32
    MASK_DECLARE_8(32), MASK_DECLARE_8(40),
    MASK_DECLARE_8(48), MASK_DECLARE_8(56),
#endif
};
#undef MASK_DECLARE_1
#undef MASK_DECLARE_2
#undef MASK_DECLARE_4
#undef MASK_DECLARE_8

// net/ipv4/udp_tunnel_nic.c: no driver registers tunnel offload
// The inline udp_tunnel_nic_* helpers in include/net/udp_tunnel.h do nothing
// while this pointer is NULL, which is exactly the upstream state before any
// NIC calls udp_tunnel_nic_add_port().
const struct udp_tunnel_nic_ops *udp_tunnel_nic_ops;


// numa topology: one node
// the container is one process on one host node; x86_64's defconfig enables
// CONFIG_NUMA, so the page allocator's node_online()/numa_mem_id() must see a
// sane single-node mask instead of a generated stub.
int numa_node;
nodemask_t node_states[NR_NODE_STATES] = {
    [N_POSSIBLE] = { .bits = { 1UL } },
    [N_ONLINE]   = { .bits = { 1UL } },
    [N_MEMORY]   = { .bits = { 1UL } },
    [N_CPU]      = { .bits = { 1UL } },
};

// lib/bitrev.c: the bit-reversal table
// bitrev8() indexes this table (x86 does not select HAVE_ARCH_BITREVERSE), so
// it is real DATA: the generated zero-arg stub would return its own code byte
// as a table address. Copied from the pinned tree.
const u8 byte_rev_table[256] = {
    0x00, 0x80, 0x40, 0xc0, 0x20, 0xa0, 0x60, 0xe0,
    0x10, 0x90, 0x50, 0xd0, 0x30, 0xb0, 0x70, 0xf0,
    0x08, 0x88, 0x48, 0xc8, 0x28, 0xa8, 0x68, 0xe8,
    0x18, 0x98, 0x58, 0xd8, 0x38, 0xb8, 0x78, 0xf8,
    0x04, 0x84, 0x44, 0xc4, 0x24, 0xa4, 0x64, 0xe4,
    0x14, 0x94, 0x54, 0xd4, 0x34, 0xb4, 0x74, 0xf4,
    0x0c, 0x8c, 0x4c, 0xcc, 0x2c, 0xac, 0x6c, 0xec,
    0x1c, 0x9c, 0x5c, 0xdc, 0x3c, 0xbc, 0x7c, 0xfc,
    0x02, 0x82, 0x42, 0xc2, 0x22, 0xa2, 0x62, 0xe2,
    0x12, 0x92, 0x52, 0xd2, 0x32, 0xb2, 0x72, 0xf2,
    0x0a, 0x8a, 0x4a, 0xca, 0x2a, 0xaa, 0x6a, 0xea,
    0x1a, 0x9a, 0x5a, 0xda, 0x3a, 0xba, 0x7a, 0xfa,
    0x06, 0x86, 0x46, 0xc6, 0x26, 0xa6, 0x66, 0xe6,
    0x16, 0x96, 0x56, 0xd6, 0x36, 0xb6, 0x76, 0xf6,
    0x0e, 0x8e, 0x4e, 0xce, 0x2e, 0xae, 0x6e, 0xee,
    0x1e, 0x9e, 0x5e, 0xde, 0x3e, 0xbe, 0x7e, 0xfe,
    0x01, 0x81, 0x41, 0xc1, 0x21, 0xa1, 0x61, 0xe1,
    0x11, 0x91, 0x51, 0xd1, 0x31, 0xb1, 0x71, 0xf1,
    0x09, 0x89, 0x49, 0xc9, 0x29, 0xa9, 0x69, 0xe9,
    0x19, 0x99, 0x59, 0xd9, 0x39, 0xb9, 0x79, 0xf9,
    0x05, 0x85, 0x45, 0xc5, 0x25, 0xa5, 0x65, 0xe5,
    0x15, 0x95, 0x55, 0xd5, 0x35, 0xb5, 0x75, 0xf5,
    0x0d, 0x8d, 0x4d, 0xcd, 0x2d, 0xad, 0x6d, 0xed,
    0x1d, 0x9d, 0x5d, 0xdd, 0x3d, 0xbd, 0x7d, 0xfd,
    0x03, 0x83, 0x43, 0xc3, 0x23, 0xa3, 0x63, 0xe3,
    0x13, 0x93, 0x53, 0xd3, 0x33, 0xb3, 0x73, 0xf3,
    0x0b, 0x8b, 0x4b, 0xcb, 0x2b, 0xab, 0x6b, 0xeb,
    0x1b, 0x9b, 0x5b, 0xdb, 0x3b, 0xbb, 0x7b, 0xfb,
    0x07, 0x87, 0x47, 0xc7, 0x27, 0xa7, 0x67, 0xe7,
    0x17, 0x97, 0x57, 0xd7, 0x37, 0xb7, 0x77, 0xf7,
    0x0f, 0x8f, 0x4f, 0xcf, 0x2f, 0xaf, 0x6f, 0xef,
    0x1f, 0x9f, 0x5f, 0xdf, 0x3f, 0xbf, 0x7f, 0xff,
};

// kernel/elfcorehdr.c: not a crash kernel
// CONFIG_CRASH_DUMP is on in the pinned config, so drivers call
// is_kdump_kernel() at probe, which reads this. ELFCORE_ADDR_MAX means "no
// vmcoreinfo header was passed": the container is not a kdump kernel.
unsigned long long elfcorehdr_addr = ELFCORE_ADDR_MAX;

// x86 paging: the default mask applied to every __pgprot()
// arch/x86/mm/init_64.c's value. sound/core/memalloc.c's page-protection path
// reads it through __pgprot_mask()/pgprot_writecombine.
pteval_t __default_kernel_pte_mask __read_mostly = ~0;

// sound/sound_core.c: the /sys/class/sound device class. ALSA registers its card and control devices
// against this class, even without sysfs. sound/core/init.c stores the pointer on every device, and
// the class's dev_release is the only callback that matters there. The container never creates a sysfs
// node, so the release callback is not needed here. The object keeps its upstream name anyway.
const struct class sound_class = {
    .name = "sound",
};

// drivers/firmware/dmi_scan.c: the "is a DMI table present" flag. No DMI or SMBIOS table is exposed to
// the container (lx_misc.c answers dmi_get_system_info with NULL), so this is 0. The ASoC core's
// snd_soc_set_dmi_name() then takes its early return, and every DMI quirk is skipped. It is real data
// because soc-core.c reads it by value.
int dmi_available;

// TTY core data symbols for the usb-serial family. The TTY core refers to these objects. Only console
// enumeration and the task-list walk on hangup touch them, and a container never runs either (no
// sysfs, no vt, no hangup in the test). Their address still has to be real storage, not an auto-stub.
// Weak:
struct task_struct init_task __attribute__((weak));
struct user_namespace init_user_ns __attribute__((weak));
rwlock_t tasklist_lock __attribute__((weak));
struct hlist_head console_list __attribute__((weak)) = { .first = NULL };

// end of file.

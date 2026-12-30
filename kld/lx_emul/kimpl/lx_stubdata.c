// lx_emul: generic kernel DATA that drivers read but no object in a container defines. This is the
// `stubdata` class of kld/CENSUS.md. An auto-generated zero-argument function stub satisfies the
// linker, but the driver's code then reads the stub's machine code as the value of the object. So
// every object here has its real upstream type and the value a container would have.

#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/dcache.h>
#include <linux/device.h>
#include <linux/ww_mutex.h>
#include <linux/input.h>
#include <linux/i2c.h>
#include <linux/uuid.h>
#include <linux/mm.h>
#include <linux/time.h>
#include <linux/delay.h>
#include <linux/panic.h>
#include <linux/hrtimer.h>
#include <linux/relay.h>
#include <linux/serio.h>
#include <linux/hid.h>
#include <linux/termios_internal.h>
#include <linux/i8253.h>
#include <linux/spinlock.h>
#include <net/cfg80211.h>
#include <net/flow_dissector.h>
#include <net/net_namespace.h>
#include <sound/core.h>
#include <sound/info.h>
#include <sound/pcm.h>
#include <sound/hdaudio.h>
#include <asm/paravirt_types.h>
#include <asm/hypervisor.h>
#include <asm/x86_init.h>
#include <linux/component.h>
#include <linux/dma-fence.h>
#include <linux/highuid.h>
#include <linux/irqdomain.h>
#include <linux/kthread.h>
#include <linux/mmzone.h>
#include <linux/numa.h>
#include <linux/vmstat.h>
#include <drm/drm_print.h>
#include <drm/drm_device.h>
#include <drm/drm_managed.h>
#include <linux/mempool.h>
#include <linux/slab.h>
#include <linux/acpi.h>
#include <linux/ioport.h>
#include <asm/mshyperv.h>
#include <drm/intel/i915_drm.h>

// net: 802.1H LLC/SNAP encapsulation
// net/wireless/util.c. mac80211's tx path compares/encapsulates with these
// arrays in .text, so a function stub here rewrote every 802.1H frame header.
__attribute__((weak)) const unsigned char rfc1042_header[] __aligned(2) =
    { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };
__attribute__((weak)) const unsigned char bridge_tunnel_header[] __aligned(2) =
    { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0xf8 };

// net/core/flow_dissector.c: the initialized flow dissector used with no
// keys programmed. The real core object (CORELIB_COMMON) wins where linked.
__attribute__((weak)) struct flow_dissector flow_keys_dissector __read_mostly;

// net/core/net_namespace.c: the list every namespace is registered on. A
// container has no netns alive: an empty, self-linked list is exactly the
// state before setup_net() runs.
__attribute__((weak)) struct list_head net_namespace_list =
    { &net_namespace_list, &net_namespace_list };

// x86: paravirt I/O delay include/asm/io.h's slow_down_io() (every inb_p/outb_p) calls through
// pv_ops.cpu.io_delay. arch/x86/kernel/paravirt.c points it at native_io_delay, which writes port
// 0x80. A ring-3 container cannot do that, so this uses upstream's IO_DELAY_TYPE_UDELAY branch
// (udelay(2)). All other pv_ops fields stay zero:
static void lx_io_delay(void)
{
    udelay(2);
}

__attribute__((weak)) struct paravirt_patch_template pv_ops = {
    .cpu.io_delay = lx_io_delay,
};

// usb
// drivers/usb/common/common.c: the debugfs directory root. debugfs is inert in
// a container (lx_misc.c's create_dir answers NULL), so NULL is the true value.
__attribute__((weak)) struct dentry *usb_debug_root;

// drivers/usb/core/hcd.c: number of registered HCDs; hcd-pci's remove path tests it before
// tearing down the shared bus state. Zero = none registered yet is wrong for a live container,
// so the strong usbcore definition wins there. This weak one only keeps the link working for a
// row that does not link it.
__attribute__((weak)) unsigned long usb_hcds_loaded;

// tty
// drivers/tty/tty_io.c: the termios every tty driver starts from. usb-serial
// and cdc-acm copy it in probe. Same initializer as upstream.
__attribute__((weak)) struct ktermios tty_std_termios = {
    .c_iflag = ICRNL | IXON,
    .c_oflag = OPOST | ONLCR,
    .c_cflag = B38400 | CS8 | CREAD | HUPCL,
    .c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK |
               ECHOCTL | ECHOKE | IEXTEN,
    .c_cc = INIT_C_CC,
    .c_ispeed = 38400,
    .c_ospeed = 38400,
};

// i2c
// drivers/i2c/i2c-core-base.c. The bus/type identity pointers are compared in
// drivers (`dev->bus == &i2c_bus_type`), and the names are what the device
// core prints; the match/probe/release callbacks are the i2c core's own and
// are present whenever the core object itself is linked.
__attribute__((weak)) const struct bus_type i2c_bus_type = {
    .name = "i2c",
};
__attribute__((weak)) const struct device_type i2c_adapter_type;
__attribute__((weak)) const struct device_type i2c_client_type;

// drivers/i2c/i2c-boardinfo.c: the board-info registry and the first bus
// number the core may hand out dynamically. Empty registry, zero = dynamic
// numbering starts at bus 0, exactly the pre-registration state.
__attribute__((weak)) DECLARE_RWSEM(__i2c_board_lock);
__attribute__((weak)) struct list_head __i2c_board_list =
    { &__i2c_board_list, &__i2c_board_list };
__attribute__((weak)) int __i2c_first_dynamic_bus_num;

// input
// drivers/input/input.c: the class evdev/joydev/mousedev attach their devices
// to. Name and device-node callback are the reachable parts in a container;
// the class's group/uevent hooks are the input core's own.
__attribute__((weak)) const struct class input_class = {
    .name = "input",
};

// sound
// sound/core/sound.c: the ALSA character-device major and the card limit. Both
// are assigned by snd_card_new(); zero is the pre-init value and the card layer
// (linked in the snd families) replaces this weak storage with its own.
__attribute__((weak)) int snd_major;
__attribute__((weak)) int snd_ecards_limit;

// sound/core/info.c: /proc/asound/seq root; the procfs shim hands back a dummy
// entry and creates no tree, so NULL is the true value. upstream defines the
// object only under CONFIG_SND_PROC_FS (sound/info.h turns it into the NULL
// macro otherwise), so mirror that guard: the snd families build with
// SND_PROC_FS=n and would otherwise collide with the macro.
#ifdef CONFIG_SND_PROC_FS
__attribute__((weak)) struct snd_info_entry *snd_seq_root;
#endif

// sound/core/oss/mixer_oss.c: the OSS mixer notification hook, NULL until the
// OSS mixer is initialized. The inline wrappers check it before calling.
__attribute__((weak)) int (*snd_mixer_oss_notify_callback)(struct snd_card *card,
                                                           int cmd);

// sound/core/pcm_lib.c and sound/pci/hda/hda_codec.c: the standard channel
// maps codecs advertise. Copied from the pinned tree; every entry is
// reachable from snd_pcm_add_chmap_ctls() in probe.
__attribute__((weak)) const struct snd_pcm_chmap_elem snd_pcm_std_chmaps[] = {
    { .channels = 1, .map = { SNDRV_CHMAP_MONO } },
    { .channels = 2, .map = { SNDRV_CHMAP_FL, SNDRV_CHMAP_FR } },
    { .channels = 4, .map = { SNDRV_CHMAP_FL, SNDRV_CHMAP_FR, SNDRV_CHMAP_RL, SNDRV_CHMAP_RR } },
    { .channels = 6, .map = { SNDRV_CHMAP_FL, SNDRV_CHMAP_FR, SNDRV_CHMAP_RL, SNDRV_CHMAP_RR, SNDRV_CHMAP_FC, SNDRV_CHMAP_LFE } },
    { .channels = 8, .map = { SNDRV_CHMAP_FL, SNDRV_CHMAP_FR, SNDRV_CHMAP_RL, SNDRV_CHMAP_RR, SNDRV_CHMAP_FC, SNDRV_CHMAP_LFE, SNDRV_CHMAP_SL, SNDRV_CHMAP_SR } },
    { }
};
__attribute__((weak)) const struct snd_pcm_chmap_elem snd_pcm_alt_chmaps[] = {
    { .channels = 1, .map = { SNDRV_CHMAP_MONO } },
    { .channels = 2, .map = { SNDRV_CHMAP_FL, SNDRV_CHMAP_FR } },
    { .channels = 4, .map = { SNDRV_CHMAP_FL, SNDRV_CHMAP_FR, SNDRV_CHMAP_RL, SNDRV_CHMAP_RR } },
    { .channels = 6, .map = { SNDRV_CHMAP_FL, SNDRV_CHMAP_FR, SNDRV_CHMAP_FC, SNDRV_CHMAP_LFE, SNDRV_CHMAP_RL, SNDRV_CHMAP_RR } },
    { .channels = 8, .map = { SNDRV_CHMAP_FL, SNDRV_CHMAP_FR, SNDRV_CHMAP_FC, SNDRV_CHMAP_LFE, SNDRV_CHMAP_RL, SNDRV_CHMAP_RR, SNDRV_CHMAP_SL, SNDRV_CHMAP_SR } },
    { }
};
__attribute__((weak)) const struct snd_pcm_chmap_elem snd_pcm_2_1_chmaps[] = {
    { .channels = 2, .map = { SNDRV_CHMAP_FL, SNDRV_CHMAP_FR } },
    { .channels = 4, .map = { SNDRV_CHMAP_FL, SNDRV_CHMAP_FR, SNDRV_CHMAP_LFE, SNDRV_CHMAP_LFE } },
    { }
};

// sound/hda/hda_bus_type.c: the HD-audio bus type the codec devices live on.
__attribute__((weak)) const struct bus_type snd_hda_bus_type = {
    .name = "hdaudio",
};

// serial / hid bus identity
__attribute__((weak)) const struct bus_type serio_bus = {
    .name = "serio",
};
__attribute__((weak)) const struct bus_type hid_bus_type = {
    .name = "hid",
};

// misc kernel DATA
// lib/uuid.c: the all-zero GUID. (drm families define it strong already.)
__attribute__((weak)) const guid_t guid_null;

// mm/page_alloc.c: total managed RAM in pages. The drm shim sets this from the
// broker's memory size; a container without that answer has 0 pages.
__attribute__((weak)) atomic_long_t _totalram_pages = ATOMIC_LONG_INIT(0);

// kernel/panic.c: the blink callback a panic invokes every 500 ms. NULL is the
// state before panic_setup()/i8042 register one, and the panic path checks it.
__attribute__((weak)) long (*panic_blink)(int state);

// kernel/time/time.c: the obsolete settimeofday() timezone; zero offset is the
// unset state. bnxt_en's firmware clock helper reads it.
__attribute__((weak)) struct timezone sys_tz;

// lib/bust_spinlocks.c: set while a panic/oops prints. Zero in a container.
__attribute__((weak)) int oops_in_progress;

// kernel/time/hrtimer.c: the low-resolution tick period in ns; sound's
// timer-based PCM timestamping reads it. HZ is 1000 in the container view.
__attribute__((weak)) unsigned int hrtimer_resolution = NSEC_PER_SEC / 1000;

// kernel/relay.c: the file operations of a relay channel's debugfs file. The
// struct itself is data the mt76 debugfs tables store; debugfs creates no
// file in a container, so the empty operations are never invoked.
__attribute__((weak)) const struct file_operations relay_file_operations;

// kernel/dma.c / arch/x86/kernel/i8253.c: the legacy bus locks. pcspkr and
// the i8253-based sound drivers take them around port writes; the shim's
// port I/O is a broker call, so the locks only have to exist as DATA.
__attribute__((weak)) DEFINE_SPINLOCK(dma_spin_lock);
__attribute__((weak)) DEFINE_RAW_SPINLOCK(i8253_lock);

// wifi driver-core DATA (shared, exported by the base modules)
// drivers/net/wireless/intel/iwlegacy/common.c: the broadcast address the
// i-legacy receive path compares against.
__attribute__((weak)) const u8 il_bcast_addr[6] =
    { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

// drivers/net/wireless/ti/wlcore/main.c: DEBUG_NONE = 0.
__attribute__((weak)) u32 wl12xx_debug_level = 0;

// gpu/drm core DATA The drm families link the drm core, but a driver tested on its own (or a family
// that does not carry i915's CORELIB list) only has these as abort stubs. They are real objects of the
// upstream type, weak wherever an upstream core may also define them. drivers/dma-buf/dma-resv.c: the
// w/w mutex class every reservation object takes (DEFINE_WD_CLASS:
__attribute__((weak)) DEFINE_WD_CLASS(reservation_ww_class);

// drivers/gpu/drm/drm_print.c: the debug category mask. 0 = no debug output,
// the state before the drm.debug module parameter is set.
__attribute__((weak)) unsigned long __drm_debug;

// drivers/gpu/drm/drm_managed.c: the devres release for drmm_mutex_init().
__attribute__((weak)) void __drmm_mutex_release(struct drm_device *dev, void *res)
{
    struct mutex *lock = res;
    (void)dev;
    mutex_destroy(lock);
}

// drivers/gpu/drm/drm_print.c: the printer callbacks drm_info_printer()/
// drm_err_printer() put in a struct drm_printer. Same bodies as upstream
// (its static __drm_dev_vprintk is a dev_printk with "[DRM_NAME] ").
__attribute__((weak)) void __drm_printfn_info(struct drm_printer *p, struct va_format *vaf)
{
    dev_info(p->arg, "[" DRM_NAME "] %pV", vaf);
}

__attribute__((weak)) void __drm_printfn_dbg(struct drm_printer *p, struct va_format *vaf)
{
    const struct drm_device *drm = p->arg;
    const struct device *dev = drm ? drm->dev : NULL;

    if (!__drm_debug_enabled(p->category))
        return;
    dev_printk(KERN_DEBUG, dev, "[" DRM_NAME "] %pV", vaf);
}

__attribute__((weak)) void __drm_printfn_err(struct drm_printer *p, struct va_format *vaf)
{
    const struct drm_device *drm = p->arg;
    const struct device *dev = drm ? drm->dev : NULL;

    if (p->prefix)
        dev_err(dev, "[" DRM_NAME "] %s %pV", p->prefix, vaf);
    else
        dev_err(dev, "[" DRM_NAME "] %pV", vaf);
}

// drivers/dma-buf/dma-fence-chain.c and dma-fence-array.c: the ops tables a
// fence carries. Upstream's callbacks are static to those files, so the
// callbacks stay NULL (a container has no chain/array fence to signal); the
// value drivers actually read, use_64bit_seqno, is the real one.
__attribute__((weak)) const struct dma_fence_ops dma_fence_chain_ops = {
#ifndef KLD_LX618   // 6.18 keeps it as a fence flag bit
    .use_64bit_seqno = true,
#endif
};
__attribute__((weak)) const struct dma_fence_ops dma_fence_array_ops;

// drivers/base/component.c: the two common match callbacks (the component
// registry itself is the family's real core where it links one).
__attribute__((weak)) int component_compare_dev(struct device *dev, void *data)
{
    return dev == data;
}

__attribute__((weak)) int component_compare_dev_name(struct device *dev, void *data)
{
    return device_match_name(dev, data);
}

// kernel/irq/irqdomain.c: the one-cell domain ops. A container has no firmware
// node to translate, so .xlate stays NULL (the upstream .xlate is the DT
// one-cell parser; nothing here has an of_node).
__attribute__((weak)) const struct irq_domain_ops irq_domain_simple_ops;

// x86 platform DATA
// a container is not a guest of a hypervisor it could see (lx_drm_kapi.c has
// the same value for the drm families; weak so one of them wins).
__attribute__((weak)) enum x86_hypervisor_type x86_hyper_type = X86_HYPER_NATIVE;

// arch/x86/kernel/x86_init.c: the PC legacy layout (i8042 is expected to be
// present; nothing else is initialized before x86_init's own callbacks run).
__attribute__((weak)) struct x86_platform_ops x86_platform = {
    .legacy.i8042 = X86_LEGACY_I8042_EXPECTED_PRESENT,
};

// mm DATA
// mm/sparse.c: the section array is allocated by sparse_init(); NULL is the
// state before it (and a container never initializes sparsemem).
__attribute__((weak)) struct mem_section **mem_section;

// mm/numa.c / mm/page_alloc.c: no node has a pglist_data here (one fake node).
__attribute__((weak)) struct pglist_data *node_data[MAX_NUMNODES];

// mm/vmstat.c: the per-node event counters; zero until the first event. The
// counter macros read them for /proc/vmstat and the reclaim paths only.
__attribute__((weak)) atomic_long_t vm_node_stat[NR_VM_NODE_STAT_ITEMS];

// mm/swapfile.c: no swap device is configured.
__attribute__((weak)) atomic_long_t nr_swap_pages = ATOMIC_LONG_INIT(0);

// kernel/sys.c: the uid/gid a 32-bit caller sees when it overflows 16 bits.
__attribute__((weak)) int overflowuid = DEFAULT_OVERFLOWUID;

// arch/x86/kernel/smpboot.c and arch/x86/mm/numa.c: one-cpu topology. The
// workqueue bottom layer defines both for the families that link it; this
// covers the rest (weak, so an upstream/strong definition wins).
__attribute__((weak)) DEFINE_PER_CPU_READ_MOSTLY(cpumask_var_t, cpu_sibling_map);
__attribute__((weak)) cpumask_var_t node_to_cpumask_map[MAX_NUMNODES];

// mm/page_alloc.c: setup_nr_node_ids() leaves the number of possible nodes,
// one here (the same fake node as node_data above). the workqueue bottom layer
// (lx_wqbase.c) has the strong copy for the families that link it.
__attribute__((weak)) unsigned int nr_node_ids = 1;

// mm/mempool.c: the kmalloc-backed pool callbacks. mempool_create_kmalloc_pool()
// (an inline) stores their addresses, and mempool_alloc/free compare a pool's
// ->alloc/->free against them, so they must be the real functions, not stubs.
// bodies as upstream: pool_data is the element size.
__attribute__((weak)) void *mempool_kmalloc(gfp_t gfp_mask, void *pool_data)
{
    size_t size = (size_t)pool_data;
    return kmalloc(size, gfp_mask);
}
__attribute__((weak)) void mempool_kfree(void *element, void *pool_data)
{
    kfree(element);
}

// the ACPI FADT global stays zero without ACPICA, as it does before a table is parsed. flag
// tests like amdgpu's low-power S0 then read not set. the kld-acpi container links the real one.
__attribute__((weak)) struct acpi_table_fadt acpi_gbl_FADT;

// ms_hyperv is zero on a machine that is not a Hyper-V guest, and also in a container. no
// init, root partition false, no hypercall input page.
__attribute__((weak)) struct ms_hyperv_info ms_hyperv;
#ifndef KLD_LX618
__attribute__((weak)) bool hv_root_partition;
#endif
__attribute__((weak)) void * __percpu *hyperv_pcpu_input_arg;

// intel_graphics_stolen_res is the empty resource early-quirks leaves when there is no Intel
// graphics. i915 and xe then run without stolen memory, never with a bogus range.
__attribute__((weak)) struct resource intel_graphics_stolen_res = DEFINE_RES_MEM(0, 0);

// end of file.

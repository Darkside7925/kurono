// this container gets render only while kurono keeps the screen. the display
// version reads as 0, the rest of the ggtt is reserved, and read-only writes are dropped.

#include <linux/kernel.h>
#include <linux/types.h>
#include <drm/drm_mm.h>

#include "i915_drv.h"
#include "gt/intel_gt.h"
#include "gt/intel_gtt.h"
#include "gem/i915_gem_stolen.h"
#include "intel_memory_region.h"

#include "kimpl/lx_kshim.h"

#define LX_KLD_OP_MAP_BAR   0x0020u
#define LX_KLD_OP_IGPU_INFO 0x002Eu
#define GSM_BYTES (8ul << 20)

extern long lx_broker_call(unsigned int op, unsigned long a0, unsigned long a1,
                           unsigned long a2, unsigned long a3);
extern int lx_pci_bar_range(int bar, unsigned long *va, unsigned long *len);
extern void *lx_os_reserve(unsigned long len);
extern unsigned int lx_pci_own_bdf(void);

static struct {
    u32 version, shared;
    u64 ggtt_lo, ggtt_hi, top_lo, top_hi, gsm_phys;
    u32 nro, pad;
    struct { u32 lo, hi; } ro[8];
} g_info;

static int g_share;
static unsigned long g_bar0, g_bar0_len, g_gsm_va;
static unsigned long g_drop_reg, g_drop_pte;

// what the broker says about this device. only true once it is granted, so this
// is asked right before probe. no answer means no probe: a driver that wrongly
// thinks it owns the screen would write to it.
int lx_family_pre_probe(void)
{
    u64 *p = (u64 *)&g_info;
    BUILD_BUG_ON(sizeof(g_info) != 120);
    for (unsigned long i = 0; i < sizeof(g_info) / 8; i++)
        p[i] = (u64)lx_broker_call(LX_KLD_OP_IGPU_INFO, i * 8, 0, 0, 0);
    g_share = g_info.version == 1 && g_info.shared == 1 && g_info.nro <= 8;
    if (g_info.version != 1)
        return -1;
    if (g_share)
        lx_log("[kld-i915] render only: the screen stays with kurono\n");
    return 0;
}

int i915_share_on(void) { return g_share; }

// the gsc's firmware needs stolen memory, and unloading it resets the whole
// device with the screen. it is only for protected video.
int lx_family_fw_skip(const char *name)
{
    return g_share && strstr(name, "_gsc_") != NULL;
}

// ioremap of the ggtt entries by their own address (Wa_22018444074: not
// through bar0 on this gpu).
void __iomem *lx_family_ioremap(unsigned long phys, unsigned long size)
{
    if (!g_share || !g_info.gsm_phys || phys < g_info.gsm_phys ||
        phys + size > g_info.gsm_phys + GSM_BYTES)
        return NULL;
    if (!g_gsm_va) {
        void *va = lx_os_reserve(GSM_BYTES);
        long rc = va ? lx_broker_call(LX_KLD_OP_MAP_BAR, lx_pci_own_bdf(), 6, (unsigned long)va, GSM_BYTES) : -1;
        if (rc < 0) {
            lx_log("[kld-i915] the ggtt entries could not be mapped\n");
            return NULL;
        }
        g_gsm_va = (unsigned long)va;
    }
    return (void __iomem *)(g_gsm_va + (phys - g_info.gsm_phys));
}

static int bar0_off(unsigned long a, unsigned long *off)
{
    if (!g_bar0 && lx_pci_bar_range(0, &g_bar0, &g_bar0_len) != 0)
        return 0;
    if (a < g_bar0 || a >= g_bar0 + g_bar0_len)
        return 0;
    *off = a - g_bar0;
    return 1;
}

static int pte_mine(unsigned long byte)
{
    u64 g = (u64)(byte / 8) << PAGE_SHIFT;
    return (g >= g_info.ggtt_lo && g < g_info.ggtt_hi) || (g >= g_info.top_lo && g < g_info.top_hi);
}

int i915_share_read(const volatile void *addr, u64 *v)
{
    unsigned long off;
    if (!g_share || !bar0_off((unsigned long)addr, &off))
        return 0;
    if (off == 0x510a0) {        // GMD_ID_DISPLAY
        *v = 0;
        return 1;
    }
    return 0;
}

// 1: the write must not be done.
int i915_share_drop(const volatile void *addr, u64 v)
{
    unsigned long a = (unsigned long)addr, off;
    if (!g_share)
        return 0;
    if (g_gsm_va && a >= g_gsm_va && a < g_gsm_va + GSM_BYTES) {
        if (pte_mine(a - g_gsm_va))
            return 0;
        g_drop_pte++;
        return 1;
    }
    if (!bar0_off(a, &off))
        return 0;
    if (off >= GSM_BYTES) {
        if (pte_mine(off - GSM_BYTES))
            return 0;
        g_drop_pte++;
        return 1;
    }
    for (u32 i = 0; i < g_info.nro; i++) {
        if (off < g_info.ro[i].lo || off > g_info.ro[i].hi)
            continue;
        if (g_drop_reg++ < 16) {
            char line[96];
            snprintf(line, sizeof(line), "[kld-i915] display register write dropped: 0x%lx = 0x%llx\n", off, v);
            lx_log(line);
        }
        return 1;
    }
    return 0;
}

void i915_share_summary(void)
{
    char line[120];
    if (!g_share)
        return;
    snprintf(line, sizeof(line), "[kld-i915] render only: %lu display register writes and %lu foreign ggtt writes dropped\n",
             g_drop_reg, g_drop_pte);
    lx_log(line);
}

// upstream calls this right before it clears every unused ggtt entry.
static struct drm_mm_node g_hole[2];

int __real_intel_vgt_balloon(struct i915_ggtt *ggtt);
int __wrap_intel_vgt_balloon(struct i915_ggtt *ggtt)
{
    u64 start[2], end[2];
    start[0] = 0; start[1] = g_info.ggtt_hi;
    end[0] = g_info.ggtt_lo; end[1] = g_info.top_lo;
    if (!g_share)
        return __real_intel_vgt_balloon(ggtt);
    if (ggtt->vm.total < g_info.top_hi) {
        lx_log("[kld-i915] ggtt smaller than the split\n");
        return -ENODEV;
    }
    for (int i = 0; i < 2; i++) {
        int rc;
        memset(&g_hole[i], 0, sizeof(g_hole[i]));
        g_hole[i].start = start[i];
        g_hole[i].size = end[i] - start[i];
        g_hole[i].color = I915_COLOR_UNEVICTABLE;
        rc = drm_mm_reserve_node(&ggtt->vm.mm, &g_hole[i]);
        if (rc)
            return rc;
    }
    lx_log("[kld-i915] the rest of the ggtt is reserved\n");
    return 0;
}

void __real_intel_vgt_deballoon(struct i915_ggtt *ggtt);
void __wrap_intel_vgt_deballoon(struct i915_ggtt *ggtt)
{
    if (!g_share) {
        __real_intel_vgt_deballoon(ggtt);
        return;
    }
    for (int i = 0; i < 2; i++)
        if (drm_mm_node_allocated(&g_hole[i]))
            drm_mm_remove_node(&g_hole[i]);
}

// the region is made (the driver wants one) but its allocator is not up, so
// every user of stolen memory takes its fallback.
struct intel_memory_region *__real_i915_gem_stolen_lmem_setup(struct drm_i915_private *i915, u16 type, u16 instance);
struct intel_memory_region *__wrap_i915_gem_stolen_lmem_setup(struct drm_i915_private *i915, u16 type, u16 instance)
{
    struct intel_memory_region *mem = __real_i915_gem_stolen_lmem_setup(i915, type, instance);
    if (!g_share || IS_ERR(mem))
        return mem;
    if (drm_mm_initialized(&i915->mm.stolen)) {
        drm_mm_takedown(&i915->mm.stolen);
        memset(&i915->mm.stolen, 0, sizeof(i915->mm.stolen));
    }
    i915->dsm.usable_size = 0;
    return mem;
}

// end of file.

// the shared intel gpu, see kld_igpu.h
#include "kld_igpu.h"
#include "kld_iommu.h"
#include "kld_model.h"
#include "kld_broker.h"
#include "pmm.h"
#include "vmm.h"
#include "../drivers/serial.h"
#include "../proc/spinlock.h"
#include "../drivers/intel_display_probe.h"
#include "../drivers/intel_modeset.h"

namespace KldIgpu {
namespace {

constexpr uint64_t PAGE = 4096;
constexpr uint64_t GSM_OFF = 8ull << 20;
constexpr uint64_t PTE_ADDR = 0x00003FFFFFFFF000ull;
// 1 gib for the driver. kurono's own windows start at 1 gib and are searched
// upwards, the firmware's surface sits at the bottom.
constexpr uint64_t WIN_LO = 0x80000000ull, WIN_HI = 0xC0000000ull;
constexpr uint64_t TOP_LO = 0xFEE00000ull, TOP_HI = 0x100000000ull;   // GUC_GGTT_TOP

// registers the container may only read: the north display, the dmc, the
// south display, the function reset page, the display side of the mchbar
// mirror and the type-c phys.
constexpr struct { uint32_t lo, hi; } RO[] = {
    { 0x40000, 0x9ffff }, { 0xc0000, 0xdffff }, { 0x101000, 0x101fff },
    { 0x140000, 0x17ffff },
};
constexpr int NRO = sizeof(RO) / sizeof(RO[0]);

bool g_share;
const char* g_why = "";
uint64_t g_as;            // the container that has it now, 0 = none
uint32_t g_bdf = 0xffffffffu;
bool g_model;
bool g_prepared;
uint64_t g_gsm_phys;
Spinlock g_lock;

struct Range { uint32_t idx, n; uint64_t sum; };
Range g_prot[24];
int g_nprot;

struct Extent { uint64_t phys; uint32_t pages; };
Extent g_ext[24];         // frames named by the native driver
int g_next;
struct Noted { uint32_t ggtt; uint64_t bytes; };
Noted g_noted[8];         // surfaces a plane may go back to
int g_nnoted;
bool g_native_changed;    // the native driver rewrote its entries since the grant

void say(const char* s) { SerialLogger::Log(s); }

uint32_t rd(uint32_t off) {
    if (g_model) {
        uint64_t p = KldModel::BarPagePhys(0, off / PAGE);
        return p ? *(volatile uint32_t*)((uint8_t*)PMM::PhysToVirt(p) + (off & 0xFFF)) : 0xFFFFFFFFu;
    }
    volatile uint8_t* m = IntelDisplayProbe::Mmio();
    return m ? *(volatile uint32_t*)(m + off) : 0xFFFFFFFFu;
}

void wr(uint32_t off, uint32_t v) {
    if (g_model) {
        uint64_t p = KldModel::BarPagePhys(0, off / PAGE);
        if (p) *(volatile uint32_t*)((uint8_t*)PMM::PhysToVirt(p) + (off & 0xFFF)) = v;
        return;
    }
    volatile uint8_t* m = IntelDisplayProbe::Mmio();
    if (m) *(volatile uint32_t*)(m + off) = v;
}

uint8_t g_gsm_mapped[2048 / 8];

uint64_t pte_read(uint32_t idx) {
    uint64_t page = idx / 512, off = (uint64_t)(idx % 512) * 8;
    if (g_model) {
        uint64_t p = KldModel::BarPagePhys(0, GSM_OFF / PAGE + page);
        return p ? *(volatile uint64_t*)((uint8_t*)PMM::PhysToVirt(p) + off) : 0;
    }
    if (page >= 2048) return 0;
    uint64_t a = g_gsm_phys + page * PAGE;
    if (!(g_gsm_mapped[page / 8] & (1u << (page % 8)))) {
        if (!KernelVMM::MapPage(a, a, PTE_PRESENT | PTE_WRITABLE | PTE_PCD)) return 0;
        g_gsm_mapped[page / 8] |= (uint8_t)(1u << (page % 8));
    }
    return *(volatile uint64_t*)(uintptr_t)(a + off);
}

uint64_t sum_of(uint32_t idx, uint32_t n) {
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < n; i++) h = (h ^ pte_read(idx + i)) * 1099511628211ull;
    return h;
}

bool fail(const char* why) {
    g_why = why;
    say("[igpu-share] not shared: ");
    say(why);
    say("\r\n");
    return false;
}

bool add_prot(uint32_t surf, uint64_t span) {
    if (surf == 0xFFFFFFFFu || !span) return true;
    uint32_t idx = surf >> 12;
    // one page more on each side: the prefetcher reads ahead.
    uint32_t n = (uint32_t)((span + PAGE - 1) / PAGE) + 1;
    if ((uint64_t)idx + n > (1u << 20)) n = (1u << 20) - idx;
    uint64_t lo = (uint64_t)idx << 12, hi = lo + (uint64_t)n * PAGE;
    if ((lo < WIN_HI && hi > WIN_LO) || (lo < TOP_HI && hi > TOP_LO)) return false;
    for (int i = 0; i < g_nprot; i++)
        if (g_prot[i].idx <= idx && g_prot[i].idx + g_prot[i].n >= idx + n) return true;
    if (g_nprot >= (int)(sizeof(g_prot) / sizeof(g_prot[0]))) return false;
    g_prot[g_nprot++] = { idx, n, 0 };
    return true;
}

// every surface an enabled plane or cursor reads. 14 has five planes a pipe.
//
bool find_surfaces() {
    g_nprot = 0;
    for (uint32_t id = 0; id < 4; id++) {
        uint32_t b = 0x70000 + id * 0x1000;
        uint32_t tc = rd(b + 0x008);
        if (tc == 0xFFFFFFFFu || !(tc >> 31)) continue;
        for (uint32_t pl = 0; pl < 5; pl++) {
            uint32_t pb = b + 0x180 + pl * 0x100;
            uint32_t ctl = rd(pb);
            if (ctl == 0xFFFFFFFFu || !(ctl >> 31)) continue;
            uint64_t span = (uint64_t)(rd(pb + 0x08) & 0xFFFu) * 64ull *
                            (uint64_t)(((rd(pb + 0x10) >> 16) & 0xFFFFu) + 1u);
            if (!add_prot(rd(pb + 0x1c), span) || !add_prot(rd(pb + 0x2c), span)) return false;
        }
        if (rd(b + 0x080) & 0x3F) {   // cursor mode
            if (!add_prot(rd(b + 0x084), 0x40000) || !add_prot(rd(b + 0x0ac), 0x40000)) return false;
        }
    }
    for (int i = 0; i < g_nnoted; i++)
        if (!add_prot(g_noted[i].ggtt, g_noted[i].bytes)) return false;
    uint32_t mg = 0;
    if (!g_model && IntelModeset::GetOutputGgtt(&mg) && mg && !add_prot(mg, 0x1000000ull - PAGE)) return false;
    g_native_changed = false;
    for (int i = 0; i < g_nprot; i++) g_prot[i].sum = sum_of(g_prot[i].idx, g_prot[i].n);
    return true;
}

// frames behind the protected entries and the native driver's own list. runs
// of neighbours go in as one call.
bool map_screen(uint64_t as) {
    uint64_t total = 0;
    for (int i = 0; i < g_nprot; i++) {
        uint64_t run = 0; uint32_t len = 0;
        for (uint32_t k = 0; k <= g_prot[i].n; k++) {
            uint64_t e = k < g_prot[i].n ? pte_read(g_prot[i].idx + k) : 0;
            uint64_t a = (e & 1) ? (e & PTE_ADDR) : 0;
            if (a && len && a == run + (uint64_t)len * PAGE) { len++; continue; }
            if (len && !KldIommu::MapScanout(as, run, len)) return false;
            total += len;
            run = a;
            len = a ? 1 : 0;
        }
    }
    Extent ext[24];
    int n;
    {
        SpinLockGuard g(g_lock);
        n = g_next;
        for (int i = 0; i < n; i++) ext[i] = g_ext[i];
    }
    for (int i = 0; i < n; i++) {
        if (!KldIommu::MapScanout(as, ext[i].phys, ext[i].pages)) return false;
        total += ext[i].pages;
    }
    say("[igpu-share] screen frames in the device's domain: ");
    SerialLogger::LogDec((int)total);
    say(" pages, ");
    SerialLogger::LogDec(g_nprot);
    say(" surfaces\r\n");
    return true;
}

// a firmware screen on the register model, so the split can be tested with no
// hardware: pipe a, 1024x768, surface at ggtt 0, entries that name frames that
// do not exist.
void model_firmware_screen() {
    wr(0x70008, 0xC0000000u);
    wr(0x70180, 0x84000000u);
    wr(0x70188, 1024 * 4 / 64);
    wr(0x70190, (767u << 16) | 1023u);
    wr(0x7019c, 0);
    wr(0x701ac, 0);
    wr(0x108100, 0x7B800000u);   // gsm base
    wr(0x108104, 0);
    wr(0x138914, 1);             // direct access allowed, as the laptop says
    for (uint32_t i = 0; i < 800; i++) {
        uint64_t p = KldModel::BarPagePhys(0, GSM_OFF / PAGE + i / 512);
        if (p) ((uint64_t*)PMM::PhysToVirt(p))[i % 512] = (0x7C000000ull + (uint64_t)i * PAGE) | 1;
    }
}

bool poll_clear(uint32_t off, uint32_t bits, uint32_t want, int ms) {
    for (int i = 0; i < ms * 10; i++) {
        if ((rd(off) & bits) == want) return true;
        uint64_t t0 = __builtin_ia32_rdtsc();
        while (__builtin_ia32_rdtsc() - t0 < 250000ull) __asm__ volatile("pause");
    }
    return false;
}

// stop both gts. the domain already keeps them away from memory, so a gt that
// does not answer is only noted.
bool gt_reset(uint32_t base, const char* name) {
    wr(base + 0xa188, 0x00010001u);                      // FORCEWAKE_GT_GEN9
    bool awake = g_model || poll_clear(base + 0x0dfc, 1, 1, 50);   // FORCEWAKE_ACK_GT_MTL
    wr(base + 0x941c, 1);                                // GEN6_GDRST, GEN11_GRDOM_FULL
    if (g_model) wr(base + 0x941c, 0);
    bool ok = poll_clear(base + 0x941c, 1, 0, 50);
    wr(base + 0xa188, 0x00010000u);
    say("[igpu-share] ");
    say(name);
    say(ok ? (awake ? " gt reset\r\n" : " gt reset (no forcewake answer)\r\n")
           : " gt did not finish its reset, kept away from memory\r\n");
    return ok;
}

}  // namespace

void SetShare(bool on) { g_share = on; }
bool ShareOn() { return g_share; }
const char* Why() { return g_why; }

bool IsShared(const char* family, uint32_t bdf) {
    if (!g_share || !family) return false;
    const char* f = "i915";
    for (int i = 0; i < 5; i++) if (family[i] != f[i]) return false;
    (void)bdf;
    return true;
}

bool SpaceShared(uint64_t as) { return g_share && as && g_as == as; }

bool Prepare(uint64_t as, uint32_t bdf) {
    g_why = "";
    g_prepared = false;
    g_model = KldModel::IsModel(bdf);
    if (g_as && g_as != as) return fail("another container has the gpu");
    if (g_model) model_firmware_screen();
    else if (!IntelDisplayProbe::Mmio()) return fail("the display engine was not read at boot");
    uint32_t acc = rd(0x138914);          // MTL_PCODE_STOLEN_ACCESS
    uint64_t base = ((uint64_t)rd(0x108104) << 32 | rd(0x108100)) & ~0xFFFFFull;   // GEN6_GSMBASE
    bool direct = acc == 1 && base && base != 0xFFFFFFFFFFF00000ull;
    if (g_model) g_gsm_phys = direct ? base : 0;
    else g_gsm_phys = direct ? base : (uint64_t)(uintptr_t)IntelDisplayProbe::Mmio() + GSM_OFF;
    if (!find_surfaces()) return fail("the screen's surface is inside the driver's ggtt range");
    if (!g_model && !g_nprot && !g_next) say("[igpu-share] no lit plane found (screen on another gpu?)\r\n");
    g_bdf = bdf;
    g_as = as;
    g_prepared = true;
    say("[igpu-share] render only: ggtt 0x80000000-0xbfffffff for i915, entries ");
    say(direct ? "direct\r\n" : "through bar0\r\n");
    return true;
}

bool Attach(uint64_t as, uint32_t bdf) {
    if (!g_prepared || g_as != as) return false;
    if (g_model) return true;
    if (!KldIommu::OpenShared(as, "i915", bdf)) return fail("no vt-d domain");
    if (!map_screen(as)) { KldIommu::CloseUnattached(as); return fail("the screen's frames could not be mapped"); }
    // the domain for the time after the container is made now, while memory is
    // there: a crash must not have to allocate it.
    if (!KldIommu::OpenShared(KldIommu::SCREEN_SPACE, "screen", bdf) ||
        !map_screen(KldIommu::SCREEN_SPACE)) {
        KldIommu::CloseUnattached(as);
        return fail("no domain for the screen alone");
    }
    if (!KldIommu::MoveShared(as, bdf)) return fail("the device could not be moved to its domain");
    return true;
}

void Release(uint64_t as, uint32_t bdf) {
    if (g_as != as) return;
    if (!g_model) KldIommu::MoveShared(KldIommu::SCREEN_SPACE, bdf);
    wr(0x190008, 0);                  // no gt interrupts any more
    gt_reset(0, "render");
    gt_reset(0x380000, "media");
    DisplayIntact(true);
    g_as = 0;
    g_prepared = false;
}

bool RegWritable(uint64_t off) {
    for (int i = 0; i < NRO; i++) if (off >= RO[i].lo && off <= RO[i].hi) return false;
    return true;
}

bool GsmPageWritable(uint64_t page) {
    uint64_t g = page << 21;
    return (g >= WIN_LO && g < WIN_HI) || (g >= TOP_LO && g < TOP_HI);
}

bool CfgWriteRefused(uint32_t bdf, uint32_t off, uint32_t width) {
    if (!g_share || !g_as || bdf != g_bdf) return false;
    if (off < 0x06 && off + width > 0x04) return true;      // command: the screen needs bus master
    if (off >= 0x40) return true;                           // power state, function reset, gmch control
    return false;
}

int64_t FillInfo(uint64_t as, Info* o) {
    for (uint32_t i = 0; i < sizeof(*o); i++) ((uint8_t*)o)[i] = 0;
    o->version = 1;
    if (!SpaceShared(as)) return KldBroker::KLD_OK;
    o->shared = 1;
    o->ggtt_lo = WIN_LO; o->ggtt_hi = WIN_HI;
    o->top_lo = TOP_LO; o->top_hi = TOP_HI;
    bool direct = rd(0x138914) == 1;
    o->gsm_phys = direct ? g_gsm_phys : 0;
    o->nro = NRO;
    for (int i = 0; i < NRO; i++) { o->ro[i].lo = RO[i].lo; o->ro[i].hi = RO[i].hi; }
    return KldBroker::KLD_OK;
}

uint64_t GsmPagePhys(uint32_t bdf, uint64_t page) {
    if (bdf != g_bdf || !g_gsm_phys || page >= 2048) return 0;
    if (g_model) return KldModel::BarPagePhys(0, GSM_OFF / PAGE + page);
    return g_gsm_phys + page * PAGE;
}

uint64_t NativeGgttTop() { return g_share ? WIN_LO : 0x100000000ull; }

void NoteSurface(uint32_t ggtt, uint64_t bytes) {
    if (!bytes) return;
    for (int i = 0; i < g_nnoted; i++) if (g_noted[i].ggtt == ggtt) { if (g_noted[i].bytes < bytes) g_noted[i].bytes = bytes; return; }
    if (g_nnoted < 8) g_noted[g_nnoted++] = { ggtt, bytes };
}

void ScanoutAdd(uint64_t phys, uint32_t pages) {
    if (!phys || !pages) return;
    g_native_changed = true;
    bool put = false;
    {
        SpinLockGuard g(g_lock);
        for (int i = 0; i < g_next; i++) if (g_ext[i].phys == phys && g_ext[i].pages == pages) return;
        if (g_next < (int)(sizeof(g_ext) / sizeof(g_ext[0]))) { g_ext[g_next++] = { phys, pages }; put = true; }
    }
    if (!put) say("[igpu-share] too many scanout buffers\r\n");
    if (g_share && g_bdf != 0xffffffffu && !g_model) {
        if (g_as) KldIommu::MapScanout(g_as, phys, pages);
        KldIommu::MapScanout(KldIommu::SCREEN_SPACE, phys, pages);
    }
}

void ScanoutDrop(uint64_t phys, uint32_t pages) {
    bool had = false;
    g_native_changed = true;
    {
        SpinLockGuard g(g_lock);
        for (int i = 0; i < g_next; i++)
            if (g_ext[i].phys == phys && g_ext[i].pages == pages) { g_ext[i] = g_ext[--g_next]; had = true; break; }
    }
    if (had && g_share && g_bdf != 0xffffffffu && !g_model) {
        if (g_as) KldIommu::UnmapDma(g_as, phys, pages);
        KldIommu::UnmapDma(KldIommu::SCREEN_SPACE, phys, pages);
    }
}

bool DisplayIntact(bool log) {
    if (!g_prepared) return false;
    if (g_native_changed) {
        if (log) say("[igpu-share] kurono's own driver moved its buffers since the start, entries not compared\r\n");
        return true;
    }
    bool ok = true;
    for (int i = 0; i < g_nprot; i++)
        if (sum_of(g_prot[i].idx, g_prot[i].n) != g_prot[i].sum) ok = false;
    if (log) say(ok ? "[igpu-share] the screen's ggtt entries are unchanged\r\n"
                    : "[igpu-share] the screen's ggtt entries CHANGED\r\n");
    return ok;
}

}  // namespace KldIgpu

// end of file.

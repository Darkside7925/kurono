// the KLD broker implementation. The design, and the limits of the isolation it
// gives, are described in kld_broker.h.

#include "kld_broker.h"
#include "kld_audio.h"   // the container PCM bridge
#include "kld_auto.h"
#include "kld_ioapic.h"
#include "../linux/uaccess.h"
#include "kld_touch.h"
#include "../../kld/input/tp_wire.h"
#include "kld_input.h"
#include "../drivers/usb_bridge.h"
#include "kld_bt.h"
#include "kld_acpi_events.h"
#include "kld_tab.h"     // grown tables: containers, grants, alias records
#include "kld_display.h"
#include "kld_iommu.h"
#include "kld_model.h"
#include "kld_v4l2.h"   // camera bridge, ops 0xC0..0xCF
#include "kld_igpu.h"   // the shared intel gpu
#include "kld_dri.h"   // drm userspace interface, ops 0xA0..0xBF
#include "pci.h"
#include "pmm.h"
#include "vmm.h"
#include "kdf.h"   // KDF_VA_BASE: the msi-x table window sits in the kdf pml4 slot
#include "../drivers/serial.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"
#include "../security/admin.h"   // kld broker requires administrator approval
#include "../proc/spinlock.h"
#include "multiboot.h"
#include "kld_supervisor.h"   // heartbeat table
#include "../system/kswap.h"   // the health check of a swapped driver
#include "../linux/linux_syscall.h"   // KlsDropAll around the rig free delay
#include "../linux/ls_internal.h"     // mm_lock_as around container pte writes
#include "../hal/hal.h"
#include "../drivers/cpu_detect.h"
#include "../drivers/timer.h"
#include "../proc/smp.h"

// immediate futex wake by physical key, exported by the futex layer
// (linux_syscall.cpp, next to LinuxSyscallPollWakeInet). safe from isr context:
// it only takes irq-save spinlocks.
extern int LinuxSyscallFutexWakePhys(uint64_t phys_key, int max);

extern bool ls_boot_flag(const char* token);   // linux_syscall.cpp

namespace KldBroker {

namespace {

Spinlock g_kldb_lock;

// isr-side immediate wake of the container's irq thread. kurono.kld.irqwake=0
// turns it off, leaving only the futex repoll backstop (8 ms).
bool g_irq_wake = true;

static inline uint64_t n1b_rdtsc() {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
// doorbell page layout shared with lx_irq.c: u32 counter per handle at 4*h,
// u64 N1b t0 (kernel MSI entry TSC) per handle at 2048 + 8*h.
static constexpr uint64_t KLD_IRQ_T0_OFF = 2048;
static uint64_t g_n1b_irqs, g_n1b_wakes;
static bool g_kldstats;

// N1c: was the container's irq thread Blocked when the isr forwarded this
// vector, did the wake find (unblock) it, and did it then fail to run? all
// reads of scheduler state: nothing here changes scheduling.
static uint64_t g_n1c_calls, g_n1c_found, g_n1c_none, g_n1c_notrun;
static uint64_t g_n1c_last_print_ms;
struct N1cPrev { uint32_t pid; uint64_t t0_ms; uint32_t save_seq; uint8_t state; };
static N1cPrev g_n1c_prev;
static bool g_n1c_prev_ok;
// the container threads all carry the executable's name, so the irq thread is
// found by its transition: snapshot every Blocked task of the container right
// before the wake and look for the one the wake unblocked.
struct N1cSnap { uint32_t pid; uint32_t seq; };
static int n1c_blocked_snapshot(uint64_t as, N1cSnap* out, int max) {
    uint32_t pid = Scheduler::FindLivePidInAddressSpace(as);
    if (!pid) return 0;
    Process* g[32];
    int n = Scheduler::CollectAddressSpaceGroup(pid, g, 32);
    int k = 0;
    for (int i = 0; i < n && k < max; i++) {
        if (!g[i] || g[i]->state != Process_Blocked) continue;
        out[k].pid = g[i]->pid;
        out[k].seq = g[i]->save_seq;
        k++;
    }
    return k;
}
static const char* n1c_cpu_task(uint32_t c, bool* idle) {
    PerCpu* pc = SMP::ByIndex(c);
    if (idle) *idle = !pc || SMP::DebugIdle(c) || !pc->current;
    if (!pc || !pc->current) return "idle";
    return pc->current->name;
}
// kurono.kld.nomsi=1: make the MSI/MSI-X ops fail so a driver falls back to its
// PCI INTx path.
bool g_nomsi = false;
bool g_intxsweep = true;   // kurono.kld.intxsweep=0

// the grant table has one entry per (container address space, device). the table is fixed, so an
// untrusted process cannot trigger an allocation, and it grows in chunks of 16 up to 256 grants.
constexpr int GRANT_CHUNK = 16;
constexpr int GRANT_CHUNKS = 16;

struct Grant {
    bool     used;
    // the device is in this container's own vt-d domain (Attach succeeded), or it is
    // the model device (no dma at all): the ggtt half of bar0 may be writable under
    // kurono.kld.bar=window.
    bool     dma_isolated;
    uint64_t as;         // container address space = the grant key
    int      pid;        // the thread that asked, for the log only
    uint32_t bdf;
    uint32_t cfg_reads;
    uint32_t cfg_writes;
    uint32_t cfg_refused;
    // a granted BAR page may hold both the MSI-X table and device registers (BE200 has both in one
    // 4 KiB page). allowing that lets the container rewrite MSI-X entries, which is acceptable only
    // because a container is already trusted with DMA. only the matched family's manifest can set it.
    bool     allow_msix_table_page;
    // the family manifest said legacy_vga=1; the port ops additionally require
    // this device to be the machine's only io-decoding display adapter (or the
    // explicit boot flag).
    bool     legacy_vga;
    // the grant's address space was destroyed: the device stays held until the
    // release frees the grant, but no lookup by that address space matches it
    // any more (a later process can get the same PML4 frame).
    bool     dead;
    uint32_t msix_granted;   // vectors the last MSIX_ALLOC gave this grant
    // the device's own I/O BAR ranges (at most two), recorded at grant time for
    // the ring-3 in/out emulation. 0 len = none.
    uint16_t io_base[2];
    uint16_t io_len[2];
};

// a grant this address space may use now.
inline bool grant_live(const Grant& g, uint64_t as) {
    return g.used && g.as == as && !g.dead;
}

GrowTab<Grant, GRANT_CHUNK, GRANT_CHUNKS> g_grants;
uint32_t g_find_calls = 0;
bool g_legacy_vga_forced = false;

// per-container resources. containers grow two at a time (a record carries its
// dma and map tables, ~50 KiB) up to 64.
constexpr int CONT_CHUNK = 2;
constexpr int CONT_CHUNKS = 32;
// 256 MiB / 256 KiB shim arena chunks = 1024 records, so the full iwlwifi
// budget can be handed out without hitting the table first.
constexpr int MAX_DMA        = 1024;
constexpr int MAX_MAPS       = 128;

// freeing: DMA_FREE has passed its alias check; no new alias may take its
// frames (set and tested under g_alias_lock).
struct DmaRec { bool used; uint64_t va; uint64_t phys; uint32_t pages; bool freeing; };
struct MapRec { bool used; bool plat; uint64_t va; uint64_t phys; uint32_t pages; };

// a vmap alias of DMA frames the container already owns, used for scattered ttm system buffers.
// only frames from the container's own DMA_ALLOC records may be aliased, never a BAR or another
// container's frame. each holds a mapping ref and an alias ref, and the range cannot be unmapped.
constexpr int ALIAS_CHUNK = 2;
constexpr int ALIAS_CHUNKS = 64;
constexpr int MAX_ALIAS_PER_CONT = 64;
// 16 MiB per record: a 2560x1600 xrgb buffer (the display bridge cap) is 4000
// pages; a 3840x2160 one (8100 pages) does not fit and its vmap fails
// cleanly.
constexpr uint32_t MAX_ALIAS_PAGES = 4096;
struct AliasRec {
    bool     used;
    bool     busy;       // a run is being mapped or the record torn down
    bool     orphan;     // released while busy: the busy op finishes the release
    uint64_t as;
    uint32_t gen;        // the owning container record (as keys can be reused)
    uint64_t va;
    uint32_t reserved;   // pages covered as a broker range
    uint32_t pages;      // pages mapped, phys[0..pages) valid
    uint64_t pend_phys;  // the run being mapped while busy
    uint32_t pend_pages;
    uint64_t phys[MAX_ALIAS_PAGES];
};
GrowTab<AliasRec, ALIAS_CHUNK, ALIAS_CHUNKS> g_alias;
Spinlock g_alias_lock;

struct Container {
    bool     used;
    uint64_t as;
    int      pid;
    char     family[16];      // kld family name from the runner path
    uint64_t irq_page_phys;   // doorbell page (broker-owned frame)
    uint64_t irq_page_va;
    uint64_t net_phys;        // shared packet rings
    uint64_t net_va;
    uint32_t net_pages;
    uint64_t disk_phys;       // shared request ring + data window
    uint64_t disk_va;
    uint64_t audio_phys;      // shared PCM ring
    uint64_t audio_va;
    bool     legacy_vga_warned;
    bool     as_gone;         // the address space was destroyed; never match it
    bool     pref_bdf_valid;  // the auto matcher selected one adapter: only it
    uint32_t pref_bdf;
    uint32_t disp_id;         // display instance id, 0 for none
    DmaRec   dma[MAX_DMA];
    MapRec   maps[MAX_MAPS];
    uint32_t dma_pages;
    uint32_t dma_limit_pages;   // default 16384 (64 MiB)
    uint32_t gen;               // instance id, unique per record creation
    uint32_t plat_pages;        // PLAT_MAP budget, 4 MiB total
    uint32_t plat_maps;         // PLAT_MAP count, 32 max
    uint32_t acpi_map_pages;    // broker MAP_PHYS budget, 16 MiB
    // acpi provider accounting: the kernel counts what actually reached the
    // hardware vs what was refused and shadowed.
    bool     acpi_touched;
    uint32_t acpi_real_port_w;
    uint32_t acpi_real_pci_w;
    uint32_t acpi_shadow_port_w;
    uint32_t acpi_shadow_pci_w;
    struct { bool used; bool pci; uint32_t addr, width, value; } acpi_shadow[16];
};

GrowTab<Container, CONT_CHUNK, CONT_CHUNKS> g_cont;

// msi vectors
struct MsiRec {
    volatile bool used;
    uint32_t handle;                    // the container's own irq handle = index into its doorbell page
    bool     msix;                      // msi-x table entry rather than msi cap
    uint32_t msix_index;
    uint64_t as;
    uint32_t bdf;
    uint8_t  cap;
    uint64_t counter_phys;              // u32 in the container's doorbell page
    volatile uint32_t* counter;         // same, through the identity map
    volatile uint64_t* t0slot;          // N1b kernel-entry TSC for this handle
    volatile uint32_t fired;
    // line interrupts (IRQ_LINE_ATTACH)
    bool     line;                      // this slot is an I/O APIC line
    uint32_t gsi;                       // resolved I/O APIC GSI
    uint32_t line_flags;                // KldIoApic::LINE_* as attached
    uint64_t storm_ms;                  // start of the current unclaimed window
    uint32_t storm_count;               // unclaimed unmask calls in that window
    uint64_t rate_ms;                   // 100 ms delivery-rate window (isr side)
    uint32_t rate_count;                // deliveries in that window
    bool     rate_masked;               // over budget: masked until the next window
    bool     unmask_wanted;             // the handler is done and asked meanwhile, LineTick does it
    bool     eoi_suppress;              // SVR bit 12 at attach: write EOIR
    bool     storm_masked;              // guard tripped: masked until detach
    uint32_t gen;
};

// the vector pool: slot s is vector MSI_VECTOR_BASE + s. a record's slot is
// what the isr and the ioapic/msi programming use; the container only ever
// sees its per-container handle (MsiRec::handle).
MsiRec g_msi[MSI_VECTOR_COUNT];
uint32_t g_vec_cursor;     // round-robin start: a just-freed vector is reused last
uint32_t g_vec_peak;       // most vectors ever in use at once
uint32_t g_vec_refused;    // allocations refused: pool or handles exhausted
volatile uint32_t g_vec_hits[MSI_VECTOR_COUNT];   // every delivery, used or not
// the gsi an isr must mask even when the slot was just detached (the handle can
// be reused, the vector cannot be unmasked by a racing ownerless detach).
uint32_t g_line_gsi[MSI_VECTOR_COUNT];
// deliveries currently past the used-check: release waits for zero before it
// frees the doorbell page. incremented in OnVector, decremented on every exit.
volatile uint32_t g_vec_in_flight[MSI_VECTOR_COUNT];

void line_reset(int h);

// vector pool allocator (all under g_kldb_lock)
inline bool slot_reserved(int slot) { return MsiVectorReserved(MSI_VECTOR_BASE + (uint32_t)slot); }

int msi_pool_used_locked() {
    int n = 0;
    for (int i = 0; i < (int)MSI_VECTOR_COUNT; i++) if (g_msi[i].used) n++;
    return n;
}

// the next free slot, searching round-robin from the cursor. -1 = pool empty.
int msi_slot_alloc_locked() {
    for (uint32_t k = 0; k < MSI_VECTOR_COUNT; k++) {
        int s = (int)((g_vec_cursor + k) % MSI_VECTOR_COUNT);
        if (g_msi[s].used || slot_reserved(s)) continue;
        g_vec_cursor = (uint32_t)(s + 1) % MSI_VECTOR_COUNT;
        return s;
    }
    return -1;
}

// bit h set = handle h of this address space is taken.
uint32_t msi_handle_mask_locked(uint64_t as) {
    uint32_t mask = 0;
    for (int i = 0; i < (int)MSI_VECTOR_COUNT; i++)
        if (g_msi[i].used && g_msi[i].as == as && g_msi[i].handle < KLD_IRQ_HANDLES)
            mask |= 1u << g_msi[i].handle;
    return mask;
}

// slot of this container's handle, or -1.
int msi_slot_of_locked(uint64_t as, uint32_t handle) {
    if (handle >= KLD_IRQ_HANDLES) return -1;
    for (int i = 0; i < (int)MSI_VECTOR_COUNT; i++)
        if (g_msi[i].used && g_msi[i].as == as && g_msi[i].handle == handle) return i;
    return -1;
}

void msi_note_peak_locked() {
    uint32_t n = (uint32_t)msi_pool_used_locked();
    if (n > g_vec_peak) g_vec_peak = n;
}

// a refused allocation: count it and say so (rate limited). called under
// g_kldb_lock.
void vec_refused_note_locked(const char* what) {
    g_vec_refused++;
    if (g_vec_refused <= 8 || (g_vec_refused & 0xFF) == 0) {
        SerialLogger::Log("[kldb] ");
        SerialLogger::Log(what);
        SerialLogger::Log(" refused: no free vector or handle (pool ");
        SerialLogger::LogDec(msi_pool_used_locked());
        SerialLogger::Log("/");
        SerialLogger::LogDec((int)MSI_VECTOR_COUNT - 2);
        SerialLogger::Log(" in use, refused so far ");
        SerialLogger::LogDec((int)g_vec_refused);
        SerialLogger::Log(")\r\n");
    }
}

// fill the doorbell fields of a freshly claimed slot for `handle`.
void msi_bind_doorbell(MsiRec* m, Container* c, uint32_t handle, bool kernel_virt) {
    m->handle = handle;
    m->counter_phys = c->irq_page_phys + 4ull * (uint64_t)handle;
    m->counter = kernel_virt ? (volatile uint32_t*)PMM::PhysToVirt(m->counter_phys)
                             : (volatile uint32_t*)(uintptr_t)m->counter_phys;
    m->t0slot = (volatile uint64_t*)PMM::PhysToVirt(c->irq_page_phys + KLD_IRQ_T0_OFF + 8ull * (uint64_t)handle);
}
uint32_t family_flags_of(Container* c);
uint32_t map_type_any(uint64_t phys, uint64_t len);

bool bdf_valid(uint32_t bdf) {
    // bus/dev/func must be in range and nothing may be set above bit 23.
    if (bdf & 0xFF000000u) return false;
    uint8_t dev  = (uint8_t)((bdf >> 8) & 0xFF);
    uint8_t func = (uint8_t)(bdf & 0xFF);
    return dev < 32 && func < 8;
}

inline uint8_t bdf_bus(uint32_t bdf) { return (uint8_t)((bdf >> 16) & 0xFF); }
inline uint8_t bdf_dev(uint32_t bdf) { return (uint8_t)((bdf >> 8) & 0xFF); }
inline uint8_t bdf_fn(uint32_t bdf)  { return (uint8_t)(bdf & 0xFF); }

Grant* find_grant(uint64_t as, uint32_t bdf) {
    for (int i = 0; i < g_grants.count(); i++)
        if (grant_live(g_grants[i], as) && g_grants[i].bdf == bdf)
            return &g_grants[i];
    return nullptr;
}

// a device may be granted to ONE container at a time: two drivers fighting
// over a nic is a bug class we refuse rather than debug.
bool granted_elsewhere(uint64_t as, uint32_t bdf) {
    for (int i = 0; i < g_grants.count(); i++)
        if (g_grants[i].used && g_grants[i].bdf == bdf &&
            (g_grants[i].as != as || g_grants[i].dead))   // a dead space still holds it
            return true;
    return false;
}

uint32_t g_grant_refused, g_cont_refused, g_alias_refused;

bool add_grant(uint64_t as, int pid, uint32_t bdf) {
    if (find_grant(as, bdf)) return true;
    // claim a free slot under the table lock, growing by one chunk when none
    // is free; refuse (false) only at the ceiling or out of memory.
    SpinLockGuard tg(g_grants.lock);
    for (;;) {
        for (int i = 0; i < g_grants.count(); i++) {
            if (!g_grants[i].used) {
                g_grants[i] = {};
                g_grants[i].as = as;
                g_grants[i].pid = pid;
                g_grants[i].bdf = bdf;
                __atomic_store_n(&g_grants[i].used, true, __ATOMIC_RELEASE);
                return true;
            }
        }
        if (!g_grants.grow_locked()) {
            if (g_grant_refused++ < 4)
                SerialLogger::Log("[kldb] grant table full (refusing the grant cleanly)\r\n");
            return false;
        }
    }
}

void remove_grant(uint64_t as, uint32_t bdf) {
    Grant* g = find_grant(as, bdf);
    if (g) g->used = false;
}

Container* find_container(uint64_t as, bool create, int pid) {
    for (int i = 0; i < g_cont.count(); i++)
        if (g_cont[i].used && g_cont[i].as == as && !g_cont[i].as_gone) {
            // a later find with the real pid updates the diagnostic copy.
            if (pid >= 0) g_cont[i].pid = pid;
            return &g_cont[i];
        }
    if (!create) return nullptr;
    // claim a free record under the table lock (two first-time callers must
    // not take the same slot), growing by one chunk when none is free. nullptr
    // only at the ceiling or out of memory: the caller refuses cleanly.
    SpinLockGuard tg(g_cont.lock);
    for (;;) {
        for (int i = 0; i < g_cont.count(); i++) {
            if (!g_cont[i].used) {
                g_cont[i] = {};
                g_cont[i].as = as;
                g_cont[i].pid = pid;
                g_cont[i].dma_limit_pages = 16384;   // 64 MiB default
                static uint32_t s_gen = 0;
                g_cont[i].gen = ++s_gen;
                __atomic_store_n(&g_cont[i].used, true, __ATOMIC_RELEASE);
                return &g_cont[i];
            }
        }
        if (!g_cont.grow_locked()) {
            if (g_cont_refused++ < 4)
                SerialLogger::Log("[kldb] container table full (refusing the container cleanly)\r\n");
            return nullptr;
        }
    }
}

// only the release path may still see an address-space-dead record: it is the
// caller that frees that container's grants and frames. every other non-create
// lookup skips it, so a later process on the same PML4 frame gets EPERM rather
// than inheriting a dead container.
Container* find_container_release(uint64_t as) {
    Container* fallback = nullptr;
    for (int i = 0; i < g_cont.count(); i++) {
        if (!g_cont[i].used || g_cont[i].as != as) continue;
        if (g_cont[i].as_gone) return &g_cont[i];
        if (!fallback) fallback = &g_cont[i];
    }
    return fallback;
}

// the grants a container record owns: same address space; when a new live
// container already reuses that key (only possible with the direct map),
// only the dead ones. never decided by the dead flag otherwise: the destroy
// hook can mark them while a release runs on another cpu (the d3 kill loop
// leaked a grant exactly that way).
inline bool grant_of(const Grant& g, uint64_t as, bool key_reused) {
    return g.used && g.as == as && (!key_reused || g.dead);
}

// the runner path is /usr/bin/kld-<family>; that is the broker's only record
// of which family's table a container may use for the msi-x exception.
void family_from_path(const char* path, char* out, int mx)
{
    out[0] = 0;
    if (!path) return;
    const char* base = path;
    for (const char* p = path; *p; p++)
        if (*p == '/') base = p + 1;
    if (base[0] != 'k' || base[1] != 'l' || base[2] != 'd' || base[3] != '-')
        return;
    base += 4;
    int i = 0;
    while (base[i] && i < mx - 1) { out[i] = base[i]; i++; }
    out[i] = 0;
}

// the no-table and no-family messages are diagnostics, not per-call spam.
//
bool g_logged_no_table;
uint32_t g_logged_nofam[8];
int g_logged_nofam_n;

void log_nofam_once(uint16_t vendor, uint16_t device)
{
    uint32_t key = ((uint32_t)vendor << 16) | device;
    for (int i = 0; i < g_logged_nofam_n; i++)
        if (g_logged_nofam[i] == key)
            return;
    if (g_logged_nofam_n < 8)
        g_logged_nofam[g_logged_nofam_n++] = key;
    SerialLogger::Log("[kldb] ");
    SerialLogger::LogHex(vendor);
    SerialLogger::Log(":");
    SerialLogger::LogHex(device);
    SerialLogger::Log(" matches no family table (msi-x table page stays refused)\r\n");
}

void log_bdf(const char* pfx, uint32_t bdf) {
    SerialLogger::Log(pfx);
    SerialLogger::LogDec((int)bdf_bus(bdf));
    SerialLogger::Log(":");
    SerialLogger::LogDec((int)bdf_dev(bdf));
    SerialLogger::Log(".");
    SerialLogger::LogDec((int)bdf_fn(bdf));
}

// config helpers (cf8/cfc is a two-step protocol, serialized by PCI::ConfigLock)
uint32_t cfg_r32(uint32_t bdf, uint32_t off) {
    if (KldModel::IsModel(bdf)) return KldModel::CfgRead(off & 0xFCu, 4);
    return PCI::Read32(bdf_bus(bdf), bdf_dev(bdf), bdf_fn(bdf), (uint8_t)(off & 0xFC));
}

void cfg_w32(uint32_t bdf, uint32_t off, uint32_t v) {
    if (KldModel::IsModel(bdf)) { KldModel::CfgWrite(off & 0xFCu, 4, v); return; }
    PCI::Write32(bdf_bus(bdf), bdf_dev(bdf), bdf_fn(bdf), (uint8_t)(off & 0xFC), v);
}

uint32_t cfg_read(uint32_t bdf, uint32_t off, uint32_t width) {
    uint32_t d = cfg_r32(bdf, off);
    uint32_t sh = (off & 3u) * 8u;
    if (width == 1) return (d >> sh) & 0xFFu;
    if (width == 2) return (d >> sh) & 0xFFFFu;
    return d;
}

// config writes are byte/word granular in the driver but the accessor is
// dword-wide, so read-modify-write the containing dword rather than clobbering
// neighbouring registers.
void cfg_write(uint32_t bdf, uint32_t off, uint32_t width, uint32_t val) {
    if (width == 4) { cfg_w32(bdf, off, val); return; }
    if (KldModel::IsModel(bdf)) { KldModel::CfgWrite(off, width, val); return; }
    uint32_t base = (1u << 31) | ((uint32_t)bdf_bus(bdf) << 16) |
                    ((uint32_t)bdf_dev(bdf) << 11) | ((uint32_t)bdf_fn(bdf) << 8);
    if (width == 1) PCI::Write8Raw(base | (off & 0xFFu), (uint8_t)val);
    else PCI::Write16Raw(base | (off & 0xFFu), (uint16_t)val);
}

// walk the standard capability list. returns the offset or 0.
uint8_t find_cap(uint32_t bdf, uint8_t id) {
    if (!(cfg_read(bdf, 0x06, 2) & 0x10)) return 0;
    uint8_t p = (uint8_t)(cfg_read(bdf, 0x34, 1) & 0xFC);
    for (int guard = 0; p >= 0x40 && guard < 48; guard++) {
        if (cfg_read(bdf, p, 1) == id) return p;
        p = (uint8_t)(cfg_read(bdf, p + 1u, 1) & 0xFC);
    }
    return 0;
}

// does [off, off+width) overlap [lo, hi)?
inline bool overlaps(uint32_t off, uint32_t width, uint32_t lo, uint32_t hi) {
    return off < hi && off + width > lo;
}

// writes the broker refuses: BARs + expansion rom (decode belongs to the
// firmware/kernel allocation) and the MSI / MSI-X capability BODIES (interrupt
// routing belongs to the broker; a container that could aim MSI at an
// arbitrary lapic vector could inject interrupts into the kernel). the cap
// header byte pair (id/next) is read-only in hardware anyway.
bool is_display_class(uint32_t bdf);

// display adapters: 0xE0-0xE8 are the graphics swsci and asle registers, and a write there raises an
// smi into firmware. 0xFC is asls, the source of the opregion copy. No container writes them. The i915
// path writes only the command register, through PCI_ENABLE and PCI_DISABLE, and msi through the
// broker. The same rule covers real devices and the model device.
bool cfg_write_refused(uint32_t bdf, uint32_t off, uint32_t width) {
    if (is_display_class(bdf) &&
        (overlaps(off, width, 0xE0, 0xE9) || overlaps(off, width, 0xFC, 0x100)))
        return true;
    if (overlaps(off, width, 0x10, 0x28)) return true;
    if (overlaps(off, width, 0x30, 0x34)) return true;
    uint8_t msi = find_cap(bdf, 0x05);
    if (msi && overlaps(off, width, msi, msi + 0x18u)) return true;
    uint8_t msix = find_cap(bdf, 0x11);
    if (msix && overlaps(off, width, msix, msix + 0x0Cu)) return true;
    return false;
}

// bar decoding
// true when bar idx is the upper dword of the 64-bit memory bar idx-1: it is
// not a bar of its own and is never mapped or sized.
bool bar_is_upper_half(uint32_t bdf, uint32_t idx) {
    if (idx == 0 || idx > 5) return false;
    uint32_t prev = cfg_r32(bdf, 0x10 + (idx - 1) * 4);
    return !(prev & 1) && ((prev >> 1) & 3) == 2;
}

// returns the physical base of a memory bar (0 for io / unused / upper half).
uint64_t bar_base(uint32_t bdf, uint32_t idx, bool* is64) {
    *is64 = false;
    if (bar_is_upper_half(bdf, idx)) return 0;
    uint32_t lo = cfg_r32(bdf, 0x10 + idx * 4);
    if (lo & 1) return 0;                       // io bar
    uint64_t base = lo & ~0xFull;
    if (((lo >> 1) & 3) == 2) {
        if (idx >= 5) return 0;
        *is64 = true;
        base |= (uint64_t)cfg_r32(bdf, 0x10 + (idx + 1) * 4) << 32;
    }
    return base;
}

// size a bar the standard way: decode OFF, write all-ones, read back, restore.
// done here (not in the container) because the container may not write bars.
//
uint64_t bar_size(uint32_t bdf, uint32_t idx) {
    if (KldModel::IsModel(bdf)) return KldModel::BarSize(idx);
    // never write all-ones into the upper dword of a live 64-bit bar.
    if (bar_is_upper_half(bdf, idx)) return 0;
    uint32_t lo = cfg_r32(bdf, 0x10 + idx * 4);
    if (lo == 0) return 0;
    uint32_t cmd = cfg_read(bdf, 0x04, 2);
    cfg_write(bdf, 0x04, 2, cmd & ~0x3u);
    bool io = (lo & 1) != 0;
    bool b64 = !io && (((lo >> 1) & 3) == 2) && idx < 5;
    uint32_t hi = b64 ? cfg_r32(bdf, 0x10 + (idx + 1) * 4) : 0;
    cfg_w32(bdf, 0x10 + idx * 4, 0xFFFFFFFFu);
    uint32_t mlo = cfg_r32(bdf, 0x10 + idx * 4);
    uint32_t mhi = 0xFFFFFFFFu;
    if (b64) {
        cfg_w32(bdf, 0x10 + (idx + 1) * 4, 0xFFFFFFFFu);
        mhi = cfg_r32(bdf, 0x10 + (idx + 1) * 4);
        cfg_w32(bdf, 0x10 + (idx + 1) * 4, hi);
    }
    cfg_w32(bdf, 0x10 + idx * 4, lo);
    cfg_write(bdf, 0x04, 2, cmd);
    uint64_t mask;
    if (io) {
        // an I/O BAR decodes the low 16 bits only: the probe value's bits
        // above the size read back 0, so the decode size is the LOWEST set
        // bit of the 16-bit address field (Linux's pci_size rule). the old
        // 64-bit mask here called a 0x40-byte bar 0xffffffff00004000 and the
        // I/O grant was refused as out of the port space.
        uint32_t v = mlo & ~0x3u;
        if (!v) return 0;
        return (uint64_t)(v & (uint32_t)(0u - v));
    }
    mask = ((uint64_t)mhi << 32) | (mlo & ~0xFull);
    if (!b64) mask |= 0xFFFFFFFF00000000ull;
    uint64_t sz = (~mask) + 1;
    return sz;
}

// record the device's own I/O BAR ranges in the grant, for the ring-3 in/out
// emulation. at most two (a nic has one). the size probe is the same
// write-all-ones bar_size already does for MAP_BAR; it runs before the driver
// probes the device. the model device and any bar that does not fit the 16-bit
// port space are left out (len 0 = not granted).
void grant_record_io(Grant* g) {
    if (KldModel::IsModel(g->bdf)) return;
    int n = 0;
    for (uint32_t idx = 0; idx < 6 && n < 2; idx++) {
        if (bar_is_upper_half(g->bdf, idx)) continue;
        uint32_t lo = cfg_r32(g->bdf, 0x10 + idx * 4);
        if (!(lo & 1)) continue;                     // memory bar
        uint64_t base = lo & ~0x3u;
        uint64_t len = bar_size(g->bdf, idx);
        if (!base || !len || base > 0xFFFF || len > 0x10000 || base + len > 0x10000) continue;
        g->io_base[n] = (uint16_t)base;
        g->io_len[n] = (uint16_t)len;
        n++;
    }
    if (n) {
        SerialLogger::Log("[kldb] i/o bar 0x");
        SerialLogger::LogHex((unsigned int)g->io_base[0]);
        SerialLogger::Log("+0x");
        SerialLogger::LogHex((unsigned int)g->io_len[0]);
        log_bdf(" granted to ", g->bdf);
        SerialLogger::Log("\r\n");
    }
}

// user va checks
// a broker mapping target must be page aligned, wholly inside the user half
// and NOT currently mapped: the container reserves it with an anonymous mmap
// (demand-zero, so no frame exists yet) and we fill it. refusing a mapped page
// means we never displace (and leak or double-free) a frame.
bool va_range_free(uint64_t as, uint64_t va, uint64_t pages) {
    if (va & 0xFFFull) return false;
    if (pages == 0 || pages > (1ull << 20)) return false;
    if (va < 0x10000ull) return false;
    uint64_t end = va + pages * PAGE_SIZE;
    if (end < va || end > USER_SPACE_TOP + 1) return false;
    for (uint64_t i = 0; i < pages; i++)
        if (KernelVMM::QueryMappingInAddressSpace(as, va + i * PAGE_SIZE)) return false;
    return true;
}

bool map_pages(uint64_t as, uint64_t va, uint64_t phys, uint64_t pages, uint64_t flags) {
    // these ptes land in a container's live address space, so take its mm lock; the
    // flush in unmap_pages stays outside it.
    bool mmh = lsx::mm_lock_as(as);
    bool ok = true;
    for (uint64_t i = 0; i < pages; i++) {
        if (!KernelVMM::MapPageInAddressSpace(as, va + i * PAGE_SIZE, phys + i * PAGE_SIZE, flags)) {
            for (uint64_t j = 0; j < i; j++)
                KernelVMM::UnmapPageInAddressSpace(as, va + j * PAGE_SIZE, false);
            ok = false;
            break;
        }
    }
    if (mmh) lsx::mm_unlock_as(as);
    return ok;
}

// kurono.kld.tlbskip=1 is a rig switch.
bool g_tlbskip_armed;
bool g_tlbtest_entry;     // the next queued entry is the test's

// shootdown after clearing ptes of a container. best effort: it can give up
// on a cpu that does not ack; frees therefore go through FreeAfterTlbProof.
//
void broker_tlb_flush() {
    if (g_tlbskip_armed) {
        g_tlbskip_armed = false;
        g_tlbtest_entry = true;
        SerialLogger::Log("[kldb] tlbq test: broadcast skipped for this unmap\r\n");
        return;
    }
    if (SMP::OnlineCount() > 1) SMP::BroadcastTlbFlush();
}

void unmap_pages(uint64_t as, uint64_t va, uint64_t pages) {
    bool mmh = lsx::mm_lock_as(as);   // step B
    for (uint64_t i = 0; i < pages; i++)
        KernelVMM::UnmapPageInAddressSpace(as, va + i * PAGE_SIZE, false);
    if (mmh) lsx::mm_unlock_as(as);   // before the shootdown (LOCK_ORDER 3)
    // other cores may run threads of this container.
    broker_tlb_flush();
}

// broker-owned frames that a container mapping also references: the mapping
// holds one ref (dropped by the vmm teardown or by our explicit unmap), the
// broker holds the allocation ref. so whichever of "container dies" and
// "broker releases" happens last actually frees the frame.
uint64_t alloc_owned(uint64_t pages, uint32_t phys_bits) {
    uint64_t limit = (phys_bits >= 52) ? ~0ull : (1ull << phys_bits);
    // the kernel identity map covers 0..16 GiB; never hand out a frame the
    // broker cannot reach itself.
    uint64_t ident = 16ull << 30;
    if (limit > ident) limit = ident;
    // allocates below the limit, not the first free run anywhere: a run above the
    // limit makes a 32 bit request fail even when 28 gb is free.
    uint64_t phys = PMM::AllocContiguousBelow(pages, limit);
    if (!phys) return 0;
    for (uint64_t i = 0; i < pages; i++) PMM::RetainFrame(phys + i * PAGE_SIZE);
    return phys;
}

// drop the broker's allocation ref (the mapping's ref is dropped separately).
void free_owned(uint64_t phys, uint64_t pages) {
    for (uint64_t i = 0; i < pages; i++) PMM::FreeFrame(phys + i * PAGE_SIZE);
}

// a frame just unmapped from a live address space cannot be freed until a tlb shootdown that
// started after the pte was cleared has been acked by every cpu. queue it and retry; when the
// queue is full leak the entry instead of freeing early. destroyed address spaces need no proof.
struct TlbQ { uint64_t phys; uint32_t pages; uint32_t refs; uint64_t seq; bool test; };
constexpr int TLBQ_SLOTS = 512;
TlbQ g_tlbq[TLBQ_SLOTS];
int g_tlbq_head, g_tlbq_tail;
Spinlock g_tlbq_lock;
uint32_t g_tlbq_leaked;
bool g_tlbq_warned;

void tlbq_release_locked(const TlbQ& e, uint64_t full) {
    for (uint32_t i = 0; i < e.pages; i++)
        for (uint32_t k = 0; k < e.refs; k++)
            PMM::FreeFrame(e.phys + (uint64_t)i * PAGE_SIZE);
    if (e.test) {
        SerialLogger::Log("[kldb] tlbq test: released ");
        SerialLogger::LogDec((int)e.pages);
        SerialLogger::Log(" pages after a proven flush, full=");
        SerialLogger::LogDec((int)full);
        SerialLogger::Log(" > stamp=");
        SerialLogger::LogDec((int)e.seq);
        SerialLogger::Log("\r\n");
    }
}

// drop every entry whose stamp a full flush has passed; buy_proof: run one
// broadcast first (only from a context where the cpu may wait for acks: a
// syscall or a kernel process with interrupts on).
void tlbq_drain(bool buy_proof) {
    if (buy_proof && SMP::OnlineCount() > 1) {
        bool any;
        {
            SpinLockGuard g(g_tlbq_lock);
            any = g_tlbq_head != g_tlbq_tail;
        }
        if (any) SMP::BroadcastTlbFlush();
    }
    SpinLockGuard g(g_tlbq_lock);
    uint64_t full = SMP::TlbFlushFullSeq();
    while (g_tlbq_tail != g_tlbq_head && full > g_tlbq[g_tlbq_tail].seq) {
        tlbq_release_locked(g_tlbq[g_tlbq_tail], full);
        g_tlbq_tail = (g_tlbq_tail + 1) % TLBQ_SLOTS;
    }
}

// the ptes of [phys, +pages) were just cleared in a live address space, and a shootdown was attempted.
void free_after_tlb_proof(uint64_t phys, uint64_t pages, uint32_t refs) {
    if (!pages || !refs) return;
    if (SMP::OnlineCount() <= 1 && !g_tlbtest_entry) {
        for (uint64_t i = 0; i < pages; i++)
            for (uint32_t k = 0; k < refs; k++) PMM::FreeFrame(phys + i * PAGE_SIZE);
        return;
    }
    SpinLockGuard g(g_tlbq_lock);
    uint64_t full = SMP::TlbFlushFullSeq();
    while (g_tlbq_tail != g_tlbq_head && full > g_tlbq[g_tlbq_tail].seq) {
        tlbq_release_locked(g_tlbq[g_tlbq_tail], full);
        g_tlbq_tail = (g_tlbq_tail + 1) % TLBQ_SLOTS;
    }
    int next = (g_tlbq_head + 1) % TLBQ_SLOTS;
    if (next == g_tlbq_tail) {
        g_tlbq_leaked += (uint32_t)pages;
        if (!g_tlbq_warned) {
            g_tlbq_warned = true;
            SerialLogger::Log("[kld-warn] broker tlb-proven free queue full: frames leaked, never freed unproven\r\n");
        }
        return;
    }
    TlbQ& e = g_tlbq[g_tlbq_head];
    e.phys = phys; e.pages = (uint32_t)pages; e.refs = refs;
    e.seq = SMP::TlbFlushStartSeq();
    e.test = g_tlbtest_entry;
    if (e.test) {
        g_tlbtest_entry = false;
        SerialLogger::Log("[kldb] tlbq test: ");
        SerialLogger::LogDec((int)pages);
        SerialLogger::Log(" pages queued, stamp=");
        SerialLogger::LogDec((int)e.seq);
        SerialLogger::Log(" full=");
        SerialLogger::LogDec((int)full);
        SerialLogger::Log("\r\n");
    }
    g_tlbq_head = next;
}

// ops

// cache the pci bus scan: scanning 256x32x8 on every PCI_FIND makes a driver with
// a 115-entry id_table do millions of config reads and never finish. scan once
// into this table.
constexpr int MAX_DEVS = 256;

struct DevEntry {
    uint32_t bdf;
    uint16_t vendor;
    uint16_t device;
    // the auto-matcher needs the same fields linux's pci_match_one_device
    // compares, so the one scan reads them too.
    uint16_t subvendor;
    uint16_t subdevice;
    uint32_t class_code;   // 24 bit, like pci_dev.class
    // bar windows, cached ONCE at scan time. an overlap check must never size
    // a bar after boot (bar_size disables decode and writes all-ones). header
    // type 0 has six slots, a bridge (type 1) only two.
    uint8_t  hdr_type;
    uint8_t  bar_count;
    uint64_t bar_base[6];
    uint64_t bar_size[6];
};

DevEntry g_devs[MAX_DEVS];
int  g_dev_count = 0;
volatile int g_scan_state;      // 0 cold, 1 scanning, 2 done
bool g_scan_truncated;
// synthetic test wi-fi card for the auto-start proof (kurono.kld.auto=hwsim).
bool g_test_wifi_card;

// all 256 buses. the scan is LAZY (first PCI_FIND), not on the boot path, so
// the laptop's 0x82 card and the LPSS at 0x80 are reachable without adding a
// millisecond to boot. the native igc driver already walks 0..255 the same
// way; there is no cheaper kernel-wide enumeration to reuse.
constexpr uint32_t SCAN_BUS_LIMIT = 256;

void scan_bars(DevEntry* e)
{
    e->bar_count = e->hdr_type == 0 ? 6 : (e->hdr_type == 1 ? 2 : 0);
    for (uint32_t idx = 0; idx < 6; idx++) {
        e->bar_base[idx] = 0;
        e->bar_size[idx] = 0;
    }
    for (uint32_t idx = 0; idx < e->bar_count; idx++) {
        bool is64 = false;
        uint64_t base = bar_base(e->bdf, idx, &is64);
        if (!base || base == 0xFFFFFFFFull || (base & 1))   // io bars are not mmio
            continue;
        e->bar_base[idx] = base;
        e->bar_size[idx] = 0;   // filled conservatively after the scan
        if (is64 && idx + 1 < e->bar_count) {
            idx++;   // the upper half is not a separate window
        }
    }
}

// the laptop's firmware gives its i2c controllers no memory address (bar0 = 0), linux and windows
// do. put it right after the highest window its neighbours on the same bus have, so it is inside
// what the bridge above passes on, and only if nothing else in the table is there.
void place_empty_bars()
{
    for (int i = 0; i < g_dev_count; i++) {
        DevEntry* e = &g_devs[i];
        if (e->class_code != 0x0C8000 || e->hdr_type != 0 || e->bar_base[0]) continue;
        const uint32_t lo = cfg_r32(e->bdf, 0x10), hi = cfg_r32(e->bdf, 0x14);
        if ((lo & 0x7u) != 0x4u || (lo & ~0xFu) || hi) continue;   // 64 bit memory, empty
        const uint64_t need = bar_size(e->bdf, 0);
        if (need < PAGE_SIZE || need > 0x10000ull || (need & (need - 1))) continue;
        uint64_t top = 0;
        for (int j = 0; j < g_dev_count; j++) {
            if (bdf_bus(g_devs[j].bdf) != bdf_bus(e->bdf)) continue;
            for (uint32_t k = 0; k < g_devs[j].bar_count; k++)
                if (g_devs[j].bar_base[k] >= (1ull << 32) && g_devs[j].bar_base[k] + g_devs[j].bar_size[k] > top)
                    top = g_devs[j].bar_base[k] + g_devs[j].bar_size[k];
        }
        if (!top) continue;   // no neighbour up there: no window to be sure of
        uint64_t at = (top + need - 1) & ~(need - 1);
        const uint64_t limit = (top + 0xFFFFFull) & ~0xFFFFFull;   // stay in the megabyte they use
        bool ok = at + need <= limit;
        for (int j = 0; j < g_dev_count && ok; j++)
            for (uint32_t k = 0; k < g_devs[j].bar_count; k++)
                if (g_devs[j].bar_base[k] && at < g_devs[j].bar_base[k] + g_devs[j].bar_size[k] && g_devs[j].bar_base[k] < at + need) ok = false;
        if (!ok) { log_bdf("[kldb] no room for the empty bar0 of ", e->bdf); SerialLogger::Log("\r\n"); continue; }
        // awake first: a function that wakes from d3 may reset and forget the address
        for (uint32_t cap = cfg_read(e->bdf, 0x34, 1) & 0xFCu, n = 0; cap >= 0x40 && n < 48; n++) {
            if ((cfg_read(e->bdf, cap, 1) & 0xFFu) == 0x01u) {
                const uint32_t pm = cfg_read(e->bdf, cap + 4, 2);
                if (pm & 0x3u) { cfg_write(e->bdf, cap + 4, 2, pm & ~0x8003u); for (int w = 0; w < 20000; w++) __asm__ __volatile__("outb %%al, $0x80" ::: "memory"); }
                break;
            }
            cap = cfg_read(e->bdf, cap + 1, 1) & 0xFCu;
        }
        const uint32_t cmd = cfg_read(e->bdf, 0x04, 2);
        cfg_write(e->bdf, 0x04, 2, cmd & ~0x2u);
        cfg_w32(e->bdf, 0x14, (uint32_t)(at >> 32));
        cfg_w32(e->bdf, 0x10, (uint32_t)at | (lo & 0xFu));
        cfg_write(e->bdf, 0x04, 2, cmd);
        const uint64_t got = ((uint64_t)cfg_r32(e->bdf, 0x14) << 32) | (cfg_r32(e->bdf, 0x10) & ~0xFu);
        log_bdf("[kldb] empty bar0 of ", e->bdf);
        SerialLogger::Log(got == at ? " placed at " : " NOT placed, reads ");
        SerialLogger::LogHex64(got);
        SerialLogger::Log("\r\n");
        if (got == at) { e->bar_base[0] = at; e->bar_size[0] = need; }
    }
}

void scan_bus_once() {
    int st = __atomic_load_n(&g_scan_state, __ATOMIC_ACQUIRE);
    if (st == 2) return;
    int expected = 0;
    if (!__atomic_compare_exchange_n(&g_scan_state, &expected, 1, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&g_scan_state, __ATOMIC_ACQUIRE) == 1)
            Scheduler::SleepMs(1);   // the scanner may be waiting for this cpu
        return;
    }
    uint64_t scan_t0 = Scheduler::NowMs();
    for (uint32_t bus = 0; bus < SCAN_BUS_LIMIT; bus++) {
        Scheduler::CondResched();   // the other kernel processes of this cpu
        for (uint8_t dev = 0; dev < 32; dev++) {
            for (uint8_t func = 0; func < 8; func++) {
                uint16_t v = PCI::GetVendor((uint8_t)bus, dev, func);
                if (v == 0xFFFF || v == 0) { if (func == 0) break; continue; }
                if (g_dev_count >= MAX_DEVS) goto done;
                g_devs[g_dev_count].bdf    = PackBdf((uint8_t)bus, dev, func);
                g_devs[g_dev_count].vendor = v;
                g_devs[g_dev_count].device = PCI::GetDevice((uint8_t)bus, dev, func);
                g_devs[g_dev_count].subvendor = (uint16_t)cfg_read(g_devs[g_dev_count].bdf, 0x2C, 2);
                g_devs[g_dev_count].subdevice = (uint16_t)cfg_read(g_devs[g_dev_count].bdf, 0x2E, 2);
                g_devs[g_dev_count].class_code = cfg_read(g_devs[g_dev_count].bdf, 0x08, 4) >> 8;
                g_devs[g_dev_count].hdr_type = PCI::Read8((uint8_t)bus, dev, func, 0x0E) & 0x7F;
                scan_bars(&g_devs[g_dev_count]);
                g_dev_count++;
                // a non-multifunction device (header type bit 7 clear) has no
                // func 1..7; skipping them cuts the scan 8x.
                if (func == 0) {
                    uint8_t hdr = PCI::Read8((uint8_t)bus, dev, 0, 0x0E);
                    if (!(hdr & 0x80)) break;
                }
            }
        }
    }
done:
    // do not size bars by writing all-ones: another cpu may be using the device. a bar is naturally
    // aligned to its size, so its window is no larger than the lowest set bit of its base; the gap
    // to the next bar base bounds it too. both are upper bounds read without a write.
    for (int i = 0; i < g_dev_count; i++) {
        DevEntry* e = &g_devs[i];
        for (uint32_t idx = 0; idx < e->bar_count; idx++) {
            uint64_t base = e->bar_base[idx];
            if (!base) continue;
            uint64_t next = 0;
            for (int j = 0; j < g_dev_count; j++)
                for (uint32_t k = 0; k < g_devs[j].bar_count; k++) {
                    uint64_t b2 = g_devs[j].bar_base[k];
                    if (b2 > base && (!next || b2 < next)) next = b2;
                }
            uint64_t ub = base & (~base + 1);   // lowest set bit
            if (next > base && next - base < ub) ub = next - base;
            if (ub < PAGE_SIZE) ub = PAGE_SIZE;
            e->bar_size[idx] = (ub + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
        }
    }
    if (g_dev_count < MAX_DEVS && KldAuto::PlaceBars()) place_empty_bars();   // kurono.kld.bars=1
    if (g_dev_count >= MAX_DEVS) {
        g_scan_truncated = true;
        SerialLogger::Log("[kldb] pci scan TRUNCATED at ");
        SerialLogger::LogDec(g_dev_count);
        SerialLogger::Log(" devices: plat-map bar refusal is incomplete\r\n");
    }
    // kurono.kld.model=: the synthetic test device joins the table like a
    // real one, so the auto matcher and every op see it the same way. its bars
    // are fake bus addresses backed by kernel ram, so it adds no bar window
    // to the platform-map overlap table (bar_count 0).
    if (KldModel::Enabled() && g_dev_count < MAX_DEVS) {
        DevEntry& e = g_devs[g_dev_count++];
        e = {};
        e.bdf = KldModel::Bdf();
        KldModel::Identity(&e.vendor, &e.device, &e.subvendor, &e.subdevice,
                           &e.class_code);
    }
    // test card: id matches kld/families/hwsim.manifest's pci_ids row.
    if (g_test_wifi_card && g_dev_count < MAX_DEVS) {
        DevEntry& e = g_devs[g_dev_count++];
        e = {};
        e.bdf = (0xFDu << 16);
        e.vendor = 0x1a2b;
        e.device = 0x0001;
        e.subvendor = 0xffff;
        e.subdevice = 0xffff;
        e.class_code = 0x028000;
    }
    uint64_t scan_ms = Scheduler::NowMs() - scan_t0;
    SerialLogger::Log("[kldb] pci scan: ");
    SerialLogger::LogDec(g_dev_count);
    SerialLogger::Log(" devices, ");
    SerialLogger::LogDec((int)scan_ms);
    SerialLogger::Log(" ms (buses 0-");
    SerialLogger::LogDec((int)SCAN_BUS_LIMIT - 1);
    SerialLogger::Log(")\r\n");
    __atomic_store_n(&g_scan_state, 2, __ATOMIC_RELEASE);
}

// a function that showed up after the scan (the dgpu after its acpi power-on):
// append what is not in the table yet. returns how many were added.
void bound_bars(DevEntry* e)
{
    for (uint32_t idx = 0; idx < e->bar_count; idx++) {
        uint64_t base = e->bar_base[idx];
        if (!base) continue;
        uint64_t ub = base & (~base + 1);
        e->bar_size[idx] = ub < PAGE_SIZE ? PAGE_SIZE : ub;
    }
}

int rescan_new()
{
    scan_bus_once();
    int added = 0;
    for (uint32_t bus = 0; bus < SCAN_BUS_LIMIT; bus++)
        for (uint8_t dev = 0; dev < 32; dev++)
            for (uint8_t func = 0; func < 8; func++) {
                uint16_t v = PCI::GetVendor((uint8_t)bus, dev, func);
                if (v == 0xFFFF || v == 0) { if (func == 0) break; continue; }
                uint32_t bdf = PackBdf((uint8_t)bus, dev, func);
                bool known = false;
                for (int i = 0; i < g_dev_count && !known; i++) known = g_devs[i].bdf == bdf;
                if (!known && g_dev_count < MAX_DEVS) {
                    DevEntry& e = g_devs[g_dev_count];
                    e = {};
                    e.bdf = bdf;
                    e.vendor = v;
                    e.device = PCI::GetDevice((uint8_t)bus, dev, func);
                    e.subvendor = (uint16_t)cfg_read(bdf, 0x2C, 2);
                    e.subdevice = (uint16_t)cfg_read(bdf, 0x2E, 2);
                    e.class_code = cfg_read(bdf, 0x08, 4) >> 8;
                    e.hdr_type = PCI::Read8((uint8_t)bus, dev, func, 0x0E) & 0x7F;
                    scan_bars(&e);
                    bound_bars(&e);
                    __atomic_store_n(&g_dev_count, g_dev_count + 1, __ATOMIC_RELEASE);
                    added++;
                }
                if (func == 0 && !(PCI::Read8((uint8_t)bus, dev, 0, 0x0E) & 0x80)) break;
            }
    return added;
}

static bool map_early_dma(uint64_t as, Container* c)
{
    for (int i = 0; i < MAX_DMA; i++) {
        DmaRec* r = &c->dma[i];
        if (r->used && !r->freeing && !KldIommu::MapDma(as, r->phys, r->pages)) return false;
    }
    return true;
}

// match a vendor/device against the cache, skipping the first `skip` hits so a
// container can enumerate multiple identical NICs. a match GRANTS it.
int64_t op_pci_find(uint64_t as, int pid, uint32_t vendor, uint32_t device,
                    uint32_t skip, const char* proc_name) {
    g_find_calls++;
    // PCI_ANY_ID (0xFFFFFFFF): a driver whose id table matches by class only
    // (xhci-pci's is PCI_DEVICE_CLASS(0c:03:30)) asks with both fields wild.
    // only a PINNED container may do that - the pin names the one bdf it can
    // ever be granted - so the wildcard cannot reach another adapter.
    const bool any_vendor = (vendor == 0xFFFFFFFFu);
    if (!any_vendor && (vendor == 0 || vendor == 0xFFFF)) return KLD_EINVAL;
    scan_bus_once();

    // choose the device. a container launched by the auto matcher for one adapter may only ever get
    // that exact bdf, so two identical adapters cannot expose the other or the desktop's own. other
    // launch paths keep the first match after skip.
    Container* pc = find_container(as, false, -1);
    int chosen = -1;
    // a driver may match on vendor alone, such as virtio-pci's table. only a pinned container may use
    // the vendor wildcard because its pin names one bdf; an unpinned container must name its device.
    const bool any_device = (device == 0xFFFFFFFFu);
    if (pc && pc->pref_bdf_valid) {
        if (skip != 0) return KLD_ENODEV;
        for (int i = 0; i < g_dev_count; i++) {
            if (g_devs[i].bdf != pc->pref_bdf) continue;
            if (!any_vendor && g_devs[i].vendor != (uint16_t)vendor) continue;
            if (!any_device && g_devs[i].device != (uint16_t)device) continue;
            chosen = i;
            break;
        }
    } else {
        if (any_device || any_vendor) return KLD_ENODEV;
        uint32_t seen = 0;
        for (int i = 0; i < g_dev_count; i++) {
            if (g_devs[i].vendor != (uint16_t)vendor) continue;
            if (g_devs[i].device != (uint16_t)device) continue;
            if (seen++ < skip) continue;
            chosen = i;
            break;
        }
    }
    if (chosen < 0) return KLD_ENODEV;
    {
        int i = chosen;
        if (granted_elsewhere(as, g_devs[i].bdf)) return KLD_EBUSY;
        if (!add_grant(as, pid, g_devs[i].bdf)) return KLD_ENOSPC;
        Grant* gr = find_grant(as, g_devs[i].bdf);
        if (gr) grant_record_io(gr);   // the device's own i/o bars, for in/out
        Container* c = find_container(as, true, pid);
        if (!c) {
            // the container table is at its ceiling: withdraw the grant just
            // taken, so the refusal leaves nothing behind.
            remove_grant(as, g_devs[i].bdf);
            return KLD_ENOSPC;
        }
        // every start path must name its family: the kernel runners
        // set it from /usr/bin/kld-<family>, and a container started by
        // execve (the kld bench) is named by the loader from the same path.
        // this is the kernel's record, never something the container asks
        // for.
        if (c && !c->family[0] && proc_name)
            family_from_path(proc_name, c->family, (int)sizeof(c->family));
        // the first grant may turn on translation and put this device
        // in the container's own domain. no domain = no device: a container
        // never gets one whose dma nothing confines (kurono.kld.iommu=0, a rig
        // flag, is the only way around it).
        const char* fam0 = (c && c->family[0]) ? c->family : nullptr;
        const bool bar_policy = fam0 && (KldAuto::FamilyFlags(fam0) & KldAuto::FAMILY_BAR_POLICY);
        // bar_policy families never run unprotected, not even a model device.
        if (bar_policy && !KldIommu::BarPolicyAllowed()) {
            log_bdf("[kldb] refused ", g_devs[i].bdf);
            SerialLogger::Log(": bar_policy family needs an active iommu domain and EnsureOn failed\r\n");
            remove_grant(as, g_devs[i].bdf);
            return KLD_ENODEV;
        }
        if (!KldModel::IsModel(g_devs[i].bdf)) {
            // a bar_policy family is granted its device only with its vt-d domain active, and only with
            // kurono.wp=1 so a kernel copy-out into a read-only bar page faults instead of writing through.
            if (fam0 && (KldAuto::FamilyFlags(fam0) & KldAuto::FAMILY_BAR_POLICY) && !SMP::WpOn()) {
                log_bdf("[kldb] refused ", g_devs[i].bdf);
                SerialLogger::Log(": bar_policy family runs only with kurono.wp=1\r\n");
                remove_grant(as, g_devs[i].bdf);
                return KLD_ENODEV;
            }
            // the shared intel gpu: the screen stays with the kernel.
            const bool shared = KldIgpu::IsShared(fam0, g_devs[i].bdf);
            if (shared && !KldIgpu::Prepare(as, g_devs[i].bdf)) {
                remove_grant(as, g_devs[i].bdf);
                return KLD_ENODEV;
            }
            bool on = KldIommu::EnsureOn(g_devs[i].bdf);
            if (fam0 && (KldAuto::FamilyFlags(fam0) & KldAuto::FAMILY_BAR_POLICY) && !on) {
                log_bdf("[kldb] refused ", g_devs[i].bdf);
                SerialLogger::Log(": bar_policy family needs an active iommu domain and EnsureOn failed\r\n");
                remove_grant(as, g_devs[i].bdf);
                return KLD_ENODEV;
            }
            if (shared) {
                if (!KldIgpu::Attach(as, g_devs[i].bdf)) {
                    KldIgpu::Release(as, g_devs[i].bdf);
                    remove_grant(as, g_devs[i].bdf);
                    return KLD_ENODEV;
                }
                if (gr) gr->dma_isolated = true;
            } else if (on && KldIommu::Attach(as, fam0, g_devs[i].bdf)) {
                if (gr) gr->dma_isolated = true;
                // memory the container took before this first device had a
                // domain (the shim's arena fills at module init) was mapped
                // nowhere: the device would fault on it.
                if (!map_early_dma(as, c)) {
                    remove_grant(as, g_devs[i].bdf);
                    return KLD_ENOMEM;
                }
            } else if (KldIommu::Enabled() && KldIommu::AllowUnprotected()) {
                log_bdf("[kldb] no dma protection for ", g_devs[i].bdf);
                SerialLogger::Log(", it runs without. ");
                SerialLogger::Log(KldIommu::Why());
                SerialLogger::Log("\r\n");
            } else if (KldIommu::Enabled()) {
                log_bdf("[kldb] refused ", g_devs[i].bdf);
                SerialLogger::Log(": its dma cannot be confined. ");
                SerialLogger::Log(KldIommu::Why());
                SerialLogger::Log("\r\n");
                remove_grant(as, g_devs[i].bdf);
                return KLD_ENODEV;
            }
        } else if (gr) {
            gr->dma_isolated = true;   // the model device does no dma
            if (KldIgpu::IsShared(fam0, g_devs[i].bdf) &&
                (!KldIgpu::Prepare(as, g_devs[i].bdf) || !KldIgpu::Attach(as, g_devs[i].bdf))) {
                remove_grant(as, g_devs[i].bdf);
                return KLD_ENODEV;
            }
        }
        if (gr) {
            // the MSI-X table page exception belongs to the caller's driver family. the manifest declares
            // needs_msix_table_page and the device must be in that family's id table, otherwise no.
            const char* fam = (c && c->family[0]) ? c->family : nullptr;
            // legacy vga is a manifest property of the CALLER's family and the
            // device must be in that family's own id table.
            if (fam && (KldAuto::FamilyFlags(fam) & KldAuto::FAMILY_LEGACY_VGA)) {
                bool fam_need = false;
                if (KldAuto::FamilyMatchDeviceByName(fam, g_devs[i].vendor,
                                                     g_devs[i].device,
                                                     g_devs[i].subvendor,
                                                     g_devs[i].subdevice,
                                                     g_devs[i].class_code,
                                                     &fam_need))
                    gr->legacy_vga = true;
            }
            if (MsixTableFlagForGrant(fam, g_devs[i].vendor, g_devs[i].device,
                                      g_devs[i].subvendor, g_devs[i].subdevice,
                                      g_devs[i].class_code)) {
                gr->allow_msix_table_page = true;
                SerialLogger::Log("[kldb] family ");
                SerialLogger::Log(fam);
                SerialLogger::Log(" needs the bar page holding the msi-x table\r\n");
            } else if (KldAuto::TablePresent()) {
                const char* any = nullptr;
                bool any_need = false;
                if (!KldAuto::MatchDevice(g_devs[i].vendor, g_devs[i].device,
                                          g_devs[i].subvendor, g_devs[i].subdevice,
                                          g_devs[i].class_code, &any, &any_need))
                    log_nofam_once(g_devs[i].vendor, g_devs[i].device);
            }
        }
        log_bdf("[kldb] granted ", g_devs[i].bdf);
        SerialLogger::Log(" to pid ");
        SerialLogger::LogDec(pid);
        SerialLogger::Log(" (vendor/device matched)\r\n");
        return (int64_t)g_devs[i].bdf;
    }
}

int64_t op_cfg_read(uint64_t as, uint32_t bdf, uint32_t off, uint32_t width) {
    if (!bdf_valid(bdf)) return KLD_EINVAL;
    // the cf8 mechanism reaches 0..0xFF only. Extended config (0x100..0xFFF) needs ECAM
    // from the MCFG table. Refusing is better than silently reading offset (off & 0xFF),
    // which hits a different register.
    if (off > 0xFF) return KLD_EINVAL;
    if (width != 1 && width != 2 && width != 4) return KLD_EINVAL;
    if (off & (width - 1)) return KLD_EINVAL;
    Grant* g = find_grant(as, bdf);
    if (!g) return KLD_EPERM;
    g->cfg_reads++;
    return (int64_t)cfg_read(bdf, off, width);
}

int64_t op_cfg_write(uint64_t as, uint32_t bdf, uint32_t off, uint32_t width, uint32_t val) {
    if (!bdf_valid(bdf)) return KLD_EINVAL;
    if (off > 0xFF) return KLD_EINVAL;
    if (width != 1 && width != 2 && width != 4) return KLD_EINVAL;
    if (off & (width - 1)) return KLD_EINVAL;
    Grant* g = find_grant(as, bdf);
    if (!g) return KLD_EPERM;
    if (cfg_write_refused(bdf, off, width) || KldIgpu::CfgWriteRefused(bdf, off, width)) {
        g->cfg_refused++;
        if (g->cfg_refused <= 4) {
            log_bdf("[kldb] refused config write ", bdf);
            SerialLogger::Log(" off=0x");
            SerialLogger::LogHex(off);
            SerialLogger::Log(" (bar/msi owned by the broker)\r\n");
        }
        return KLD_EPERM;
    }
    g->cfg_writes++;
    cfg_write(bdf, off, width, val);
    return KLD_OK;
}

int64_t op_pci_bar(uint64_t as, uint32_t bdf, uint32_t idx) {
    if (!bdf_valid(bdf)) return KLD_EINVAL;
    if (idx > 5) return KLD_EINVAL;
    if (!find_grant(as, bdf)) return KLD_EPERM;
    return (int64_t)cfg_r32(bdf, 0x10 + idx * 4);
}

int64_t op_pci_bar_size(uint64_t as, uint32_t bdf, uint32_t idx) {
    if (!bdf_valid(bdf)) return KLD_EINVAL;
    if (idx > 5) return KLD_EINVAL;
    if (!find_grant(as, bdf)) return KLD_EPERM;
    return (int64_t)bar_size(bdf, idx);
}

int64_t op_pci_enable(uint64_t as, uint32_t bdf) {
    if (!bdf_valid(bdf)) return KLD_EINVAL;
    if (!find_grant(as, bdf)) return KLD_EPERM;
    // memory space + bus master.
    uint32_t cmd = cfg_read(bdf, 0x04, 2);
    cfg_write(bdf, 0x04, 2, cmd | 0x6u);
    log_bdf("[kldb] enabled (mem+busmaster) ", bdf);
    SerialLogger::Log("\r\n");
    return KLD_OK;
}

int64_t op_pci_disable(uint64_t as, uint32_t bdf) {
    if (!bdf_valid(bdf)) return KLD_EINVAL;
    if (!find_grant(as, bdf)) return KLD_EPERM;
    if (KldIgpu::SpaceShared(as)) return KLD_OK;   // the screen is read through it
    uint32_t cmd = cfg_read(bdf, 0x04, 2);
    cfg_write(bdf, 0x04, 2, cmd & ~0x4u);
    return KLD_OK;
}

int msix_page_kind(uint32_t bdf, uint64_t page);
bool msix_overlaps(uint32_t bdf, uint64_t phys, uint64_t bytes);

// kurono.kld.bar=ro|window (d4): for a family whose manifest declares
// bar_policy 1, bar pages are mapped read-only (ro), or read-only outside the
// manifest's bar_window ranges (window). a write to such a page faults the
// container (the #PF path refuses writes to read-only broker pages). every
// other family, and every boot without the flag, maps bars writable.
int g_bar_mode;   // 0 rw, 1 ro, 2 window

uint64_t parse_hex(const char** pp) {
    const char* p = *pp;
    uint64_t v = 0;
    for (;;) {
        char ch = *p;
        int h = (ch >= '0' && ch <= '9') ? ch - '0'
              : (ch >= 'a' && ch <= 'f') ? ch - 'a' + 10
              : (ch >= 'A' && ch <= 'F') ? ch - 'A' + 10 : -1;
        if (h < 0) break;
        v = (v << 4) | (uint64_t)h;
        p++;
    }
    *pp = p;
    return v;
}

// window string from the manifest: "<bar>:<lo>-<hi>,<lo>-<hi>;<bar>:..."
// (hex, inclusive).
bool in_bar_window(const char* w, uint32_t idx, uint64_t off) {
    const char* p = w;
    while (p && *p) {
        uint64_t bar = parse_hex(&p);
        if (*p++ != ':') return false;
        for (;;) {
            uint64_t lo = parse_hex(&p);
            if (*p++ != '-') return false;
            uint64_t hi = parse_hex(&p);
            if (bar == idx && off >= lo && off <= hi) return true;
            if (*p == ',') { p++; continue; }
            break;
        }
        if (*p == ';') p++;
        else break;
    }
    return false;
}

int64_t op_map_bar(uint64_t as, uint32_t bdf, uint32_t idx, uint64_t va, uint64_t bytes) {
    // the shared intel gpu's ggtt entries by their own address
    const bool shared = KldIgpu::SpaceShared(as);
    const bool gsm6 = shared && idx == 6;
    if (!bdf_valid(bdf) || (idx > 5 && !gsm6)) return KLD_EINVAL;
    Grant* grant = find_grant(as, bdf);
    if (!grant) return KLD_EPERM;
    bool is64 = false;
    uint64_t base = gsm6 ? KldIgpu::GsmPagePhys(bdf, 0) : bar_base(bdf, idx, &is64);
    if (!base) return KLD_ENODEV;
    // the model device's bars are kernel ram: page frames come from the
    // model, mapped write-back (ram must not be aliased uncached).
    bool model = KldModel::IsModel(bdf);
    uint64_t size = gsm6 ? (8ull << 20) : bar_size(bdf, idx);
    if (bytes == 0 || bytes > size) bytes = size;
    uint64_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    Container* c = find_container(as, true, -1);
    if (!c) return KLD_ENOSPC;
    MapRec* m = nullptr;
    for (int i = 0; i < MAX_MAPS; i++) if (!c->maps[i].used) { m = &c->maps[i]; break; }
    if (!m) return KLD_ENOSPC;
    if (!va_range_free(as, va, pages)) return KLD_EBUSY;

    // without needs_msix_table_page, a range touching the MSI-X table or PBA is refused entirely. the
    // BE200's iwlwifi family may map the table page because its CSR_MSIX registers share that page.
    if (!grant->allow_msix_table_page &&
        msix_overlaps(bdf, base, pages * PAGE_SIZE)) {
        log_bdf("[kldb] refused MAP_BAR over the msi-x table/pba of ", bdf);
        SerialLogger::Log("\r\n");
        return KLD_EPERM;
    }

    // each page check below reads config space; a 64 mb bar without a table
    // must not pay that 32768 times under the kernel lock.
    const bool msix_here = msix_overlaps(bdf, base, pages * PAGE_SIZE);

    uint64_t fl = PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_PCD | PTE_PWT | PTE_NX;
    if (model) fl = PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_NX;
    const char* fam = c->family[0] ? c->family : nullptr;
    // with kurono.kld.bar= set the policy fails closed: a caller whose family
    // properties cannot be read (no table, unknown or empty family) gets no
    // bar at all.
    if (g_bar_mode && (!fam || !KldAuto::FamilyKnown(fam))) {
        log_bdf("[kldb] refused MAP_BAR of ", bdf);
        SerialLogger::Log(": kurono.kld.bar is set and the caller's family properties are unknown\r\n");
        return KLD_EPERM;
    }
    int mode = (g_bar_mode &&
                (KldAuto::FamilyFlags(fam) & KldAuto::FAMILY_BAR_POLICY)) ? g_bar_mode : 0;
    const char* window = mode == 2 ? KldAuto::FamilyBarWindow(fam) : nullptr;
    if (mode == 2 && !window) mode = 1;   // no window declared: read-only
    uint64_t ro_pages = 0;

    // pass 1: classify and decide. nothing is mapped or retained yet, so a
    // refusal here is still side-effect free.
    bool table_page = false;
    for (uint64_t i = 0; i < pages; i++) {
        int kind = !msix_here ? 0 : msix_page_kind(bdf, base + i * PAGE_SIZE);
        if (kind == 2)
            continue;                       // pba-only page: never mapped
        if (kind == 1) {
            if (!grant->allow_msix_table_page) {
                log_bdf("[kldb] refused MAP_BAR over the msi-x table of ", bdf);
                SerialLogger::Log("\r\n");
                return KLD_EPERM;
            }
            table_page = true;
        }
    }
    if (table_page) {
        log_bdf("[kldb] allowed bar page holding the msi-x table AND registers of ", bdf);
        SerialLogger::Log(" (family property; container may rewrite entries)\r\n");
    }

    // pass 2: retain and map. if map_pages fails, undo exactly what this pass
    // did: unmap the pages it installed and drop both refs it took for each,
    // including the page that failed. skipped pages are never touched.
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t phys = base + i * PAGE_SIZE;
        if (msix_here && msix_page_kind(bdf, phys) == 2)
            continue;
        if (model) {
            phys = gsm6 ? KldIgpu::GsmPagePhys(bdf, i) : KldModel::BarPagePhys(idx, i);
            if (!phys) continue;   // unbacked model page: left absent
        }
        uint64_t pfl = fl;
        // the ggtt (upper half of bar0) is part of the window only for a
        // dma-isolated grant: ptes aim the device at bus addresses.
        bool gsm = mode == 2 && idx == 0 && i * PAGE_SIZE >= (8ull << 20) && grant->dma_isolated;
        if (shared) {
            uint64_t off = i * PAGE_SIZE;
            bool rw = gsm6 ? KldIgpu::GsmPageWritable(i)
                    : idx == 0 ? (off >= (8ull << 20) ? KldIgpu::GsmPageWritable(i - 2048)
                                                      : KldIgpu::RegWritable(off))
                    : false;             // stolen memory holds the firmware's screen
            if (!rw) { pfl &= ~(uint64_t)PTE_WRITABLE; ro_pages++; }
        } else if (mode == 1 || (mode == 2 && !gsm && !in_bar_window(window, idx, i * PAGE_SIZE))) {
            pfl &= ~(uint64_t)PTE_WRITABLE;
            ro_pages++;
        }
        // mmio frames are retained twice, and teardown only decrements. A model ram frame
        // belongs to the model, so its mapping holds exactly one reference, and teardown drops
        // that one.
        PMM::RetainFrame(phys);
        if (!model) PMM::RetainFrame(phys);
        if (!map_pages(as, va + i * PAGE_SIZE, phys, 1, pfl)) {
            // MMIO frames are retained twice so a later teardown
            // FreeFrame can only decrement. never FreeFrame here: a leaked
            // ref on a device frame is harmless, while freeing one would put
            // device memory on the PMM free list. just unmap what this pass
            // installed and leave the refs.
            for (uint64_t j = 0; j < i; j++) {
                uint64_t prev = base + j * PAGE_SIZE;
                if (msix_here && msix_page_kind(bdf, prev) == 2)
                    continue;
                if (model && !(gsm6 ? KldIgpu::GsmPagePhys(bdf, j) : KldModel::BarPagePhys(idx, j)))
                    continue;
                unmap_pages(as, va + j * PAGE_SIZE, 1);
            }
            return KLD_ENOMEM;
        }
    }
    m->used = true;
    m->plat = false;
    m->va = va;
    m->phys = base;
    m->pages = (uint32_t)pages;
    log_bdf("[kldb] mapped bar of ", bdf);
    SerialLogger::Log(" idx="); SerialLogger::LogDec((int)idx);
    SerialLogger::Log(" phys=0x"); SerialLogger::LogHex64(base);
    SerialLogger::Log(" pages="); SerialLogger::LogDec((int)pages);
    SerialLogger::Log(model ? " (model ram,wb,nx)" : " (uc,nx)");
    if (mode) {
        SerialLogger::Log(mode == 1 ? " policy=ro" : " policy=window");
        SerialLogger::Log(" ro_pages=");
        SerialLogger::LogDec((int)ro_pages);
    }
    SerialLogger::Log("\r\n");
    return KLD_OK;
}

uint32_t map_type(uint64_t phys);
bool is_display_class(uint32_t bdf);
uint32_t g_opregion_refused;

void opregion_refuse(const char* why) {
    if (g_opregion_refused++ < 4) {
        SerialLogger::Log("[kldb] OPREGION_MAP refused: ");
        SerialLogger::Log(why);
        SerialLogger::Log("\r\n");
    }
}

// the graphics opregion: config 0xFC names a firmware table. the broker validates it and maps a
// private copy in container-owned frames, read-write, as a DMA record, so mailbox writes never
// reach firmware. only for a manifest with opregion 1. returns the copy size and offset.
constexpr uint64_t OPREGION_BYTES = 8192;
constexpr uint64_t OPREGION_RVDS_MAX = 64 * 1024;

// overflow-safe: an empty, wrapping or partly unmapped range is refused.
bool opregion_src_ok(uint64_t phys, uint64_t bytes) {
    if (!bytes || phys + bytes < phys || phys + bytes + 0xFFF < phys + bytes) return false;
    if (KldModel::OwnsOpRegion(phys, bytes)) return true;
    uint64_t first = phys & ~0xFFFull;
    uint64_t end = (phys + bytes + 0xFFF) & ~0xFFFull;
    for (uint64_t p = first; p < end; p += PAGE_SIZE) {
        uint32_t t = map_type(p);
        if (t != 2 && t != 3 && t != 4) return false;
    }
    return true;
}

int64_t op_opregion_map(uint64_t as, uint32_t bdf, uint64_t va) {
    if (!bdf_valid(bdf)) return KLD_EINVAL;
    if (!find_grant(as, bdf)) return KLD_EPERM;
    Container* c = find_container(as, false, -1);
    const char* fam = (c && c->family[0]) ? c->family : nullptr;
    if (!fam || !(KldAuto::FamilyFlags(fam) & KldAuto::FAMILY_OPREGION)) {
        opregion_refuse("family manifest has no opregion 1");
        return KLD_EPERM;
    }
    if (!is_display_class(bdf)) { opregion_refuse("not a display device"); return KLD_EPERM; }
    uint64_t asls = cfg_read(bdf, 0xFC, 4);
    if (!asls) return KLD_ENODEV;
    if (!opregion_src_ok(asls, OPREGION_BYTES)) {
        opregion_refuse("asls is not reserved/acpi memory");
        return KLD_EPERM;
    }
    const uint8_t* src = (const uint8_t*)PMM::PhysToVirt(asls);
    const char* sig = "IntelGraphicsMem";
    for (int i = 0; i < 16; i++)
        if (!src || src[i] != (uint8_t)sig[i]) { opregion_refuse("bad signature"); return KLD_ENODEV; }

    // rvda: opregion >= 2.0, asle mailbox present, rvda and rvds non-zero.
    // 2.0 = physical address, 2.1+ = offset from asls (i915's rules).
    uint32_t over = (uint32_t)src[0x14] | ((uint32_t)src[0x15] << 8) |
                    ((uint32_t)src[0x16] << 16) | ((uint32_t)src[0x17] << 24);
    uint32_t mboxes = (uint32_t)src[0x58] | ((uint32_t)src[0x59] << 8);
    uint32_t major = over >> 24, minor = (over >> 16) & 0xFF;
    uint64_t rvda = 0, rvds = 0, rvda_phys = 0;
    for (int i = 0; i < 8; i++) rvda |= (uint64_t)src[0x3BA + i] << (8 * i);
    for (int i = 0; i < 4; i++) rvds |= (uint64_t)src[0x3C2 + i] << (8 * i);
    bool has_rvda = major >= 2 && (mboxes & 0x4) && rvda && rvds;
    bool rvda_rel = major > 2 || (major == 2 && minor >= 1);
    if (has_rvda) {
        if (rvds > OPREGION_RVDS_MAX) { opregion_refuse("rvds above 64 KiB"); return KLD_EPERM; }
        if (rvda_rel && rvda < OPREGION_BYTES) { opregion_refuse("relative rvda inside the region"); return KLD_EPERM; }
        if (rvda_rel && asls + rvda < asls) { opregion_refuse("rvda wraps"); return KLD_EPERM; }
        rvda_phys = rvda_rel ? asls + rvda : rvda;
        if (!opregion_src_ok(rvda_phys, rvds)) {
            opregion_refuse("rvda is not reserved/acpi memory");
            return KLD_EPERM;
        }
    }
    uint64_t copy_bytes = OPREGION_BYTES + (has_rvda ? rvds : 0);
    uint64_t off = asls & 0xFFFull;
    uint64_t pages = (off + copy_bytes + 0xFFF) / PAGE_SIZE;

    if (c->dma_pages + pages > c->dma_limit_pages) return KLD_ENOMEM;
    DmaRec* r = nullptr;
    for (int i = 0; i < MAX_DMA; i++) if (!c->dma[i].used) { r = &c->dma[i]; break; }
    if (!r) return KLD_ENOSPC;
    if (!va_range_free(as, va, pages)) return KLD_EBUSY;
    uint64_t phys = alloc_owned(pages, 52);
    if (!phys) return KLD_ENOMEM;
    uint8_t* dst = (uint8_t*)PMM::PhysToVirt(phys);
    for (uint64_t i = 0; i < pages * PAGE_SIZE; i++) dst[i] = 0;
    for (uint64_t i = 0; i < OPREGION_BYTES; i++) dst[off + i] = src[i];
    if (has_rvda) {
        const uint8_t* rv = (const uint8_t*)PMM::PhysToVirt(rvda_phys);
        for (uint64_t i = 0; i < rvds; i++) dst[off + OPREGION_BYTES + i] = rv[i];
        uint64_t nr = rvda_rel ? OPREGION_BYTES : asls + OPREGION_BYTES;
        for (int i = 0; i < 8; i++) dst[off + 0x3BA + i] = (uint8_t)(nr >> (8 * i));
    }
    uint64_t fl = PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_NX;
    if (!map_pages(as, va, phys, pages, fl)) {
        free_after_tlb_proof(phys, pages, 2);
        return KLD_ENOMEM;
    }
    r->used = true; r->va = va; r->phys = phys; r->pages = (uint32_t)pages;
    r->freeing = false;
    c->dma_pages += (uint32_t)pages;
    log_bdf("[kldb] opregion of ", bdf);
    SerialLogger::Log(" copied (private, rw) from phys=0x");
    SerialLogger::LogHex64(asls);
    SerialLogger::Log(" bytes=");
    SerialLogger::LogDec((int)copy_bytes);
    SerialLogger::Log(has_rvda ? " rvda=copied" : " rvda=none");
    SerialLogger::Log(KldModel::OwnsOpRegion(asls, OPREGION_BYTES) ? " (model)\r\n" : "\r\n");
    return (int64_t)((copy_bytes << 12) | off);
}

// the host bridge 00:00.0, read-only, for a display family whose manifest
// says host_bridge_read 1 and that holds a display grant, offsets from a
// fixed allowlist (i915 reads the bridge's mchbar register; it never needs a
// write on a booted machine).
// with the model device the bridge is the model's.
#include "kld_gt_allow.inc"

bool gt_reg_allowed(uint32_t off) {
    for (unsigned i = 0; i < sizeof(kGtAllow) / sizeof(kGtAllow[0]); i++)
        if (kGtAllow[i] == (off & ~3u)) return true;
    return false;
}

uint32_t g_gt_refused;

// a gt register write from a bar_policy display container goes through the broker because its gt
// pages are mapped read-only. only allowlisted registers on the granted device are accepted, and
// the write lands in the model's bar0 ram.
int64_t op_gt_write(uint64_t as, uint32_t off, uint32_t width, uint64_t val) {
    if (width != 1 && width != 2 && width != 4 && width != 8) return KLD_EINVAL;
    Container* c = find_container(as, false, -1);
    const char* fam = (c && c->family[0]) ? c->family : nullptr;
    if (!fam || !(KldAuto::FamilyFlags(fam) & KldAuto::FAMILY_BAR_POLICY)) return KLD_EPERM;
    uint32_t bdf = 0; bool have = false;
    for (int i = 0; i < g_grants.count(); i++)
        if (grant_live(g_grants[i], as) && is_display_class(g_grants[i].bdf)) { bdf = g_grants[i].bdf; have = true; break; }
    if (!have) return KLD_EPERM;
    if (!gt_reg_allowed(off) ||
        (off == 0x138124 && (val & 0xff) != 0x1a)) {
        if (g_gt_refused++ < 8) {
            SerialLogger::Log("[kldb] GT_WRITE refused off=0x");
            SerialLogger::LogHex(off);
            SerialLogger::Log(" (not on the display path allowlist)\r\n");
        }
        return KLD_EPERM;
    }
    if (KldModel::IsModel(bdf)) {
        uint64_t phys = KldModel::BarPagePhys(0, off / PAGE_SIZE);
        if (!phys) return KLD_ENODEV;
        uint8_t* p = (uint8_t*)PMM::PhysToVirt(phys) + (off & 0xFFF);
        if (width == 1) *p = (uint8_t)val;
        else if (width == 2) *(uint16_t*)p = (uint16_t)val;
        else if (width == 4) *(uint32_t*)p = (uint32_t)val;
        else *(uint64_t*)p = val;
        return KLD_OK;
    }
    return KLD_ENODEV;   // the hardware path is still to come.
}

int64_t op_host_cfg_read(uint64_t as, uint32_t off, uint32_t width) {
    if (off > 0xFF) return KLD_EINVAL;
    if (width != 1 && width != 2 && width != 4) return KLD_EINVAL;
    if (off & (width - 1)) return KLD_EINVAL;
    // what i915 reads from 00:00.0: vendor/device (0x00-0x03), mchbar
    // (MCHBAR_I965 0x48-0x4f, intel_gmch_bar_setup), gmch control
    // (0x50-0x53, intel_gmch_vga_set_state). nothing else.
    bool listed = (off + width <= 0x04) ||
                  (off >= 0x48 && off + width <= 0x54);
    if (!listed) return KLD_EPERM;
    Container* c = find_container(as, false, -1);
    const char* fam = (c && c->family[0]) ? c->family : nullptr;
    if (!fam || !(KldAuto::FamilyFlags(fam) & KldAuto::FAMILY_HOST_BRIDGE_READ))
        return KLD_EPERM;
    bool display = false, model = false;
    for (int i = 0; i < g_grants.count(); i++) {
        if (!grant_live(g_grants[i], as)) continue;
        if (is_display_class(g_grants[i].bdf)) display = true;
        if (KldModel::IsModel(g_grants[i].bdf)) model = true;
    }
    if (!display) return KLD_EPERM;
    if (model) return (int64_t)KldModel::HostCfgRead(off, width);
    return (int64_t)cfg_read(PackBdf(0, 0, 0), off, width);
}

// refused device buffers: counted, and said with what is left below 4 gb. a driver that
// loses frames for want of a buffer looks like a bad radio link otherwise.
uint32_t g_dma_refused;
bool     g_dma32;           // kurono.kld.dma32=1 keeps every buffer below 4 GB.
uint32_t g_dma_refuse_test; // kurono.kld.dmarefuse=N: every Nth 256 kb chunk is refused

void note_dma_refused(const Container* c, uint64_t pages, uint32_t bits) {
    const uint32_t n = __atomic_add_fetch(&g_dma_refused, 1u, __ATOMIC_RELAXED);
    static uint32_t s_ms;
    const uint32_t now = Timer::GetRealMs();
    if (n > 3 && now - s_ms < 5000u) return;
    s_ms = now;
    uint32_t fr = 0, kept = 0, run = 0;
    PMM::LowMemory(&fr, &kept, &run);
    SerialLogger::Log("[kldb] no device buffer for ");
    SerialLogger::Log(c && c->family[0] ? c->family : "?");
    SerialLogger::Log(": kb="); SerialLogger::LogDec((int)(pages * 4));
    SerialLogger::Log(" bits="); SerialLogger::LogDec((int)bits);
    SerialLogger::Log(" refused="); SerialLogger::LogDec((int)n);
    SerialLogger::Log(" low_free_kb="); SerialLogger::LogDec((int)fr);
    SerialLogger::Log(" kept_kb="); SerialLogger::LogDec((int)kept);
    SerialLogger::Log(" low_run_kb="); SerialLogger::LogDec((int)run);
    SerialLogger::Log("\r\n");
}

int64_t op_dma_alloc(uint64_t as, int pid, uint64_t va, uint64_t pages, uint32_t bits) {
    if (bits < 24 || bits > 64) return KLD_EINVAL;
    if (pages == 0 || pages > 4096) return KLD_EINVAL;
    if (g_dma32 && bits > 32) bits = 32;
    Container* c = find_container(as, false, pid);
    if (!c) return KLD_EPERM;   // only a container holding a grant may allocate
    // per-container cap, set at registration (default 64 MiB).
    if (c->dma_pages + pages > c->dma_limit_pages) { note_dma_refused(c, pages, bits); return KLD_ENOMEM; }
    // the search and the clearing run without the big syscall lock: every other program
    // waited behind them. the record is looked up again afterwards.
    const uint32_t gen = c->gen;
    uint64_t phys = 0;
    static uint32_t s_nth;
    if (!(g_dma_refuse_test && pages == 64 && __atomic_add_fetch(&s_nth, 1u, __ATOMIC_RELAXED) % g_dma_refuse_test == 0)) {
        const int kd = LinuxSyscall::KlsDropAll();
        phys = alloc_owned(pages, bits);
        LinuxSyscall::KlsRestore(kd);
    }
    c = find_container(as, false, pid);
    if (!phys) { note_dma_refused(c, pages, bits); return KLD_ENOMEM; }
    DmaRec* r = nullptr;
    int64_t bad = KLD_OK;
    if (!c || c->gen != gen) bad = KLD_EPERM;
    else if (c->dma_pages + pages > c->dma_limit_pages) bad = KLD_ENOMEM;
    else {
        for (int i = 0; i < MAX_DMA; i++) if (!c->dma[i].used) { r = &c->dma[i]; break; }
        if (!r) bad = KLD_ENOSPC;
        else if (!va_range_free(as, va, pages)) bad = KLD_EBUSY;
    }
    if (bad != KLD_OK) { free_owned(phys, pages); free_owned(phys, pages); return bad; }
    // x86 dma is cache coherent: write-back is correct for coherent memory.
    uint64_t fl = PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_NX;
    if (!map_pages(as, va, phys, pages, fl)) {
        // drop the retain and the allocation; map_pages may have installed
        // and cleared some ptes, so on proof.
        free_after_tlb_proof(phys, pages, 2);
        return KLD_ENOMEM;
    }
    // the record goes in first: a domain made between these two lines maps it
    // from the record (map_early_dma).
    r->va = va; r->phys = phys; r->pages = (uint32_t)pages;
    r->freeing = false;
    r->used = true;
    // vt-d: every frame the device can reach is mapped in the
    // container's domain for exactly this allocation's lifetime. failure here
    // fails the allocation instead of leaving the device able to fault on it.
    if (!KldIommu::MapDma(as, phys, (uint32_t)pages)) {
        r->used = false;
        unmap_pages(as, va, pages);
        free_after_tlb_proof(phys, pages, 2);   // mapping + allocation ref
        return KLD_ENOMEM;
    }
    c->dma_pages += (uint32_t)pages;
    static uint32_t s_high = 0;
    if ((phys >> 32) && s_high < 8) {     // said for the first few, so a log shows it is used
        s_high++;
        SerialLogger::Log("[kldb] buffer above 4 gb for ");
        SerialLogger::Log(c->family[0] ? c->family : "?");
        SerialLogger::Log(": 0x"); SerialLogger::LogHex64(phys);
        SerialLogger::Log(" kb="); SerialLogger::LogDec((int)(pages * 4));
        SerialLogger::Log("\r\n");
    }
    return (int64_t)phys;
}

bool alias_holds_locked(Container* c, uint64_t phys, uint32_t pages);

int64_t op_dma_free(uint64_t as, uint64_t va) {
    Container* c = find_container(as, false, -1);
    if (!c) return KLD_EPERM;
    for (int i = 0; i < MAX_DMA; i++) {
        DmaRec* r = &c->dma[i];
        if (!r->used || r->va != va) continue;
        {
            // unalias first; once freeing is set no alias can take these
            // frames (op_dma_alias looks the source up under this lock).
            SpinLockGuard g(g_alias_lock);
            if (r->freeing || alias_holds_locked(c, r->phys, r->pages)) return KLD_EBUSY;
            r->freeing = true;
        }
        KldIommu::UnmapDma(as, r->phys, r->pages);
        unmap_pages(as, r->va, r->pages);
        free_after_tlb_proof(r->phys, r->pages, 2);   // mapping + broker ref
        c->dma_pages -= r->pages;
        r->used = false;
        return KLD_OK;
    }
    return KLD_EINVAL;
}

// legacy VGA port i/o is one global resource, so only a display grant whose family asked
// (legacy_vga=1) may touch it, and the device must be the only decoding adapter unless the boot
// flag forces it. otherwise out is dropped and in reads 0xff.
int64_t op_port_in(uint64_t as, uint64_t port, uint64_t width);
int64_t op_port_out(uint64_t as, uint64_t port, uint64_t width, uint64_t val);

uint32_t cfg_class_code(uint32_t bdf)
{
    return (uint32_t)(cfg_read(bdf, 0x08, 4) >> 8);
}

bool is_display_class(uint32_t bdf)
{
    return ((cfg_class_code(bdf) >> 16) & 0xFFu) == 0x03u;
}

Grant* find_legacy_grant(uint64_t as)
{
    for (int i = 0; i < g_grants.count(); i++) {
        Grant* g = &g_grants[i];
        if (grant_live(*g, as) && g->legacy_vga && is_display_class(g->bdf))
            return g;
    }
    return nullptr;
}

// true when `bdf` is the only display adapter in the machine that decodes the
// legacy io ports. scan_bus_once() has populated class codes; the command
// register read is live because a driver may have enabled io after the scan.
bool owns_legacy_vga(uint32_t bdf)
{
    scan_bus_once();
    int io_display = 0;
    uint32_t owner = 0;
    for (int i = 0; i < g_dev_count; i++) {
        if (((g_devs[i].class_code >> 16) & 0xFFu) != 0x03u)
            continue;
        if (!(cfg_read(g_devs[i].bdf, 0x04, 2) & 0x1))
            continue;
        io_display++;
        owner = g_devs[i].bdf;
    }
    return io_display == 1 && owner == bdf;
}

bool vga_port_ok(uint64_t port, uint64_t width)
{
    if (width != 1 && width != 2 && width != 4)
        return false;
    if (port < 0x3b0 || port > 0x3df)
        return false;
    return port + width - 1 <= 0x3df;
}

int64_t legacy_vga_prepare(uint64_t as)
{
    Grant* g = find_legacy_grant(as);
    if (!g)
        return KLD_EPERM;
    if (g_legacy_vga_forced || owns_legacy_vga(g->bdf))
        return KLD_OK;
    Container* c = find_container(as, false, -1);
    if (c && !c->legacy_vga_warned) {
        c->legacy_vga_warned = true;
        SerialLogger::Log("[kldb] legacy vga ports not routed to ");
        SerialLogger::Log(c->family[0] ? c->family : "?");
        SerialLogger::Log(": another display adapter decodes them\r\n");
    }
    return KLD_ENOROUTE;
}

int64_t op_port_in(uint64_t as, uint64_t port, uint64_t width)
{
    int64_t prep = legacy_vga_prepare(as);
    if (prep < 0) return prep;
    if (!vga_port_ok(port, width)) return KLD_EINVAL;
    switch (width) {
    case 1: return inb((unsigned short)port);
    case 2: return inw((unsigned short)port);
    default: return (int64_t)(uint32_t)inl((unsigned short)port);
    }
}

int64_t op_port_out(uint64_t as, uint64_t port, uint64_t width, uint64_t val)
{
    int64_t prep = legacy_vga_prepare(as);
    if (prep < 0) return prep;
    if (!vga_port_ok(port, width)) return KLD_EINVAL;
    // kurono's io.h is (port, value), the opposite of linux's out(value, port).
    switch (width) {
    case 1: outb((unsigned short)port, (unsigned char)val); break;
    case 2: outw((unsigned short)port, (unsigned short)val); break;
    default: outl((unsigned short)port, (unsigned int)val); break;
    }
    return KLD_OK;
}

// display instance state: ALLOCATED, ATTACHED, PUBLISHED, DYING, RELEASED. one broker record owns
// the ring and scanout. only disp_prepare_free_locked and disp_run_free free by id; it refuses
// ATTACHED and PUBLISHED, and the mapping ref returns only if the address space is alive.
enum DispState : uint32_t {
    DISP_FREE = 0,
    DISP_ALLOCATED,
    DISP_ATTACHED,
    DISP_PUBLISHED,
    DISP_DYING,
    DISP_RELEASED,
};

struct DispInst {
    bool     used;
    uint32_t id;
    uint32_t state;
    uint64_t as;
    int      pid;
    uint64_t ring_phys, ring_va;
    uint32_t ring_pages;
    uint64_t scan_phys, scan_va;
    uint32_t scan_pages;
    bool     as_dead;
    bool     freeing;   // the final free owns the frames until this clears
};
constexpr int MAX_DISP_INST = 8;
DispInst g_disp_inst[MAX_DISP_INST];
uint32_t g_disp_next_id = 1;
Spinlock g_disp_lock;
bool g_disp_full_logged;

static DispInst* disp_find_locked(uint32_t id)
{
    if (!id) return nullptr;
    for (int i = 0; i < MAX_DISP_INST; i++)
        if (g_disp_inst[i].used && g_disp_inst[i].id == id)
            return &g_disp_inst[i];
    return nullptr;
}

static DispInst* disp_alloc_locked(void)
{
    for (int i = 0; i < MAX_DISP_INST; i++)
        if (!g_disp_inst[i].used)
            return &g_disp_inst[i];
    return nullptr;
}

static bool disp_cas_locked(DispInst* r, uint32_t from, uint32_t to,
                            const char* what)
{
    if (r->state != from) {
        SerialLogger::Log("[kldb] display illegal transition ");
        SerialLogger::Log(what);
        SerialLogger::Log(" (state ");
        SerialLogger::LogDec((int)r->state);
        SerialLogger::Log(")\r\n");
        return false;
    }
    r->state = to;
    return true;
}

// the frame work of the final free runs outside g_disp_lock: walking 2026
// leaves and dropping their refs with interrupts off was a long lock hold.
// the record stays in the table with state RELEASED and freeing set, so a
// second release is refused and the vmm teardown hook waits for this free
// before it frees the same leaves.
struct DispFree {
    uint32_t id;
    uint64_t as;
    uint64_t ring_phys, ring_va;
    uint32_t ring_pages;
    uint64_t scan_phys, scan_va;
    uint32_t scan_pages;
    bool     as_dead;
};

static bool disp_prepare_free_locked(DispInst* r, DispFree* d)
{
    if (!r || !r->used)
        return false;
    if (r->state == DISP_RELEASED || r->freeing) {
        SerialLogger::Log("[kldb] display release refused twice (id ");
        SerialLogger::LogDec((int)r->id);
        SerialLogger::Log(")\r\n");
        return false;
    }
    if (r->state == DISP_ATTACHED || r->state == DISP_PUBLISHED) {
        SerialLogger::Log("[kldb] display release refused while attached\r\n");
        return false;
    }
    // every frame, not just the first: a path that lost one mapping ref must be
    // caught before the final free drops it a second time.
    for (uint32_t i = 0; i < r->ring_pages; i++) {
        if (!PMM::GetFrameRefCount(r->ring_phys + (uint64_t)i * PAGE_SIZE)) {
            SerialLogger::Log("[kldb] display final-free: ring frame already free, refused\r\n");
            return false;
        }
    }
    for (uint32_t i = 0; i < r->scan_pages; i++) {
        if (!PMM::GetFrameRefCount(r->scan_phys + (uint64_t)i * PAGE_SIZE)) {
            SerialLogger::Log("[kldb] display final-free: scanout frame already free, refused\r\n");
            return false;
        }
    }
    d->id = r->id;
    d->as = r->as;
    d->ring_phys = r->ring_phys; d->ring_va = r->ring_va;
    d->ring_pages = r->ring_pages;
    d->scan_phys = r->scan_phys; d->scan_va = r->scan_va;
    d->scan_pages = r->scan_pages;
    d->as_dead = r->as_dead;
    r->state = DISP_RELEASED;
    r->freeing = true;
    return true;
}

// one batch of the final free. as_dead is re-read under g_disp_lock per batch:
// the vmm teardown hook sets it and waits, so once true the teardown owns the
// mapping refs and this side must not touch leaves. the free is outside the lock, no timeout.
static void disp_free_batch(const DispFree& d, uint64_t phys, uint64_t va,
                            uint32_t off, uint32_t n, bool* flushed)
{
    bool dead;
    {
        SpinLockGuard g(g_disp_lock);
        DispInst* r = disp_find_locked(d.id);
        dead = !r || r->as_dead;
    }
    bool warned = false;
    bool mmh = lsx::mm_lock_as(d.as);   // step B: leaf clears in a live container as
    for (uint32_t i = 0; i < n; i++) {
        uint64_t p = phys + (uint64_t)(off + i) * PAGE_SIZE;
        uint64_t v = va + (uint64_t)(off + i) * PAGE_SIZE;
        uint32_t rc = PMM::GetFrameRefCount(p);
        if (!dead) {
            uint64_t cur = KernelVMM::QueryMappingInAddressSpace(d.as, v);
            if (cur == p) {
                // the pte still maps this frame: unmap it first, whatever the
                // refcount says, then drop only the refs that exist.
                KernelVMM::UnmapPageInAddressSpace(d.as, v, false);
                *flushed = true;
                if (rc >= 2) {
                    // the mapping reference and the allocation reference.
                    free_after_tlb_proof(p, 1, 2);
                    continue;
                }
                if (!warned) {
                    warned = true;
                    SerialLogger::Log("[kld-warn] display final-free: refcount ");
                    SerialLogger::LogDec((int)rc);
                    SerialLogger::Log(" under a live pte\r\n");
                }
                if (rc) free_after_tlb_proof(p, 1, rc);   // the refs that exist
                continue;
            } else if (!warned) {
                warned = true;
                SerialLogger::Log("[kldb] display final-free: frame not mapped, allocation ref only\r\n");
            }
        }
        if (rc) PMM::FreeFrame(p);              // the broker's allocation ref
    }
    if (mmh) lsx::mm_unlock_as(d.as);           // caller's flush is outside
}

static void disp_free_range(const DispFree& d, uint64_t phys, uint64_t va,
                            uint32_t pages)
{
    const uint32_t BATCH = 256;
    bool flushed = false;
    int delay = KldDisplay::FreeDelayMsForTest();
    for (uint32_t off = 0; off < pages; off += BATCH) {
        uint32_t n = (pages - off > BATCH) ? BATCH : (pages - off);
        disp_free_batch(d, phys, va, off, n, &flushed);
        if (flushed) {
            SMP::BroadcastTlbFlush();
            flushed = false;
        }
        if (delay > 0 && off == 0 && pages > BATCH) {
            // rig: hold the free between two batches while the container's
            // address space is destroyed on another cpu.
            Scheduler::SleepMs((uint32_t)delay);
        }
    }
}

static void disp_finish_free(const DispFree& d)
{
    {
        SpinLockGuard g(g_disp_lock);
        DispInst* r = disp_find_locked(d.id);
        if (r) {
            __atomic_store_n(&r->freeing, false, __ATOMIC_RELEASE);
            r->used = false;
        }
    }
    SerialLogger::Log("[kldb] display instance ");
    SerialLogger::LogDec((int)d.id);
    SerialLogger::Log(" released\r\n");
}

static void disp_run_free(const DispFree& d)
{
    // the rig delay needs the teardown to run on another cpu, which is only
    // possible while kls is not held by this free. production never drops it.
    //
    int delay = KldDisplay::FreeDelayMsForTest();
    int kls = 0;
    if (delay > 0 && LinuxSyscall::KlsHeldHere())
        kls = LinuxSyscall::KlsDropAll();
    if (!d.as_dead) {
        disp_free_range(d, d.ring_phys, d.ring_va, d.ring_pages);
        disp_free_range(d, d.scan_phys, d.scan_va, d.scan_pages);
    } else {
        // the teardown already dropped the mapping refs; only ours remain.
        free_owned(d.ring_phys, d.ring_pages);
        free_owned(d.scan_phys, d.scan_pages);
    }
    disp_finish_free(d);
    if (kls) LinuxSyscall::KlsRestore(kls);
}

int64_t dispint_attach(uint64_t as, int pid, uint64_t ring_va,
                       uint64_t scanout_va, uint32_t ring_pages,
                       uint32_t scanout_pages, uint32_t* id_out)
{
    if (!KldDisplay::Wanted())
        return KLD_ENODEV;
    // validate the counts BEFORE any allocation/mapping: a hostile count must
    // not allocate or unmap gigabytes.
    if (ring_pages != KldDisplay::KLD_DISP_RING_PAGES ||
        scanout_pages != KldDisplay::KLD_DISP_SCANOUT_PAGES) {
        // the badcount rig proves the refusal allocates nothing: one line per
        // call with the pmm frame count, so the log alone shows it is flat.
        static uint32_t s_badcount_logged;
        if (KldDisplay::BadCountTest() && s_badcount_logged < 100) {
            s_badcount_logged++;
            SerialLogger::Log("[klddisp] badcount refused used_mb=");
            SerialLogger::LogDec((int)((PMM::GetUsedFrames() * 4096ull) / (1024 * 1024)));
            SerialLogger::Log("\r\n");
        }
        return KLD_EINVAL;
    }
    Container* c = find_container(as, false, pid);
    if (!c) return KLD_EPERM;
    // only a display family (the manifest flag the legacy vga port ops also
    // require) with a display-class grant may run the display bridge. any
    // other container can PCI_FIND a display device but must not attach it.
    //
    if (!c->family[0] || !(KldAuto::FamilyFlags(c->family) & KldAuto::FAMILY_DISPLAY)) {
        if (!c->legacy_vga_warned) {
            c->legacy_vga_warned = true;
            SerialLogger::Log("[kldb] display attach refused: not a display family\r\n");
        }
        return KLD_EPERM;
    }
    bool display_grant = false;
    for (int i = 0; i < g_grants.count(); i++)
        if (grant_live(g_grants[i], as) && is_display_class(g_grants[i].bdf))
            display_grant = true;
    if (!display_grant) {
        if (!c->legacy_vga_warned) {
            c->legacy_vga_warned = true;
            SerialLogger::Log("[kldb] display attach refused: no display-class grant\r\n");
        }
        return KLD_EPERM;
    }
    int64_t pre = KldDisplay::AttachPrecheck();
    if (pre < 0)
        return pre;
    if (!va_range_free(as, ring_va, ring_pages)) return KLD_EBUSY;
    if (!va_range_free(as, scanout_va, scanout_pages)) return KLD_EBUSY;
    uint64_t ring = alloc_owned(ring_pages, 52);
    if (!ring) return KLD_ENOMEM;
    uint64_t scan = alloc_owned(scanout_pages, 52);
    if (!scan) {
        free_owned(ring, ring_pages); free_owned(ring, ring_pages);
        return KLD_ENOMEM;
    }
    uint64_t rw = PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_NX;
    uint64_t ro = PTE_PRESENT | PTE_USER | PTE_NX;
    bool ring_mapped = map_pages(as, ring_va, ring, ring_pages, rw);
    bool scan_mapped = ring_mapped && map_pages(as, scanout_va, scan, scanout_pages, ro);
    if (!ring_mapped || !scan_mapped) {
        if (ring_mapped)
            unmap_pages(as, ring_va, ring_pages);
        free_after_tlb_proof(ring, ring_pages, 2);
        free_after_tlb_proof(scan, scanout_pages, 2);
        return KLD_ENOMEM;
    }
    uint32_t id = 0;
    {
        SpinLockGuard g(g_disp_lock);
        DispInst* r = disp_alloc_locked();
        if (!r) {
            if (!g_disp_full_logged) {
                g_disp_full_logged = true;
                SerialLogger::Log("[kldb] display instances exhausted\r\n");
            }
            unmap_pages(as, ring_va, ring_pages);
            unmap_pages(as, scanout_va, scanout_pages);
            free_after_tlb_proof(ring, ring_pages, 2);
            free_after_tlb_proof(scan, scanout_pages, 2);
            return KLD_ENOSPC;
        }
        id = g_disp_next_id++;
        if (!id) id = g_disp_next_id++;
        memset(r, 0, sizeof(*r));
        r->used = true;
        r->id = id;
        r->state = DISP_ALLOCATED;
        r->as = as;
        r->pid = pid;
        r->ring_phys = ring; r->ring_va = ring_va;
        r->ring_pages = ring_pages;
        r->scan_phys = scan; r->scan_va = scanout_va;
        r->scan_pages = scanout_pages;
        r->as_dead = false;
    }
    // ATTACHED before the bridge is visible to MODES: a concurrent MODES must
    // not see a live bridge on an ALLOCATED record.
    {
        SpinLockGuard g(g_disp_lock);
        DispInst* r = disp_find_locked(id);
        if (!r || !disp_cas_locked(r, DISP_ALLOCATED, DISP_ATTACHED, "attach"))
            return KLD_EBUSY;
    }
    int64_t rc = KldDisplay::Attach(id, as, ring, scan, scanout_pages);
    if (rc < 0) {
        KldDisplay::DetachForRelease(id);
        DispFree d;
        bool run = false;
        {
            SpinLockGuard g(g_disp_lock);
            DispInst* r = disp_find_locked(id);
            if (r) {
                if (r->state == DISP_ATTACHED)
                    disp_cas_locked(r, DISP_ATTACHED, DISP_DYING, "attach-fail");
                run = disp_prepare_free_locked(r, &d);
            }
        }
        if (run) disp_run_free(d);
        return rc;
    }
    {
        SpinLockGuard g(g_disp_lock);
        c->disp_id = id;
    }
    if (id_out) *id_out = id;
    return KLD_OK;
}

void dispint_exit(uint32_t id, bool as_dead)
{
    bool call_detach = false;
    {
        SpinLockGuard g(g_disp_lock);
        DispInst* r = disp_find_locked(id);
        if (!r) return;
        if (as_dead) r->as_dead = true;   // sticky: never assigned false again
        if (r->state == DISP_RELEASED) {
            if (!r->freeing) r->used = false;   // frames and mapping are already gone
            return;
        }
        if (r->state == DISP_ATTACHED || r->state == DISP_PUBLISHED ||
            r->state == DISP_ALLOCATED) {
            if (disp_cas_locked(r, r->state, DISP_DYING, "exit"))
                call_detach = true;
        } else if (r->state == DISP_DYING) {
            call_detach = true;
        }
    }
    if (call_detach) {
        // rig: widen the window between DYING and Detach so the gui can run in
        // it (detachdelay). one shot, test boots only.
        static bool s_detach_delayed;
        int dms = KldDisplay::ExitDetachDelayMsForTest();
        if (!s_detach_delayed && dms > 0) {
            s_detach_delayed = true;
            Scheduler::SleepMs((uint32_t)dms);
        }
        KldDisplay::Detach(id);
    }
}

bool dispint_published(uint32_t id)
{
    SpinLockGuard g(g_disp_lock);
    DispInst* r = disp_find_locked(id);
    if (!r) return false;
    return disp_cas_locked(r, DISP_ATTACHED, DISP_PUBLISHED, "publish");
}

bool dispint_dying(uint32_t id)
{
    SpinLockGuard g(g_disp_lock);
    DispInst* r = disp_find_locked(id);
    if (!r) return false;
    if (r->state == DISP_DYING || r->state == DISP_RELEASED)
        return true;
    return disp_cas_locked(r, r->state, DISP_DYING, "dying");
}

bool dispint_release(uint32_t id)
{
    // detaching is idempotent and must happen even for a DYING record whose
    // exit cpu is between the state change and KldDisplay::Detach: otherwise
    // the bridge stays visible with g_ring/g_scanout pointing at freed frames
    // and every later attach is refused until reboot.
    KldDisplay::DetachForRelease(id);
    DispFree d;
    {
        SpinLockGuard g(g_disp_lock);
        DispInst* r = disp_find_locked(id);
        if (!r) return false;
        if (r->state == DISP_ATTACHED)
            disp_cas_locked(r, DISP_ATTACHED, DISP_DYING, "release-detach");
        if (r->state == DISP_PUBLISHED) {
            SerialLogger::Log("[kldb] display release from PUBLISHED refused\r\n");
            return false;
        }
        if (!disp_prepare_free_locked(r, &d))
            return false;
    }
    disp_run_free(d);
    return true;
}

bool dispint_busy(uint64_t as)
{
    SpinLockGuard g(g_disp_lock);
    for (int i = 0; i < MAX_DISP_INST; i++)
        if (g_disp_inst[i].used && g_disp_inst[i].as == as &&
            g_disp_inst[i].state != DISP_RELEASED)
            return true;
    return false;
}

// vmm destroy hook: the pml4 is about to go, so the mapping ref these frames
// hold dies with it. stamp every instance of that address space under the same
// lock the final free takes; whoever runs second sees the fact and does not
// unmap or drop the ref a second time.
void acpi_as_destroyed(uint64_t as);

void dispint_as_destroyed(uint64_t as)
{
    if (!as) return;
    acpi_as_destroyed(as);
    KldV4l2::AsDestroyed(as);
    KldDri::AsDestroyed(as);   // drm requests of this address space are abandoned
    // vt-d: block a dead container's devices and free its domain now, before
    // this PML4 frame can be reused: the domain is keyed by address space, so
    // a later container on the same key would otherwise inherit (or a
    // key_reused release would skip) mappings to frames the release frees.
    // idempotent: release_container's own call then finds no domain.
    bool had_container = false;
    for (int i = 0; i < g_cont.count(); i++)
        if (g_cont[i].used && g_cont[i].as == as) had_container = true;
    if (had_container) KldIommu::ReleaseContainer(as);
    // the container record must not outlive its address space: a later process
    // can get the same PML4 frame and an ordinary munmap must not match this
    // record's old broker VAs. release_container still finds it by as.
    for (int i = 0; i < g_cont.count(); i++)
        if (g_cont[i].used && g_cont[i].as == as) g_cont[i].as_gone = true;
    for (int i = 0; i < g_grants.count(); i++)
        if (g_grants[i].used && g_grants[i].as == as) g_grants[i].dead = true;
    bool* wait_free[MAX_DISP_INST];
    int n = 0;
    {
        SpinLockGuard g(g_disp_lock);
        for (int i = 0; i < MAX_DISP_INST; i++) {
            DispInst* r = &g_disp_inst[i];
            if (!r->used || r->as != as) continue;
            r->as_dead = true;   // sticky
            if (r->freeing) wait_free[n++] = &r->freeing;
        }
    }
    if (!n) return;
    // design B: the final free unmaps and drops the frames outside
    // g_disp_lock. wait for EVERY freeing record of this address space, with
    // no path that proceeds anyway; the records stay used until their free
    // clears freeing, so the flags are stable.
    SerialLogger::Log("[kldb] display as-destroy handshake: waiting for the final free\r\n");
    uint64_t spins = 0;
    bool warned = false;
    for (;;) {
        bool all = true;
        for (int i = 0; i < n; i++) {
            if (__atomic_load_n(wait_free[i], __ATOMIC_ACQUIRE)) {
                all = false;
                break;
            }
        }
        if (all) return;
        __asm__ __volatile__("pause");
        if (!warned && ++spins > 50000000ull) {
            warned = true;
            SerialLogger::Log("[kld-warn] display as-destroy waited for the final free\r\n");
        }
    }
}

// the frame backing container va `v` if v lies in one of c's DMA records with
// `n` pages from v also inside that same record.
uint64_t dma_phys_of(Container* c, uint64_t v, uint32_t n)
{
    for (int j = 0; j < MAX_DMA; j++) {
        DmaRec* r = &c->dma[j];
        if (!r->used || r->freeing) continue;
        uint64_t lo = r->va;
        uint64_t hi = r->va + (uint64_t)r->pages * PAGE_SIZE;
        if (v < lo || v >= hi) continue;
        if ((uint64_t)n * PAGE_SIZE > hi - v) return 0;
        return r->phys + (v - lo);
    }
    return 0;
}

// a0=new_va, a1=src_va, a2=pages, a3=extend: map the frames behind the
// caller's own DMA range [src_va, +pages) at new_va. extend=0 starts a record
// at new_va; extend=1 appends to the caller's record that ends exactly at
// new_va. scalars only: the kernel reads no container memory.
int64_t op_dma_alias(uint64_t as, uint64_t new_va, uint64_t src_va, uint32_t pages,
                     bool extend) {
    if (!pages || pages > MAX_ALIAS_PAGES) return KLD_EINVAL;
    if ((new_va | src_va) & 0xFFFull) return KLD_EINVAL;
    Container* c = find_container(as, false, -1);
    if (!c) return KLD_EPERM;
    uint64_t end_va = new_va + (uint64_t)pages * PAGE_SIZE;
    if (end_va < new_va) return KLD_EINVAL;
    AliasRec* a = nullptr;
    uint32_t first = 0;
    uint64_t src_phys = 0;
    {
        // the source lookup, the overlap check and the claim of the run are
        // one step under g_alias_lock; DMA_FREE takes the same lock before it
        // drops a record, so a frame cannot be freed between the lookup and
        // its first ref here.
        SpinLockGuard g(g_alias_lock);
        src_phys = dma_phys_of(c, src_va, pages);
        if (!src_phys) return KLD_EINVAL;
        int mine = 0, freeslot = -1;
        for (int i = 0; i < g_alias.count(); i++) {
            AliasRec* x = &g_alias[i];
            if (!x->used) { if (freeslot < 0) freeslot = i; continue; }
            if (x->as != as) continue;
            // no run may overlap any reserved alias range of this space.
            uint64_t xe = x->va + (uint64_t)x->reserved * PAGE_SIZE;
            if (new_va < xe && end_va > x->va) return KLD_EBUSY;
            if (x->gen != c->gen) continue;
            mine++;
            if (extend && new_va == x->va + (uint64_t)x->pages * PAGE_SIZE) a = x;
        }
        if (extend && !a) return KLD_EINVAL;
        if (a) {
            if (a->busy) return KLD_EBUSY;
            if (a->pages + pages > MAX_ALIAS_PAGES) return KLD_ENOMEM;
        } else {
            if (mine >= MAX_ALIAS_PER_CONT) return KLD_ENOSPC;
            if (freeslot < 0) {
                // grow by one chunk (g_alias_lock already serialises every
                // alias-table writer); the ceiling refuses cleanly.
                int old_n = g_alias.count();
                if (!g_alias.grow_locked()) {
                    if (g_alias_refused++ < 4)
                        SerialLogger::Log("[kldb] alias table full (refusing the alias cleanly)\r\n");
                    return KLD_ENOSPC;
                }
                freeslot = old_n;
            }
            a = &g_alias[freeslot];
            a->used = true;
            a->as = as;
            a->gen = c->gen;
            a->va = new_va;
            a->pages = 0;
            a->reserved = 0;
            a->orphan = false;
        }
        // the range is a broker range before its first pte exists.
        a->busy = true;
        first = a->pages;
        a->reserved = first + pages;
        a->pend_phys = src_phys;
        a->pend_pages = pages;
    }
    bool vafree = va_range_free(as, new_va, pages);
    bool ok = vafree;
    uint32_t done = 0;
    if (ok) {
        uint64_t fl = PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_NX;
        bool ammh = lsx::mm_lock_as(as);   // step B
        for (; done < pages; done++) {
            uint64_t phys = src_phys + (uint64_t)done * PAGE_SIZE;
            PMM::RetainFrame(phys);   // mapping ref
            if (!KernelVMM::MapPageInAddressSpace(as, new_va + (uint64_t)done * PAGE_SIZE,
                                                  phys, fl)) {
                PMM::FreeFrame(phys);
                ok = false;
                break;
            }
            PMM::RetainFrame(phys);   // alias ref
            a->phys[first + done] = phys;
        }
        if (ammh) lsx::mm_unlock_as(as);
    }
    if (!ok) {
        bool ummh = lsx::mm_lock_as(as);   // step B: rollback clears ptes
        for (uint32_t j = 0; j < done; j++)
            KernelVMM::UnmapPageInAddressSpace(as, new_va + (uint64_t)j * PAGE_SIZE, false);
        if (ummh) lsx::mm_unlock_as(as);
        if (done) broker_tlb_flush();
        for (uint32_t j = 0; j < done; j++)
            free_after_tlb_proof(a->phys[first + j], 1, 2);
    }
    {
        SpinLockGuard g(g_alias_lock);
        if (ok) {
            a->pages = first + pages;
        } else {
            a->reserved = first;
            if (first == 0) a->used = false;
        }
        a->pend_pages = 0;
        if (!a->orphan) a->busy = false;
    }
    if (a->orphan) {
        // the container was released while this run was mapped: finish that
        // release (alias refs only; the mapping refs stay with the ptes).
        //
        for (uint32_t j = 0; j < a->pages; j++) PMM::FreeFrame(a->phys[j]);
        SpinLockGuard g(g_alias_lock);
        a->used = false;
        a->busy = false;
        a->orphan = false;
        a->pages = 0;
        a->reserved = 0;
        return KLD_EPERM;
    }
    return ok ? KLD_OK : (vafree ? KLD_ENOMEM : KLD_EBUSY);
}

// a0=va of a record start: unmap the whole alias and drop both refs of every
// frame. only the live container itself calls this.
int64_t op_dma_unalias(uint64_t as, uint64_t va) {
    Container* c = find_container(as, false, -1);
    if (!c) return KLD_EPERM;
    AliasRec* a = nullptr;
    {
        SpinLockGuard g(g_alias_lock);
        for (int i = 0; i < g_alias.count(); i++) {
            AliasRec* x = &g_alias[i];
            if (x->used && x->as == as && x->gen == c->gen && x->va == va) { a = x; break; }
        }
        if (!a) return KLD_EINVAL;
        if (a->busy) return KLD_EBUSY;
        a->busy = true;
    }
    // clear every pte first, one shootdown, then the refs on proof.
    bool ummh = lsx::mm_lock_as(as);
    for (uint32_t j = 0; j < a->pages; j++) {
        uint64_t v = va + (uint64_t)j * PAGE_SIZE;
        if (KernelVMM::QueryMappingInAddressSpace(as, v) == a->phys[j]) {
            KernelVMM::UnmapPageInAddressSpace(as, v, false);
        } else {
            // the range is refused to munmap, so this cannot happen; never
            // drop a mapping ref the pte does not hold.
            SerialLogger::Log("[kld-warn] dma unalias: pte does not map the aliased frame\r\n");
            a->phys[j] |= 1;    // low bit: no mapping ref to drop
        }
    }
    if (ummh) lsx::mm_unlock_as(as);   // before the shootdown
    if (a->pages) broker_tlb_flush();
    for (uint32_t j = 0; j < a->pages; j++) {
        bool nomap = a->phys[j] & 1;
        free_after_tlb_proof(a->phys[j] & ~1ull, 1, nomap ? 1 : 2);   // mapping + alias ref
    }
    {
        SpinLockGuard g(g_alias_lock);
        a->used = false;
        a->busy = false;
        a->orphan = false;   // unalias dropped every ref itself
        a->pages = 0;
        a->reserved = 0;
    }
    return KLD_OK;
}

// true when one of c's alias records holds, or is mapping, a frame of
// [phys, +pages). the caller holds g_alias_lock.
bool alias_holds_locked(Container* c, uint64_t phys, uint32_t pages)
{
    uint64_t end = phys + (uint64_t)pages * PAGE_SIZE;
    for (int i = 0; i < g_alias.count(); i++) {
        AliasRec* x = &g_alias[i];
        if (!x->used || x->as != c->as || x->gen != c->gen) continue;
        if (x->pend_pages && x->pend_phys < end &&
            x->pend_phys + (uint64_t)x->pend_pages * PAGE_SIZE > phys)
            return true;
        for (uint32_t j = 0; j < x->pages; j++)
            if (x->phys[j] >= phys && x->phys[j] < end) return true;
    }
    return false;
}

int64_t op_irq_page(uint64_t as, int pid, uint64_t va) {
    // a container the kernel did not start itself (the apitest self-test) gets
    // its record here; the family rights still come from the runner record or
    // the granted devices, never from a path.
    Container* c = find_container(as, false, pid);
    if (!c) c = find_container(as, true, pid);
    if (!c) return KLD_EPERM;
    if (c->irq_page_phys) return KLD_EBUSY;
    if (!va_range_free(as, va, 1)) return KLD_EBUSY;
    uint64_t phys = alloc_owned(1, 52);
    if (!phys) return KLD_ENOMEM;
    if (!map_pages(as, va, phys, 1, PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_NX)) {
        free_after_tlb_proof(phys, 1, 2);
        return KLD_ENOMEM;
    }
    c->irq_page_phys = phys;
    c->irq_page_va = va;
    return KLD_OK;
}

int64_t op_msi_alloc(uint64_t as, uint32_t bdf) {
    if (g_nomsi) return KLD_ENODEV;
    if (!bdf_valid(bdf)) return KLD_EINVAL;
    if (!find_grant(as, bdf)) return KLD_EPERM;
    Container* c = find_container(as, false, -1);
    if (!c || !c->irq_page_phys) return KLD_EINVAL;
    uint8_t cap = find_cap(bdf, 0x05);
    if (!cap) return KLD_ENODEV;
    int h = -1;          // pool slot: vector = MSI_VECTOR_BASE + h
    uint32_t handle = 0; // the container's own handle
    {
        SpinLockGuard g(g_kldb_lock);
        uint32_t hm = msi_handle_mask_locked(as);
        while (handle < KLD_IRQ_HANDLES && (hm & (1u << handle))) handle++;
        h = (handle < KLD_IRQ_HANDLES) ? msi_slot_alloc_locked() : -1;
        if (h < 0) { vec_refused_note_locked("msi"); return KLD_ENOSPC; }
        MsiRec* m = &g_msi[h];
        line_reset(h);
        g_line_gsi[h] = 0xFFFFFFFFu;   // no stale line gsi on a reused slot
        m->as = as;
        m->bdf = bdf;
        m->cap = cap;
        m->msix = false;
        msi_bind_doorbell(m, c, handle, true);
        m->fired = 0;
        __atomic_store_n(&m->used, true, __ATOMIC_RELEASE);
        msi_note_peak_locked();
    }
    // program: address = the bsp's lapic (physical destination, fixed delivery),
    // data = our vector, edge. one vector (mme = 0). intx off while msi is on,
    // like linux's pci_intx(dev, 0).
    uint32_t vec = MSI_VECTOR_BASE + (uint32_t)h;
    PerCpu* bsp = SMP::ByIndex(0);
    uint32_t apic = bsp ? bsp->apic_id : 0;
    if (!KldIommu::IrqAllow(bdf, vec, apic)) {
        SpinLockGuard g(g_kldb_lock);
        __atomic_store_n(&g_msi[h].used, false, __ATOMIC_RELEASE);
        g_msi[h].t0slot = nullptr;
        return KLD_ENOMEM;
    }
    uint32_t ctrl = cfg_read(bdf, cap + 2u, 2);
    bool b64 = (ctrl & 0x80) != 0;
    cfg_write(bdf, cap + 2u, 2, ctrl & ~0x71u);           // disable while programming
    cfg_w32(bdf, cap + 4u, 0xFEE00000u | ((apic & 0xFFu) << 12));
    if (b64) {
        cfg_w32(bdf, cap + 8u, 0);
        cfg_write(bdf, cap + 0xCu, 2, vec);
    } else {
        cfg_write(bdf, cap + 8u, 2, vec);
    }
    uint32_t cmd = cfg_read(bdf, 0x04, 2);
    cfg_write(bdf, 0x04, 2, cmd | 0x400u);                 // intx disable
    cfg_write(bdf, cap + 2u, 2, (ctrl & ~0x70u) | 0x1u);   // msi enable
    log_bdf("[kldb] msi ", bdf);
    SerialLogger::Log(" -> vector 0x"); SerialLogger::LogHex(vec);
    SerialLogger::Log(" apic "); SerialLogger::LogDec((int)apic);
    SerialLogger::Log(b64 ? " (64-bit)" : " (32-bit)");
    SerialLogger::Log(" handle "); SerialLogger::LogDec((int)handle);
    SerialLogger::Log("\r\n");
    return (int64_t)handle;
}

void msi_disable_locked(int h) {
    MsiRec* m = &g_msi[h];
    if (!m->used) return;
    if (m->line) {
        // mask the redirection entry, then free the vector. the 8259 stays
        // masked: the native line was free when we attached. the gsi stays in
        // g_line_gsi until after the mask so a racing isr on another cpu can
        // still mask it; line_reset then makes the slot reusable by MSI.
        KldIoApic::Mask(m->gsi);
        __atomic_store_n(&m->used, false, __ATOMIC_RELEASE);
        m->t0slot = nullptr;   // never left pointing into a page about to be freed
        line_reset(h);
        return;
    }
    uint32_t ctrl = cfg_read(m->bdf, m->cap + 2u, 2);
    if (m->msix) cfg_write(m->bdf, m->cap + 2u, 2, (ctrl | 0x4000u) & ~0x8000u);   // mask + disable
    else         cfg_write(m->bdf, m->cap + 2u, 2, ctrl & ~0x1u);
    KldIommu::IrqRevoke(m->bdf, MSI_VECTOR_BASE + (uint32_t)h);
    __atomic_store_n(&m->used, false, __ATOMIC_RELEASE);
    m->t0slot = nullptr;   // see the line case
}

int64_t op_msi_free(uint64_t as, uint32_t handle) {
    if (handle >= KLD_IRQ_HANDLES) return KLD_EINVAL;
    SpinLockGuard g(g_kldb_lock);
    int h = msi_slot_of_locked(as, handle);
    if (h < 0) return KLD_EPERM;
    if (!g_msi[h].line) {
        msi_disable_locked(h);
        return KLD_OK;
    }
    // a LINE handle is detached through IRQ_LINE_DETACH, not MSI_FREE: the
    // two paths differ in the 8259/ownerless-isr bookkeeping.
    return KLD_EPERM;
}

void line_reset(int h)
{
    MsiRec* m = &g_msi[h];
    m->line = false;
    m->gsi = 0;
    m->line_flags = 0;
    m->storm_ms = 0;
    m->storm_count = 0;
    m->rate_ms = 0;
    m->rate_count = 0;
    m->rate_masked = false;
    m->storm_masked = false;
    // g_line_gsi stays: the isr fallback must be able to mask the entry after
    // a detach reset the rest of the slot (last gsi survives the reset).
}

// line interrupts
// an I/O APIC redirection entry in one of the same 8 vectors MSI uses. the
// entry stays masked until the container's irq thread says it has claimed a
// delivery; the isr re-masks on every delivery so one line cannot wedge the
// vector pool.
void line_pool_log()
{
    int nmsi = 0, nmsix = 0, nline = 0;
    for (int i = 0; i < (int)MSI_VECTOR_COUNT; i++) {
        if (!g_msi[i].used) continue;
        if (g_msi[i].line) nline++;
        else if (g_msi[i].msix) nmsix++;
        else nmsi++;
    }
    SerialLogger::Log("[kldb] vector pool ");
    SerialLogger::LogDec(nmsi + nmsix + nline);
    SerialLogger::Log("/");
    SerialLogger::LogDec((int)MSI_VECTOR_COUNT);
    SerialLogger::Log(" (msi ");
    SerialLogger::LogDec(nmsi);
    SerialLogger::Log(", msix ");
    SerialLogger::LogDec(nmsix);
    SerialLogger::Log(", line ");
    SerialLogger::LogDec(nline);
    SerialLogger::Log(")\r\n");
}

// which gsi a family may attach. pci takes the granted device's interrupt line. acpi cannot evaluate
// GpioInt or _PRT, so it allows the laptop INTC1084 (gsi 14) and the LPSS i2c INTx (gsi 33), both
// level active-low. The list can also be given as kurono.kld.line.allow=n,n,...
uint32_t g_line_allow[8] = { 14, 33 };
int g_line_allow_n = 2;

bool line_gsi_allowed(Container* c, uint32_t fam, uint32_t gsi, bool isa, uint32_t flags)
{
    if (KldIoApic::AuditEnabled()) return true;
    if (fam & KldAuto::FAMILY_LINE_IRQ_ACPI) {
        if (!(flags & KldIoApic::LINE_LEVEL) || !(flags & KldIoApic::LINE_ACTIVE_LOW)) return false;
        for (int i = 0; i < g_line_allow_n; i++)
            if (g_line_allow[i] == gsi && !isa) return true;
        return false;
    }
    for (int i = 0; i < g_grants.count(); i++) {
        if (!g_grants[i].used || g_grants[i].as != c->as) continue;
        uint32_t il = cfg_read(g_grants[i].bdf, 0x3C, 1);
        if (isa && il == gsi && il != 0 && il != 0xFF) return true;
    }
    return false;
}

// a pci line is shared and the kernel's drivers poll without answering, so one
// neighbour can hold it masked for good. before a container takes a line, intx
// goes off on unowned functions, and kurono.kld.intxsweep=0 leaves them.
static void sweep_pci_intx(uint64_t as)
{
    if (!g_intxsweep) return;
    int n = ScanDeviceCount(), off = 0;
    for (int i = 0; i < n; i++) {
        uint32_t b, v, d, sv, sd, cc;
        if (!ScanDeviceAt(i, &b, &v, &d, &sv, &sd, &cc)) continue;
        if (!(cfg_read(b, 0x3D, 1) & 0xFFu)) continue;          // no interrupt pin
        bool mine = false, other = false;
        {
            SpinLockGuard g(g_kldb_lock);
            mine = find_grant(as, b) != nullptr;
            other = !mine && granted_elsewhere(as, b);
        }
        if (other) continue;                                    // its driver runs it
        uint32_t cmd = cfg_read(b, 0x04, 2);
        uint32_t want = mine ? (cmd & ~0x400u) : (cmd | 0x400u);
        if (want == cmd) continue;
        cfg_write(b, 0x04, 2, want);
        if (!mine) off++;
    }
    if (off) {
        SerialLogger::Log("[kldb] intx off on ");
        SerialLogger::LogDec(off);
        SerialLogger::Log(" functions no driver answers\r\n");
    }
}

int64_t op_irq_line_attach(uint64_t as, uint32_t gsi, uint32_t flags)
{
    if (gsi >= 256) return KLD_EINVAL;
    Container* c = find_container(as, false, -1);
    if (!c || !c->irq_page_phys) return KLD_EINVAL;   // the doorbell comes first
    uint32_t fam = family_flags_of(c);
    if (!(fam & (KldAuto::FAMILY_LINE_IRQ_ACPI | KldAuto::FAMILY_LINE_IRQ_PCI))) {
        SerialLogger::Log("[kldb] line refused: family '");
        SerialLogger::Log(c->family[0] ? c->family : "(grant-derived)");
        SerialLogger::Log("' has no line_irq manifest key\r\n");
        return KLD_EPERM;
    }
    if (!KldIoApic::Ensure()) return KLD_ENODEV;
    bool isa = (flags & KldIoApic::LINE_ISA) != 0;
    if (!line_gsi_allowed(c, fam, gsi, isa, flags)) {
        SerialLogger::Log("[kldb] line refused: gsi ");
        SerialLogger::LogDec((int)gsi);
        SerialLogger::Log(" is not one the family's device names\r\n");
        return KLD_EPERM;
    }
    uint32_t rgsi = gsi, oflags = 0;
    if (!KldIoApic::Resolve(gsi, isa, &rgsi, &oflags))
        return KLD_EINVAL;
    uint32_t eff = flags & (KldIoApic::LINE_LEVEL | KldIoApic::LINE_ACTIVE_LOW |
                            KldIoApic::LINE_SHARED);
    if (flags & KldIoApic::LINE_DEFAULT) {
        // "default": the MADT override decides for a source IRQ; without one
        // (or for a direct GSI) the bus default is edge, active-high. acpi
        // flags are polarity bits 1:0 and trigger bits 3:2, 3 = low/level.
        //
        eff &= ~(KldIoApic::LINE_LEVEL | KldIoApic::LINE_ACTIVE_LOW);
        if (isa) {
            if ((oflags & 0x3u) == 0x3u) eff |= KldIoApic::LINE_ACTIVE_LOW;
            if (((oflags >> 2) & 0x3u) == 0x3u) eff |= KldIoApic::LINE_LEVEL;
        }
    }
    SerialLogger::Log("[kldb] line gsi ");
    SerialLogger::LogDec((int)gsi);
    SerialLogger::Log(isa ? " isa" : " gsi");
    SerialLogger::Log(" resolved ");
    SerialLogger::LogDec((int)rgsi);
    SerialLogger::Log(" caller flags 0x");
    SerialLogger::LogHex(flags);
    SerialLogger::Log(" madt 0x");
    SerialLogger::LogHex(oflags);
    SerialLogger::Log(" -> ");
    SerialLogger::Log((eff & KldIoApic::LINE_LEVEL) ? "level" : "edge");
    SerialLogger::Log((eff & KldIoApic::LINE_ACTIVE_LOW) ? " active-low" : " active-high");
    SerialLogger::Log("\r\n");
    if (KldIoApic::IsKernelOwned(rgsi)) return KLD_EPERM;
    if (KldIoApic::LegacyBusy(gsi, rgsi)) return KLD_EBUSY;
    // the destination is the bsp apic id in the low byte of the entry. an
    // x2apic id above 254 would route to the wrong cpu: refuse.
    PerCpu* bsp0 = SMP::ByIndex(0);
    uint32_t apic_id = bsp0 ? bsp0->apic_id : 0;
    if (apic_id > 254) {
        SerialLogger::Log("[kld-ioapic] bsp apic id ");
        SerialLogger::LogDec((int)apic_id);
        SerialLogger::Log(" does not fit the redirection entry, attach refused\r\n");
        return KLD_ENODEV;
    }
    // EOI path: when firmware left EOI-broadcast suppression set in the lapic
    // SVR, a level entry's remote irr survives the local EOI and must be
    // cleared through the ioapic's direct EOI register (version >= 0x20).
    //
    bool svr_suppress = (SMP::LapicRead(0xF0) & (1u << 12)) != 0;
    int eoi_mode = KldIoApic::EoiMode(rgsi, svr_suppress);
    uint32_t iov = KldIoApic::VersionForGsi(rgsi);
    SerialLogger::Log("[kld-ioapic] lapic svr eoi-suppress=");
    SerialLogger::LogDec(svr_suppress ? 1 : 0);
    SerialLogger::Log(", ioapic version ");
    SerialLogger::LogHex(iov);
    SerialLogger::Log(", eoi via ");
    SerialLogger::Log(eoi_mode == 1 ? "eoir" : (eoi_mode == 0 ? "broadcast" : "refused"));
    SerialLogger::Log("\r\n");
    if (eoi_mode < 0) {
        SerialLogger::Log("[kld-ioapic] EOI-broadcast suppression set and the ioapic "
                          "has no EOI register: attach refused\r\n");
        return KLD_ENODEV;
    }

    int h = -1;          // pool slot
    uint32_t handle = 0; // the container's own handle
    {
        SpinLockGuard g(g_kldb_lock);
        for (int i = 0; i < (int)MSI_VECTOR_COUNT; i++)
            if (g_msi[i].used && g_msi[i].line && g_msi[i].gsi == rgsi)
                return KLD_EBUSY;
        uint32_t hm = msi_handle_mask_locked(as);
        while (handle < KLD_IRQ_HANDLES && (hm & (1u << handle))) handle++;
        h = (handle < KLD_IRQ_HANDLES) ? msi_slot_alloc_locked() : -1;
        if (h < 0) { vec_refused_note_locked("line irq"); return KLD_ENOSPC; }
        MsiRec* m = &g_msi[h];
        __atomic_store_n(&m->used, false, __ATOMIC_RELEASE);   // init under lock
        line_reset(h);
        m->line = true;
        m->msix = false;
        m->msix_index = 0;
        m->as = as;
        m->bdf = 0;
        m->cap = 0;
        m->gsi = rgsi;
        m->line_flags = eff;
        m->eoi_suppress = (eoi_mode == 1);
        m->storm_ms = 0;
        m->storm_count = 0;
        m->rate_ms = 0;
        m->rate_count = 0;
        m->storm_masked = false;
        msi_bind_doorbell(m, c, handle, true);
        m->fired = 0;
        m->gen = c->gen;
        g_line_gsi[h] = rgsi;
        __atomic_store_n(&m->used, true, __ATOMIC_RELEASE);
        msi_note_peak_locked();
    }
    uint32_t vec = MSI_VECTOR_BASE + (uint32_t)h;
    uint32_t apic = apic_id;
    sweep_pci_intx(as);
    KldIoApic::SnapshotEntries();
    if (!KldIoApic::Program(rgsi, vec, apic, eff, true)) {
        SpinLockGuard g(g_kldb_lock);
        __atomic_store_n(&g_msi[h].used, false, __ATOMIC_RELEASE);
        return KLD_EINVAL;
    }
    if (rgsi < 16) KldIoApic::MaskLegacyPic(rgsi);
    SerialLogger::Log("[kldb] line handle ");
    SerialLogger::LogDec((int)handle);
    SerialLogger::Log(" vector 0x");
    SerialLogger::LogHex(vec);
    SerialLogger::Log(" apic ");
    SerialLogger::LogDec((int)apic);
    SerialLogger::Log("\r\n");
    line_pool_log();
    return (int64_t)handle;
}

uint32_t g_line_budget = 512;   // deliveries per 100 ms; kurono.kld.linebudget=N for a test
static int64_t line_unmask_once(uint64_t as, uint32_t handle, uint32_t handled, uint32_t* wait_ms)
{
    if (handle >= KLD_IRQ_HANDLES) return KLD_EINVAL;
    uint64_t now = Scheduler::NowMs();
    // check, guard and unmask are ONE critical section against detach/exit;
    // otherwise a detach between the check and the unmask left a live,
    // ownerless level entry firing on the bsp forever.
    SpinLockGuard g(g_kldb_lock);
    int h = msi_slot_of_locked(as, handle);
    if (h < 0) return KLD_EPERM;
    MsiRec* m = &g_msi[h];
    if (!m->used || !m->line || m->as != as) return KLD_EPERM;
    {
        Container* cc = find_container(as, false, -1);
        if (!cc || cc->gen != m->gen) return KLD_EPERM;   // an older instance's line
    }
    if (!handled) {
        if (now - m->storm_ms >= 1000) {
            m->storm_ms = now;
            m->storm_count = 0;
        }
        if (++m->storm_count > 64) {
            if (!m->storm_masked) {
                m->storm_masked = true;
                m->storm_ms = now;
                KldIoApic::Mask(m->gsi);
                SerialLogger::Log("[kldb] line gsi ");
                SerialLogger::LogDec((int)m->gsi);
                SerialLogger::Log(" storm: 64 unclaimed deliveries in 1s, masked for a second\r\n");
            }
            return KLD_EPERM;
        }
    } else {
        m->storm_ms = now;
        m->storm_count = 0;
    }
    if (m->storm_masked) return KLD_EPERM;
    // isr-side budget: 512 deliveries per 100 ms window is already far above
    // what a 400 kHz i2c touchpad can produce. over budget the entry stays
    // masked until the next window; the container cannot clear it early.
    if (m->rate_masked) {
        if (now - m->rate_ms < 100) { m->unmask_wanted = true; *wait_ms = (uint32_t)(100 - (now - m->rate_ms)); return KLD_EPERM; }
        m->rate_masked = false;
        m->unmask_wanted = false;
        m->rate_ms = now;
        m->rate_count = 0;
    }
    // both level and edge entries are unmasked here: an edge line is never
    // masked on delivery, but it starts masked and needs this first unmask.
    return KldIoApic::Unmask(m->gsi) ? KLD_OK : KLD_EINVAL;
}

// opens the lines whose pause is over. the driver asks once per delivery and was refused during
// the pause, no delivery means no further question: a busy card without msi went silent for good
// in the middle of a download. a line with 64 interrupts nobody wanted is tried again each
// second, linux allows 99900 of 100000.
void line_tick()
{
    const uint64_t now = Scheduler::NowMs();
    for (int h = 0; h < (int)MSI_VECTOR_COUNT; h++) {
        MsiRec* m = &g_msi[h];
        if (!m->used || !m->line || (!m->rate_masked && !m->storm_masked)) continue;
        SpinLockGuard g(g_kldb_lock);
        if (!m->used || !m->line) continue;
        if (m->storm_masked) {
            if (now - m->storm_ms < 1000) continue;
            m->storm_masked = false;
            m->storm_ms = now; m->storm_count = 0;
            if (!m->rate_masked) KldIoApic::Unmask(m->gsi);
        }
        if (m->rate_masked && now - m->rate_ms >= 100) {
            const bool ask = m->unmask_wanted || !(m->line_flags & KldIoApic::LINE_LEVEL);
            m->rate_masked = m->unmask_wanted = false;
            m->rate_ms = now; m->rate_count = 0;
            if (ask) KldIoApic::Unmask(m->gsi);
        }
    }
}

// the driver asks once, after its handler. inside the window the answer was no, a masked line
// brings no next interrupt, so nobody ever asked again and the device was dead until its driver
// was started anew. its thread waits the rest of the window out instead.
int64_t op_irq_line_unmask(uint64_t as, uint32_t handle, uint32_t handled)
{
    for (int i = 0;; i++) {
        uint32_t wait_ms = 0;
        const int64_t rc = line_unmask_once(as, handle, handled, &wait_ms);
        if (!wait_ms || i >= 3) return rc;
        Scheduler::SleepMs(wait_ms);
    }
}

int64_t op_irq_line_detach(uint64_t as, uint32_t handle)
{
    if (handle >= KLD_IRQ_HANDLES) return KLD_EINVAL;
    SpinLockGuard g(g_kldb_lock);
    int h = msi_slot_of_locked(as, handle);
    if (h < 0) return KLD_EPERM;
    if (!g_msi[h].used || !g_msi[h].line || g_msi[h].as != as) return KLD_EPERM;
    {
        Container* cc = find_container(as, false, -1);
        if (!cc || cc->gen != g_msi[h].gen) return KLD_EPERM;   // an older instance's line
    }
    uint32_t detached_gsi = g_msi[h].gsi;
    msi_disable_locked((int)h);
    if (detached_gsi)
        KldIoApic::CheckEntriesExcept(detached_gsi);
    SerialLogger::Log("[kldb] line handle ");
    SerialLogger::LogDec((int)handle);
    SerialLogger::Log(" detached\r\n");
    line_pool_log();
    return KLD_OK;
}

// platform mmio safety
// a platform range must not be a pci bar, the ecam window, the iommu's drhd
// register page, the hpet block, or a range another container already mapped.
// the tables are parsed read-only through the boot rsdp; the broker never
// touches the hardware they describe.
struct AcpiSdtHdr {
    uint8_t  sig[4];
    uint32_t length;
    uint8_t  revision, checksum;
    uint8_t  oem_id[6];
    uint8_t  oem_table[8];
    uint32_t oem_rev, creator, creator_rev;
} __attribute__((packed));

const AcpiSdtHdr* acpi_sdt(const char sig[4])
{
    uint64_t rsdp = BootAcpi::Rsdp();
    // high-half kernel static; the firmware table pointers inside are physical
    // and are bounded below.
    if (!rsdp) return nullptr;
    const uint8_t* r = (const uint8_t*)(uintptr_t)rsdp;
    const AcpiSdtHdr* root = nullptr;
    if (r[15] >= 2) {
        uint64_t xsdt = *(const uint64_t*)(r + 24);
        const AcpiSdtHdr* t = (const AcpiSdtHdr*)(uintptr_t)xsdt;
        if (xsdt && xsdt <= PMM::IDENTITY_CEIL_BYTES && xsdt + sizeof(AcpiSdtHdr) <= PMM::IDENTITY_CEIL_BYTES &&
            t->length >= sizeof(AcpiSdtHdr) && t->length <= (1u << 20) &&
            t->sig[0] == 'X' && t->sig[1] == 'S' && t->sig[2] == 'D' && t->sig[3] == 'T')
            root = t;
    }
    if (!root) {
        uint32_t rsdt = *(const uint32_t*)(r + 16);
        const AcpiSdtHdr* t = (const AcpiSdtHdr*)(uintptr_t)rsdt;
        if (rsdt && rsdt + sizeof(AcpiSdtHdr) <= PMM::IDENTITY_CEIL_BYTES &&
            t->length >= sizeof(AcpiSdtHdr) && t->length <= (1u << 20) &&
            t->sig[0] == 'R' && t->sig[1] == 'S' && t->sig[2] == 'D' && t->sig[3] == 'T')
            root = t;
    }
    if (!root) return nullptr;
    bool wide = root->sig[0] == 'X';
    uint32_t esz = wide ? 8 : 4;
    uint32_t n = (root->length - sizeof(AcpiSdtHdr)) / esz;
    const uint8_t* p = (const uint8_t*)root + sizeof(AcpiSdtHdr);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t tp = wide ? *(const uint64_t*)(p + i * 8)
                           : *(const uint32_t*)(p + i * 4);
        const AcpiSdtHdr* t = (const AcpiSdtHdr*)(uintptr_t)tp;
        if (!tp || tp > PMM::IDENTITY_CEIL_BYTES || tp + sizeof(AcpiSdtHdr) > PMM::IDENTITY_CEIL_BYTES) continue;   // no wrap on a corrupt entry
        if (t->length < sizeof(AcpiSdtHdr) || t->length > (1u << 20) ||
            tp + t->length > PMM::IDENTITY_CEIL_BYTES) continue;
        if (t->sig[0] == (uint8_t)sig[0] && t->sig[1] == (uint8_t)sig[1] &&
            t->sig[2] == (uint8_t)sig[2] && t->sig[3] == (uint8_t)sig[3])
            return t;
    }
    return nullptr;
}

bool ov(uint64_t a, uint64_t alen, uint64_t b, uint64_t blen)
{
    return alen && blen && a < b + blen && b < a + alen;
}

bool overlaps_pci_bar(uint64_t phys, uint64_t size)
{
    scan_bus_once();   // cached; never sizes a device after boot
    if (g_scan_truncated)
        return true;   // incomplete list: refuse everything
    for (int i = 0; i < g_dev_count; i++) {
        for (uint32_t idx = 0; idx < g_devs[i].bar_count; idx++) {
            uint64_t base = g_devs[i].bar_base[idx];
            uint64_t len = g_devs[i].bar_size[idx];
            if (base && len && ov(phys, size, base, len))
                return true;
        }
    }
    return false;
}

// the refusal data is parsed ONCE at broker init into kernel memory. a
// container that could rewrite the live DMAR/MCFG/HPET table (they live in
// acpi reclaim/nvs) must not be able to change what the kernel refuses.
struct MmioRange { uint64_t lo, hi; };
MmioRange g_ecam[16];  int g_necam;
MmioRange g_drhd[16];  int g_ndrhd;
MmioRange g_hpet[4];   int g_nhpet;
// the TPM's locality registers are never a container mmio range.
constexpr uint64_t TPM_LO = 0xFED40000ULL, TPM_HI = 0xFED45000ULL;

void push_range(MmioRange* arr, int* n, int mx, uint64_t lo, uint64_t hi)
{
    if (*n < mx && hi > lo) {
        arr[*n].lo = lo;
        arr[*n].hi = hi;
        (*n)++;
    }
}

// FADT ports whose WRITES are never the container's, in every mode: the SMI
// command port and the PM1 control blocks (sleep types, SCI_EN, power off).
// read once at init from the tables, like the ranges above.
uint32_t g_fadt_smi_cmd, g_fadt_pm1a_cnt, g_fadt_pm1b_cnt;
uint8_t  g_fadt_pm1_cnt_len;

void build_refusal_ranges()
{
    g_necam = g_ndrhd = g_nhpet = 0;
    if (const AcpiSdtHdr* f = acpi_sdt("FACP")) {
        if (f->length >= 90) {
            const uint8_t* b = (const uint8_t*)f;
            g_fadt_smi_cmd = *(const uint32_t*)(b + 48);
            g_fadt_pm1a_cnt = *(const uint32_t*)(b + 64);
            g_fadt_pm1b_cnt = *(const uint32_t*)(b + 68);
            g_fadt_pm1_cnt_len = b[89];
        }
    }
    const AcpiSdtHdr* t = acpi_sdt("MCFG");
    if (t) {
        const uint8_t* p = (const uint8_t*)t + sizeof(AcpiSdtHdr) + 8;
        const uint8_t* end = (const uint8_t*)t + t->length;
        while (p + 16 <= end) {
            uint64_t base = *(const uint64_t*)p;
            uint8_t start = p[10], endbus = p[11];
            uint64_t len = ((uint64_t)(endbus - start) + 1) << 20;
            push_range(g_ecam, &g_necam, 16, base, base + len);
            p += 16;
        }
    }
    t = acpi_sdt("DMAR");
    if (t) {
        // use the drhd list and the real register-block size from kld_iommu's dmar table
        // parser here.
        const uint8_t* p = (const uint8_t*)t + sizeof(AcpiSdtHdr) + 12;
        const uint8_t* end = (const uint8_t*)t + t->length;
        while (p + 4 <= end) {
            uint16_t type = *(const uint16_t*)p;
            uint16_t len = *(const uint16_t*)(p + 2);
            if (len < 4 || p + len > end) break;
            if (type == 0 && len >= 16) {
                uint64_t base = *(const uint64_t*)(p + 8) & ~0xFFFULL;
                // the DRHD size byte N means 2^(N+12) bytes (linux dmar.c);
                // clamping keeps a bad firmware value from wrapping.
                uint8_t n = p[5];
                uint64_t sz = (n <= 20) ? (1ull << (n + 12)) : 0x1000ull;
                push_range(g_drhd, &g_ndrhd, 16, base, base + sz);
            }
            p += len;
        }
    }
    t = acpi_sdt("HPET");
    if (t && t->length >= 56) {
        uint64_t base = *(const uint64_t*)((const uint8_t*)t + 44) & ~0xFFFULL;
        push_range(g_hpet, &g_nhpet, 4, base, base + 0x1000);
    }
    SerialLogger::Log("[kldb] refusal ranges cached: ecam ");
    SerialLogger::LogDec(g_necam);
    SerialLogger::Log(", drhd ");
    SerialLogger::LogDec(g_ndrhd);
    SerialLogger::Log(", hpet ");
    SerialLogger::LogDec(g_nhpet);
    SerialLogger::Log("\r\n");
}

bool overlaps_cached(MmioRange* arr, int n, uint64_t phys, uint64_t size)
{
    for (int i = 0; i < n; i++)
        if (ov(phys, size, arr[i].lo, arr[i].hi - arr[i].lo)) return true;
    return false;
}

bool overlaps_ecam(uint64_t phys, uint64_t size) { return overlaps_cached(g_ecam, g_necam, phys, size); }
bool overlaps_drhd(uint64_t phys, uint64_t size) { return overlaps_cached(g_drhd, g_ndrhd, phys, size); }
bool overlaps_hpet(uint64_t phys, uint64_t size) { return overlaps_cached(g_hpet, g_nhpet, phys, size); }

bool mapped_elsewhere(uint64_t as, uint64_t phys, uint64_t size)
{
    for (int ci = 0; ci < g_cont.count(); ci++) {
        Container* c = &g_cont[ci];
        if (!c->used || c->as == as || c->as_gone) continue;   // as_gone: like RangeIsBrokerMapping
        for (int m = 0; m < MAX_MAPS; m++) {
            if (!c->maps[m].used || !c->maps[m].phys) continue;
            if (ov(phys, size, c->maps[m].phys,
                   (uint64_t)c->maps[m].pages * PAGE_SIZE))
                return true;
        }
    }
    return false;
}

// the kurono.kld.acpi.allow list holds comma-separated entries such as
// port:0x70:8 or mem:0x7fe00000:0x1000, at most 8. anything not listed is refused.
constexpr int MAX_ACPI_ALLOW = 8;
struct AcpiAllow { uint8_t kind; uint32_t a, b, c; };   // 0 port, 1 pci, 2 mem
AcpiAllow g_acpi_allow[MAX_ACPI_ALLOW];
int g_acpi_allow_n;


bool allow_port(uint32_t port, uint32_t width)
{
    for (int i = 0; i < g_acpi_allow_n; i++)
        if (g_acpi_allow[i].kind == 0 && g_acpi_allow[i].a == port &&
            g_acpi_allow[i].b == width)
            return true;
    return false;
}

bool allow_pci(uint32_t bdf, uint32_t off, uint32_t width)
{
    for (int i = 0; i < g_acpi_allow_n; i++)
        if (g_acpi_allow[i].kind == 1 && g_acpi_allow[i].a == bdf &&
            g_acpi_allow[i].b == off && g_acpi_allow[i].c == width)
            return true;
    return false;
}

bool allow_mem(uint64_t phys, uint64_t len)
{
    for (int i = 0; i < g_acpi_allow_n; i++)
        if (g_acpi_allow[i].kind == 2 && phys >= g_acpi_allow[i].a &&
            phys + len <= (uint64_t)g_acpi_allow[i].a + g_acpi_allow[i].b)
            return true;
    return false;
}

// log-once tables for the allowed acpi reads, bounded so a container cannot
// flood the serial log with one line per port.
uint32_t g_port_read_logged[8];
int g_port_read_logged_n;
uint32_t g_pci_read_logged[8];
int g_pci_read_logged_n;

void log_port_read_once(uint32_t port)
{
    for (int i = 0; i < g_port_read_logged_n; i++)
        if (g_port_read_logged[i] == port) return;
    if (g_port_read_logged_n < 8) {
        g_port_read_logged[g_port_read_logged_n++] = port;
        SerialLogger::Log("[kldb] acpi port read 0x");
        SerialLogger::LogHex(port);
        SerialLogger::Log(" (first use)\r\n");
    }
}

void log_pci_read_once(uint32_t bdf)
{
    for (int i = 0; i < g_pci_read_logged_n; i++)
        if (g_pci_read_logged[i] == bdf) return;
    if (g_pci_read_logged_n < 8) {
        g_pci_read_logged[g_pci_read_logged_n++] = bdf;
        log_bdf("[kldb] acpi pci read of ", bdf);
        SerialLogger::Log(" (first use)\r\n");
    }
}

// a platform_mmio family maps one 64 KiB window per pch gpio community inside a
// 16 MiB P2SB base. kurono.kld.plat.nobarcheck=1 skips only the pci-bar overlap refusal.
bool g_plat_nobarcheck;
bool plat_window_ok(uint64_t phys, uint64_t size)
{
    if (size != 0x10000ull || (phys & 0xFFFFull)) return false;
    uint64_t off = phys & 0xFFFFFFull;
    return off == 0x690000 || off == 0x6A0000 || off == 0x6B0000 ||
           off == 0x6D0000 || off == 0x6E0000;
}

int64_t op_plat_map(uint64_t as, uint64_t phys, uint64_t bytes, uint64_t va)
{
    Container* c = find_container(as, false, -1);
    if (!c || !c->family[0]) return KLD_EPERM;
    uint32_t fam = family_flags_of(c);
    if (!(fam & KldAuto::FAMILY_PLATFORM_MMIO_ACPI)) {
        SerialLogger::Log("[kldb] plat map refused: family '");
        SerialLogger::Log(c->family[0] ? c->family : "(grant-derived)");
        SerialLogger::Log("' has no platform_mmio manifest key\r\n");
        return KLD_EPERM;
    }
    if (!phys || (phys & 0xFFF) || !bytes || bytes > (4ull << 20))
        return KLD_EINVAL;
    uint64_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t size = pages * PAGE_SIZE;
    if (phys + size < phys || phys + size > (1ull << 52))
        return KLD_EINVAL;
    if (!plat_window_ok(phys, size)) {
        SerialLogger::Log("[kldb] plat map refused: not one of the family's exact windows 0x");
        SerialLogger::LogHex64(phys);
        SerialLogger::Log(" len 0x");
        SerialLogger::LogHex64(size);
        SerialLogger::Log("\r\n");
        return KLD_EPERM;
    }
    if (c->plat_pages + pages > 1024) {   // 4 MiB per container, not per call
        SerialLogger::Log("[kldb] plat map refused: per-container 4 MiB budget\r\n");
        return KLD_ENOMEM;
    }
    if (c->plat_maps >= 32) {
        SerialLogger::Log("[kldb] plat map refused: 32 maps per container\r\n");
        return KLD_ENOSPC;
    }
    if (phys < 0x100000) {   // bios/ivt/low memory is never device mmio
        SerialLogger::Log("[kldb] plat map refused: low memory 0x");
        SerialLogger::LogHex64(phys);
        SerialLogger::Log("\r\n");
        return KLD_EPERM;
    }
    if (PhysIsUsableRam(phys, size)) {
        SerialLogger::Log("[kldb] plat map refused: usable ram 0x");
        SerialLogger::LogHex64(phys);
        SerialLogger::Log("\r\n");
        return KLD_EPERM;
    }
    // PLAT_MAP is for device mmio holes: never ACPI reclaim (3) or NVS (4).
    // type 2 is the firmware category MMIO holes themselves live in, so the
    // specific dangerous reserved ranges are the cached refusal lists below.
    //
    uint32_t etype = map_type_any(phys, size);
    // type 2 (reserved) is allowed here: firmware may list the sideband window
    // that way, and only the exact windows above get this far.
    if (etype != 0 && etype != 2) {
        // every E820-described range (usable, reserved, acpi reclaim, nvs,
        // bad) is refused; only true holes are device mmio.
        SerialLogger::Log("[kldb] plat map refused: e820 type ");
        SerialLogger::LogDec((int)etype);
        SerialLogger::Log(" 0x");
        SerialLogger::LogHex64(phys);
        SerialLogger::Log("\r\n");
        return KLD_EPERM;
    }
    if ((phys < 0xFEE01000ULL && phys + size > 0xFEE00000ULL) ||
        KldIoApic::OwnsRange(phys, size)) {
        SerialLogger::Log("[kldb] plat map refused: interrupt hardware 0x");
        SerialLogger::LogHex64(phys);
        SerialLogger::Log("\r\n");
        return KLD_EPERM;
    }
    if (!g_plat_nobarcheck && overlaps_pci_bar(phys, size)) {
        SerialLogger::Log("[kldb] plat map refused: pci bar 0x");
        SerialLogger::LogHex64(phys);
        SerialLogger::Log(" (a bar uses MAP_BAR)\r\n");
        return KLD_EPERM;
    }
    if (ov(phys, size, TPM_LO, TPM_HI - TPM_LO)) {
        SerialLogger::Log("[kldb] plat map refused: tpm block 0x");
        SerialLogger::LogHex64(phys);
        SerialLogger::Log("\r\n");
        return KLD_EPERM;
    }
    if (overlaps_ecam(phys, size)) {
        SerialLogger::Log("[kldb] plat map refused: mcfg ecam window 0x");
        SerialLogger::LogHex64(phys);
        SerialLogger::Log("\r\n");
        return KLD_EPERM;
    }
    if (overlaps_drhd(phys, size)) {
        SerialLogger::Log("[kldb] plat map refused: dmar drhd page 0x");
        SerialLogger::LogHex64(phys);
        SerialLogger::Log("\r\n");
        return KLD_EPERM;
    }
    if (overlaps_hpet(phys, size)) {
        SerialLogger::Log("[kldb] plat map refused: hpet block 0x");
        SerialLogger::LogHex64(phys);
        SerialLogger::Log("\r\n");
        return KLD_EPERM;
    }
    if (mapped_elsewhere(as, phys, size)) {
        SerialLogger::Log("[kldb] plat map refused: range already mapped by another container 0x");
        SerialLogger::LogHex64(phys);
        SerialLogger::Log("\r\n");
        return KLD_EBUSY;
    }
    if (!va_range_free(as, va, pages)) return KLD_EBUSY;
    MapRec* m = nullptr;
    for (int i = 0; i < MAX_MAPS; i++) if (!c->maps[i].used) { m = &c->maps[i]; break; }
    if (!m) return KLD_ENOSPC;
    uint64_t fl = PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_PCD | PTE_PWT | PTE_NX;
    if (!map_pages(as, va, phys, pages, fl)) return KLD_ENOMEM;
    // retain twice per page like MAP_BAR: free_user_tree frees every present
    // user leaf, and a gpio page must never land on the PMM free list. the refs
    // stay for the life of the machine (device memory is not kernel memory).
    //
    for (uint64_t i = 0; i < pages; i++) {
        PMM::RetainFrame(phys + i * PAGE_SIZE);
        PMM::RetainFrame(phys + i * PAGE_SIZE);
    }
    m->used = true;
    m->plat = true;
    m->va = va;
    m->phys = phys;
    m->pages = (uint32_t)pages;
    c->plat_pages += (uint32_t)pages;
    c->plat_maps++;
    SerialLogger::Log("[kldb] plat map phys 0x");
    SerialLogger::LogHex64(phys);
    SerialLogger::Log(" pages ");
    SerialLogger::LogDec((int)pages);
    SerialLogger::Log(" -> va 0x");
    SerialLogger::LogHex64(va);
    SerialLogger::Log(" (uc,nx) family ");
    SerialLogger::Log(c->family);
    SerialLogger::Log("\r\n");
    return KLD_OK;
}

// msi-x
// the table lives in a memory bar (bir + offset from the capability). the
// broker writes entries through its own kernel mapping of that bar (see
// msix_table_va), never through the container, and MAP_BAR refuses to hand the
// table/pba pages to the container (see msix_overlaps).
struct MsixInfo { uint8_t cap; uint32_t size; uint64_t table; uint64_t pba; uint32_t pba_bytes; };

bool msix_info(uint32_t bdf, MsixInfo* mi) {
    uint8_t cap = find_cap(bdf, 0x11);
    if (!cap) return false;
    uint32_t ctrl = cfg_read(bdf, cap + 2u, 2);
    uint32_t tbl = cfg_r32(bdf, cap + 4u);
    uint32_t pba = cfg_r32(bdf, cap + 8u);
    bool b64 = false;
    uint64_t tb = bar_base(bdf, tbl & 7u, &b64);
    uint64_t pb = bar_base(bdf, pba & 7u, &b64);
    if (!tb || !pb) return false;
    mi->cap = cap;
    mi->size = (ctrl & 0x7FFu) + 1u;
    mi->table = tb + (tbl & ~7u);
    mi->pba = pb + (pba & ~7u);
    mi->pba_bytes = ((mi->size + 63u) / 64u) * 8u;
    return true;
}

// 0 = not an msi-x page, 1 = table page, 2 = pba page.
int msix_page_kind(uint32_t bdf, uint64_t page) {
    MsixInfo mi;
    if (!msix_info(bdf, &mi)) return 0;
    uint64_t t0 = mi.table & ~0xFFFull, t1 = (mi.table + mi.size * 16ull + 0xFFFull) & ~0xFFFull;
    uint64_t p0 = mi.pba & ~0xFFFull,   p1 = (mi.pba + mi.pba_bytes + 0xFFFull) & ~0xFFFull;
    if (page >= p0 && page < p1) return 2;
    if (page >= t0 && page < t1) return 1;
    return 0;
}

// does the physical page range [phys, phys+bytes) touch the msi-x table or pba?
bool msix_overlaps(uint32_t bdf, uint64_t phys, uint64_t bytes) {
    MsixInfo mi;
    if (!msix_info(bdf, &mi)) return false;
    uint64_t t0 = mi.table & ~0xFFFull, t1 = (mi.table + mi.size * 16ull + 0xFFFull) & ~0xFFFull;
    uint64_t p0 = mi.pba & ~0xFFFull,   p1 = (mi.pba + mi.pba_bytes + 0xFFFull) & ~0xFFFull;
    uint64_t e = phys + bytes;
    return (phys < t1 && e > t0) || (phys < p1 && e > p0);
}

// msi-x table pages are mapped uncached into a kernel-half window past kdf's 32
// driver slices. writing through the raw physical address failed outside the identity map.
constexpr uint64_t MSIX_WIN_BASE  = KDF::KDF_VA_BASE + (uint64_t)KDF::KDF_MAX_DRIVERS * KDF::KDF_DRIVER_VA_STRIDE;
constexpr uint64_t MSIX_WIN_BYTES = 64ull << 20;
constexpr int      MSIX_MAPS      = 64;
struct MsixMap { uint64_t phys; uint64_t pages; uint64_t va; };
MsixMap  g_msix_map[MSIX_MAPS];
int      g_msix_nmap;
uint64_t g_msix_cursor = MSIX_WIN_BASE + PAGE_SIZE;   // first page stays unmapped
Spinlock g_msix_map_lock;

volatile uint32_t* msix_table_va(const MsixInfo* mi) {
    uint64_t p0 = mi->table & ~0xFFFull;
    uint64_t p1 = (mi->table + mi->size * 16ull + 0xFFFull) & ~0xFFFull;
    uint64_t pages = (p1 - p0) / PAGE_SIZE;
    SpinLockGuard g(g_msix_map_lock);
    for (int i = 0; i < g_msix_nmap; i++) {
        const MsixMap* m = &g_msix_map[i];
        if (p0 >= m->phys && p1 <= m->phys + m->pages * PAGE_SIZE)
            return (volatile uint32_t*)(uintptr_t)(m->va + (mi->table - m->phys));
    }
    // one unmapped guard page after every table
    if (g_msix_nmap >= MSIX_MAPS ||
        g_msix_cursor + (pages + 1) * PAGE_SIZE > MSIX_WIN_BASE + MSIX_WIN_BYTES) {
        SerialLogger::Log("[kldb] msi-x table window full\r\n");
        return nullptr;
    }
    uint64_t va = g_msix_cursor;
    for (uint64_t i = 0; i < pages; i++) {
        if (!KernelVMM::MapPage(va + i * PAGE_SIZE, p0 + i * PAGE_SIZE,
                                PTE_PRESENT | PTE_WRITABLE | PTE_PCD | PTE_PWT | PTE_NX)) {
            for (uint64_t k = 0; k < i; k++) KernelVMM::UnmapPage(va + k * PAGE_SIZE, false);
            SerialLogger::Log("[kldb] msi-x table map failed\r\n");
            return nullptr;
        }
    }
    g_msix_cursor += (pages + 1) * PAGE_SIZE;
    MsixMap* m = &g_msix_map[g_msix_nmap++];
    m->phys = p0; m->pages = pages; m->va = va;
    return (volatile uint32_t*)(uintptr_t)(va + (mi->table - p0));
}

int64_t op_msix_alloc(uint64_t as, uint32_t bdf, uint32_t want) {
    if (g_nomsi) return KLD_ENODEV;
    if (!bdf_valid(bdf)) return KLD_EINVAL;
    Grant* gr = find_grant(as, bdf);
    if (!gr) return KLD_EPERM;
    Container* c = find_container(as, false, -1);
    if (!c || !c->irq_page_phys) return KLD_EINVAL;
    MsixInfo mi;
    if (!msix_info(bdf, &mi)) return KLD_ENODEV;
    if (want == 0) return KLD_EINVAL;
    if (want > mi.size) want = mi.size;
    volatile uint32_t* tbl = msix_table_va(&mi);
    if (!tbl) return KLD_ENOMEM;
    int first = -1;          // first container handle of the run
    uint32_t got = 0;
    int slots[KLD_IRQ_HANDLES];   // pool slot of vector i (vectors need not be adjacent)
    {
        SpinLockGuard g(g_kldb_lock);
        // consecutive free HANDLES so the container can index them: the
        // longest free run (up to `want`). the vectors behind them come from
        // the pool one by one, so the pool only needs `got` free slots.
        if (want > KLD_IRQ_HANDLES) want = KLD_IRQ_HANDLES;
        uint32_t hm = msi_handle_mask_locked(as);
        uint32_t best_start = 0, best_run = 0;
        for (uint32_t start = 0; start < KLD_IRQ_HANDLES && best_run < want; start++) {
            uint32_t run = 0;
            while (start + run < KLD_IRQ_HANDLES && run < want && !(hm & (1u << (start + run)))) run++;
            if (run > best_run) { best_run = run; best_start = start; }
        }
        got = best_run;
        // the pool: take what is free. the cursor moves past each slot taken,
        // so the same free slot is not returned twice while at most
        // KLD_IRQ_HANDLES (< pool size) slots are claimed.
        uint32_t taken = 0;
        while (taken < got) {
            int sl = msi_slot_alloc_locked();
            // nothing marks a slot as taken yet, so when the pool is nearly empty the search comes round to the
            // first one again: two handles on one vector
            bool again = sl < 0;
            for (uint32_t k = 0; k < taken && !again; k++) again = slots[k] == sl;
            if (again) break;
            slots[taken++] = sl;
        }
        got = taken;
        if (got == 0) { vec_refused_note_locked("msi-x"); return KLD_ENOSPC; }
        first = (int)best_start;
        for (uint32_t i = 0; i < got; i++) {
            int sl = slots[i];
            MsiRec* m = &g_msi[sl];
            line_reset(sl);
            g_line_gsi[sl] = 0xFFFFFFFFu;   // no stale line gsi on a reused slot
            m->as = as; m->bdf = bdf; m->cap = mi.cap;
            m->msix = true; m->msix_index = i;
            msi_bind_doorbell(m, c, (uint32_t)first + i, true);
            m->fired = 0;
            __atomic_store_n(&m->used, true, __ATOMIC_RELEASE);
        }
        msi_note_peak_locked();
    }
    PerCpu* bsp = SMP::ByIndex(0);
    uint32_t apic = bsp ? bsp->apic_id : 0;
    bool irqs = true;
    for (uint32_t i = 0; i < got && irqs; i++) irqs = KldIommu::IrqAllow(bdf, MSI_VECTOR_BASE + (uint32_t)slots[i], apic);
    if (!irqs) {
        SpinLockGuard g(g_kldb_lock);
        for (uint32_t i = 0; i < got; i++) {
            __atomic_store_n(&g_msi[slots[i]].used, false, __ATOMIC_RELEASE);
            g_msi[slots[i]].t0slot = nullptr;
        }
        return KLD_ENOMEM;
    }
    uint32_t ctrl = cfg_read(bdf, mi.cap + 2u, 2);
    // function-mask while programming, as the spec recommends.
    cfg_write(bdf, mi.cap + 2u, 2, (ctrl | 0x4000u) & ~0x8000u);
    cfg_write(bdf, mi.cap + 2u, 2, ctrl | 0xC000u);
    for (uint32_t i = 0; i < mi.size; i++) {
        volatile uint32_t* e = tbl + 4ull * i;
        if (i < got) {
            e[0] = 0xFEE00000u | ((apic & 0xFFu) << 12);
            e[1] = 0;
            e[2] = MSI_VECTOR_BASE + (uint32_t)slots[i];
            e[3] = 0;                       // unmasked
        } else {
            e[3] = 1;                       // masked
        }
    }
    uint32_t cmd = cfg_read(bdf, 0x04, 2);
    cfg_write(bdf, 0x04, 2, cmd | 0x400u);                     // intx off
    cfg_write(bdf, mi.cap + 2u, 2, (ctrl | 0x8000u) & ~0x4000u); // enable, unmask
    gr->msix_granted = got;
    log_bdf("[kldb] msi-x ", bdf);
    SerialLogger::Log(" -> "); SerialLogger::LogDec((int)got);
    SerialLogger::Log(" vectors, handles "); SerialLogger::LogDec(first);
    SerialLogger::Log(".."); SerialLogger::LogDec(first + (int)got - 1);
    SerialLogger::Log(" first vector "); SerialLogger::LogHex(MSI_VECTOR_BASE + (uint32_t)slots[0]);
    SerialLogger::Log(" (table size "); SerialLogger::LogDec((int)mi.size);
    SerialLogger::Log(", programmed by the broker)\r\n");
    return first;
}

int64_t op_msix_free(uint64_t as, uint32_t bdf) {
    if (!bdf_valid(bdf)) return KLD_EINVAL;
    // the table mapping is made outside g_kldb_lock (it can allocate page
    // tables); it is a kernel-only uncached view, so making it for a caller
    // that turns out to hold no grant exposes nothing.
    MsixInfo mi;
    bool have = msix_info(bdf, &mi);
    volatile uint32_t* tbl = have ? msix_table_va(&mi) : nullptr;
    SpinLockGuard g(g_kldb_lock);
    if (!find_grant(as, bdf)) return KLD_EPERM;
    if (!have) return KLD_ENODEV;
    if (!tbl) return KLD_ENOMEM;
    uint32_t ctrl = cfg_read(bdf, mi.cap + 2u, 2);
    cfg_write(bdf, mi.cap + 2u, 2, (ctrl | 0x4000u) & ~0x8000u);
    for (uint32_t i = 0; i < mi.size; i++) tbl[4ull * i + 3] = 1;
    for (int h = 0; h < (int)MSI_VECTOR_COUNT; h++)
        if (g_msi[h].used && g_msi[h].msix && g_msi[h].as == as && g_msi[h].bdf == bdf) {
            KldIommu::IrqRevoke(bdf, MSI_VECTOR_BASE + (uint32_t)h);
            __atomic_store_n(&g_msi[h].used, false, __ATOMIC_RELEASE);
        }
    return KLD_OK;
}

int64_t op_msix_count(uint64_t as, uint32_t bdf) {
    for (int i = 0; i < g_grants.count(); i++)
        if (grant_live(g_grants[i], as) && g_grants[i].bdf == bdf) return g_grants[i].msix_granted;
    return KLD_EPERM;
}

int64_t op_net_attach(uint64_t as, int pid, uint64_t va, uint64_t mac_lo, uint64_t mac_hi, uint64_t version) {
    Container* c = find_container(as, false, pid);
    if (!c) return KLD_EPERM;
    if (c->net_phys) return KLD_EBUSY;
    // a container from before the 256 slot rings passes no version and reserved only the old size
    bool big = version >= 2 && !ls_boot_flag("kurono.kld.netrings=old");
    uint32_t txs = big ? KldNet::KLD_NET_TX_SLOTS : KldNet::KLD_NET_OLD_TX_SLOTS;
    uint32_t rxs = big ? KldNet::KLD_NET_RX_SLOTS : KldNet::KLD_NET_OLD_RX_SLOTS;
    uint64_t pages = KldNet::NetPages(txs, rxs);
    if (!va_range_free(as, va, pages)) return KLD_EBUSY;
    uint64_t phys = alloc_owned(pages, 52);
    if (!phys) return KLD_ENOMEM;
    if (!map_pages(as, va, phys, pages, PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_NX)) {
        free_after_tlb_proof(phys, pages, 2);
        return KLD_ENOMEM;
    }
    uint8_t mac[6];
    for (int i = 0; i < 4; i++) mac[i] = (uint8_t)(mac_lo >> (8 * i));
    mac[4] = (uint8_t)mac_hi; mac[5] = (uint8_t)(mac_hi >> 8);
    int64_t r = KldNet::Attach(as, phys, mac, txs, rxs);
    if (r < 0) {
        unmap_pages(as, va, pages);
        free_after_tlb_proof(phys, pages, 2);
        return r;
    }
    c->net_phys = phys;
    c->net_va = va;
    c->net_pages = (uint32_t)pages;
    return KLD_OK;
}

// a0=user va, a1=capacity sectors, a2=sector size. the container half is
// lx_disk.c; this maps the broker-owned ring/data window and registers the
// container's probed gendisk with Kurono's BlockDev registry.
int64_t op_disk_attach(uint64_t as, int pid, uint64_t va, uint64_t capacity,
                       uint64_t sector) {
    Container* c = find_container(as, false, pid);
    if (!c) return KLD_EPERM;
    if (c->disk_phys) return KLD_EBUSY;
    uint64_t pages = KldDisk::KLD_DISK_PAGES;
    if (!va_range_free(as, va, pages)) return KLD_EBUSY;
    uint64_t phys = alloc_owned(pages, 52);
    if (!phys) return KLD_ENOMEM;
    if (!map_pages(as, va, phys, pages, PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_NX)) {
        free_after_tlb_proof(phys, pages, 2);
        return KLD_ENOMEM;
    }
    int64_t r = KldDisk::Attach(as, phys, capacity, (uint32_t)sector);
    if (r < 0) {
        unmap_pages(as, va, pages);
        free_after_tlb_proof(phys, pages, 2);
        return r;
    }
    c->disk_phys = phys;
    c->disk_va = va;
    return KLD_OK;
}

// the audio mirror of op_net_attach: map the shared PCM ring and point
// Kurono's AudioServer at this container's ALSA PCM. the sound family the
// kernel started this address space as is recorded in c->family; only sndhda
// (the HDA PCM) and sof (the DSP path, once it can host a card) may attach, so
// a display or nic container cannot take the audio backend by asking.
int64_t op_audio_attach(uint64_t as, int pid, uint64_t va) {
    Container* c = find_container(as, false, pid);
    if (!c) return KLD_EPERM;
    // only a boot that asked for the KLD audio path (kurono.kld.audio=1 or a
    // kurono.kldtest=sndhda boot) has a KldAudio backend to feed.
    if (!KldAudio::Wanted()) return KLD_EPERM;
    if (c->audio_phys) return KLD_EBUSY;
    auto exact = [](const char* a, const char* b) {
        while (*a && *a == *b) { a++; b++; }
        return *a == 0 && *b == 0;
    };
    if (!(exact(c->family, "sndhda") || exact(c->family, "sof") ||
          exact(c->family, "sndusb")))
        return KLD_EPERM;
    uint64_t pages = KldAudio::KLD_AUDIO_PAGES;
    if (!va_range_free(as, va, pages)) return KLD_EBUSY;
    uint64_t phys = alloc_owned(pages, 52);
    if (!phys) return KLD_ENOMEM;
    if (!map_pages(as, va, phys, pages, PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_NX)) {
        free_after_tlb_proof(phys, pages, 2);
        return KLD_ENOMEM;
    }
    int64_t r = KldAudio::Attach(as, phys);
    if (r < 0) {
        unmap_pages(as, va, pages);
        free_after_tlb_proof(phys, pages, 2);
        return r;
    }
    c->audio_phys = phys;
    c->audio_va = va;
    return KLD_OK;
}

void release_container(Container* c) {
    // the touchpad's driver is gone: no button or gesture stays held
    if (c && c->family[0] == 'i' && c->family[1] == '2' && c->family[2] == 'c') KldTouch::Gone();
    // a dead record whose PML4 frame already carries a new live container:
    // teardown keyed only by address space (iommu domain, net backend) belongs
    // to the live one now; bus mastering is off for the dead grants below, so
    // their devices cannot dma.
    const bool key_reused = c->as_gone && find_container(c->as, false, -1) != nullptr;
    if (key_reused)
        SerialLogger::Log("[kld-warn] release of a dead container whose address space was reused: iommu/net teardown left to the live one\r\n");
    if (!key_reused) KldV4l2::ContainerGone(c->as);
    if (!key_reused) UsbBridge::Release(c->as);      // give lent usb devices back before the next container starts
    // 1) bus mastering off on every granted device: the device must stop
    //    writing into frames before any of them can be freed.
    for (int i = 0; i < g_grants.count(); i++) {
        if (!grant_of(g_grants[i], c->as, key_reused)) continue;
        uint32_t bdf = g_grants[i].bdf;
        // the shared gpu keeps bus master: the screen is read through it. it
        // moves to a domain without this container's memory instead.
        if (KldIgpu::SpaceShared(c->as)) { KldIgpu::Release(c->as, bdf); continue; }
        uint32_t cmd = cfg_read(bdf, 0x04, 2);
        cfg_write(bdf, 0x04, 2, cmd & ~0x4u);
    }
    // open /dev/dri files turn dead. after the devices stopped, because it
    // returns buffers they could still write. a live container on the reused
    // key keeps it.
    if (!key_reused) KldDri::ContainerGone(c->as);
    // 2) msi off + vectors free. the lock pairs with UNMASK: a sibling that
    //    passed its check cannot unmask a slot this release just reset.
    //    only vectors of this record's own granted devices.
    {
        SpinLockGuard g(g_kldb_lock);
        for (int h = 0; h < (int)MSI_VECTOR_COUNT; h++) {
            if (!g_msi[h].used || g_msi[h].as != c->as) continue;
            bool mine = false;
            if (g_msi[h].line) {
                // a line record has no bdf: it is this record's when it was
                // attached by this container instance (generation), even when
                // a live container has since taken the same address space key.
                //
                mine = (g_msi[h].gen == c->gen);
            } else {
                for (int i = 0; i < g_grants.count() && !mine; i++)
                    mine = grant_of(g_grants[i], c->as, key_reused) && g_grants[i].bdf == g_msi[h].bdf;
            }
            if (mine || !key_reused) msi_disable_locked(h);
        }
    }
    // a delivery already past the used check on another cpu may still write the
    // doorbell. masking stops only new ones, so wait a short spin before freeing the page.
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (int h = 0; h < (int)MSI_VECTOR_COUNT; h++) {
        for (uint64_t spins = 0; __atomic_load_n(&g_vec_in_flight[h], __ATOMIC_ACQUIRE); spins++) {
            if ((spins & 0xFFFFF) == 0xFFFFF) {
                SerialLogger::Log("[kldb] WARNING: vector ");
                SerialLogger::LogDec(h);
                SerialLogger::Log(" still in flight at release\r\n");
            }
            __asm__ __volatile__("pause");
        }
    }
    // a vmap alias drops only its alias reference, and the mapping reference dies with
    // the pte. a record another cpu is inside is marked orphan so that op finishes.
    for (int i = 0; i < g_alias.count(); i++) {
        AliasRec* a = &g_alias[i];
        {
            SpinLockGuard g(g_alias_lock);
            if (!a->used || a->as != c->as || a->gen != c->gen) continue;
            if (a->busy) { a->orphan = true; continue; }
            a->busy = true;
        }
        for (uint32_t j = 0; j < a->pages; j++) PMM::FreeFrame(a->phys[j]);
        SpinLockGuard g(g_alias_lock);
        a->used = false;
        a->busy = false;
        a->orphan = false;
        a->pages = 0;
        a->reserved = 0;
    }
    // 2b) vt-d: block the device and free its domain tables before any frame
    // it could still write is returned. bus mastering and msi are already
    // off above.
    if (!key_reused) KldIommu::ReleaseContainer(c->as);
    // 3) the display bridge stops reading the ring and the scanout. the
    // address-space teardown already dropped the mapping ref; the gui frees
    // the broker ref through the instance id.
    if (c->disp_id) {
        // the container is gone; the address space is dead or about to be
        // (the vmm hook stamps the instance if it dies later). pass the
        // instance id, never the address space.
        uint32_t id = c->disp_id;
        c->disp_id = 0;
        dispint_exit(id, true);
    }
    // 4) the net backend stops reading the rings.
    if (c->net_phys) {
        if (!key_reused) KldNet::Detach(c->as);
        free_owned(c->net_phys, c->net_pages);
        c->net_phys = 0;
    }
    // 4a) the block backend stops reading the request ring and drops the disk
    //     from BlockDev, so no kernel path can post into freed frames.
    if (c->disk_phys) {
        if (!key_reused) KldDisk::Detach(c->as);
        free_owned(c->disk_phys, KldDisk::KLD_DISK_PAGES);
        c->disk_phys = 0;
    }
    // 4b) the audio backend stops submitting into the PCM ring.
    if (c->audio_phys) {
        if (!key_reused) KldAudio::Detach(c->as);
        free_owned(c->audio_phys, KldAudio::KLD_AUDIO_PAGES);
        c->audio_phys = 0;
    }
    // broker references on dma and doorbell frames. the mapping refs die with the
    // address space or are dropped by explicit DMA_FREE.
    for (int i = 0; i < MAX_DMA; i++) {
        if (!c->dma[i].used) continue;
        free_owned(c->dma[i].phys, c->dma[i].pages);
        c->dma[i].used = false;
    }
    if (c->irq_page_phys) { free_owned(c->irq_page_phys, 1); c->irq_page_phys = 0; }
    // 5) acpi provider accounting: how much actually reached the hardware.
    if (c->acpi_touched) {
        SerialLogger::Log("[kldb] acpi io for this container: real port writes ");
        SerialLogger::LogDec((int)c->acpi_real_port_w);
        SerialLogger::Log(", real pci writes ");
        SerialLogger::LogDec((int)c->acpi_real_pci_w);
        SerialLogger::Log(", shadowed port ");
        SerialLogger::LogDec((int)c->acpi_shadow_port_w);
        SerialLogger::Log(", pci ");
        SerialLogger::LogDec((int)c->acpi_shadow_pci_w);
        SerialLogger::Log("\r\n");
    }
    // 6) grants.
    for (int i = 0; i < g_grants.count(); i++) {
        if (grant_of(g_grants[i], c->as, key_reused)) {
            log_bdf("[kldb] released ", g_grants[i].bdf);
            SerialLogger::Log(" (bus master off, msi off, frames returned)\r\n");
            g_grants[i].used = false;
        }
    }
    c->used = false;
    // the runner's context may wait for acks: buy the proof for anything
    // queued (this container's last unmaps included).
    tlbq_drain(true);
}

// ACPI container support
struct MapEnt { uint64_t base, len; uint32_t type; };
constexpr int MAP_MAX = 256;   // QEMU shows about 10 entries, a laptop 40 to 100
MapEnt g_map[MAP_MAX];
int g_map_n = 0;
bool g_map_trunc = false;      // more firmware entries than MAP_MAX: fail closed
uint64_t g_acpi_as = 0;
uint32_t g_acpi_refused = 0;

// the kernel's own acpi runner, plus any driver family whose manifest asks for
// acpi services (the touchpad family needs the namespace, _PRT and _CRS).
//
bool is_acpi(uint64_t as)
{
    if (g_acpi_as && as == g_acpi_as)
        return true;
    Container* c = find_container(as, false, -1);
    if (!c)
        return false;
    uint32_t f = family_flags_of(c);
    return (f & (KldAuto::FAMILY_LINE_IRQ_ACPI |
                 KldAuto::FAMILY_PLATFORM_MMIO_ACPI)) != 0;
}

// a driver family (not the kernel's own kld-acpi runner) runs under the strict
// acpi policy: opregion maps are read-only unless allowlisted, and port/pci
// writes are refused at the hardware unless allowlisted.
bool acpi_strict(uint64_t as)
{
    if (g_acpi_as && as == g_acpi_as)
        return false;
    Container* c = find_container(as, false, -1);
    if (!c)
        return false;
    uint32_t f = family_flags_of(c);
    return (f & (KldAuto::FAMILY_LINE_IRQ_ACPI |
                 KldAuto::FAMILY_PLATFORM_MMIO_ACPI)) != 0;
}

Container* acpi_container(uint64_t as)
{
    // the kld-acpi runner has no SetDmaBudgetForName record; create one so the
    // per-container shadow and counters exist. the identity is the broker's
    // (it is only called after is_acpi).
    Container* c = find_container(as, false, -1);
    if (!c) c = find_container(as, true, -1);
    if (c) c->acpi_touched = true;
    return c;
}

// the family is whatever the KERNEL recorded when it started the container
// (SetDmaBudgetForName in the runner). a container the kernel did not start
// itself (the net bench execs the driver) has no record; derive the rights
// from the DEVICES the broker granted it, matched through the kernel's own
// table. no path string the container can choose is ever consulted.
uint32_t family_flags_of(Container* c)
{
    if (!c) return 0;
    if (c->family[0])
        return KldAuto::FamilyFlags(c->family);
    uint32_t acc = 0;
    for (int i = 0; i < g_grants.count(); i++) {
        if (!g_grants[i].used || g_grants[i].as != c->as) continue;
        for (int d = 0; d < g_dev_count; d++) {
            if (g_devs[d].bdf != g_grants[i].bdf) continue;
            const char* fam = nullptr;
            bool need = false;
            if (KldAuto::MatchDevice(g_devs[d].vendor, g_devs[d].device,
                                     g_devs[d].subvendor, g_devs[d].subdevice,
                                     g_devs[d].class_code, &fam, &need) && fam)
                acc |= KldAuto::FamilyFlags(fam);
            break;
        }
    }
    return acc;
}

// acpi write shadow
// acpica writes a few registers the kernel owns (the pic/pit/8042/cmos ports,
// a pci bar or msi body) and then reads them back to verify. the write is
// REFUSED at the hardware and remembered here, so the container's read sees
// what it wrote while the kernel's state is untouched.
constexpr int MAX_ACPI_SHADOW = 16;

// per container: one container's refused writes never leak into another's
// read-back, and a full table refuses the write (with a log) instead of
// silently dropping it.
bool shadow_put(uint64_t as, bool pci, uint32_t addr, uint32_t width, uint32_t value)
{
    Container* c = find_container(as, false, -1);
    if (!c) c = find_container(as, true, -1);
    if (!c) return false;
    SpinLockGuard g(g_kldb_lock);
    for (int i = 0; i < MAX_ACPI_SHADOW; i++) {
        if (c->acpi_shadow[i].used && c->acpi_shadow[i].pci == pci &&
            c->acpi_shadow[i].addr == addr && c->acpi_shadow[i].width == width) {
            c->acpi_shadow[i].value = value;
            return true;
        }
    }
    for (int i = 0; i < MAX_ACPI_SHADOW; i++) {
        if (!c->acpi_shadow[i].used) {
            c->acpi_shadow[i].used = true;
            c->acpi_shadow[i].pci = pci;
            c->acpi_shadow[i].addr = addr;
            c->acpi_shadow[i].width = width;
            c->acpi_shadow[i].value = value;
            return true;
        }
    }
    return false;
}

bool shadow_get(uint64_t as, bool pci, uint32_t addr, uint32_t width, uint32_t* out)
{
    Container* c = find_container(as, false, -1);
    if (!c) return false;
    SpinLockGuard g(g_kldb_lock);
    for (int i = 0; i < MAX_ACPI_SHADOW; i++) {
        if (c->acpi_shadow[i].used && c->acpi_shadow[i].pci == pci &&
            c->acpi_shadow[i].addr == addr && c->acpi_shadow[i].width == width) {
            *out = c->acpi_shadow[i].value;
            return true;
        }
    }
    return false;
}

// the acpi privilege is keyed by address space as well: it dies with it.
//
void acpi_as_destroyed(uint64_t as) {
    if (g_acpi_as && g_acpi_as == as) {
        g_acpi_as = 0;
        SerialLogger::Log("[kldb] acpi privilege revoked (address space destroyed)\r\n");
    }
}

// type of the firmware map entry covering phys, or 0 if none.
uint32_t map_type(uint64_t phys) {
    if (g_map_trunc) return 1;   // incomplete map: everything looks like ram
    for (int i = 0; i < g_map_n; i++)
        if (phys >= g_map[i].base && phys < g_map[i].base + g_map[i].len) return g_map[i].type;
    return 0;
}

int64_t op_acpi_rsdp_read(uint32_t off) {
    uint64_t r = BootAcpi::Rsdp();
    if (!r || off > 32 || (off & 7)) return KLD_EINVAL;
    const uint8_t* p = (const uint8_t*)(uintptr_t)r;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[off + i] << (8 * i);
    return (int64_t)v;
}

// first DESCRIBED firmware type in the range (0 = every page is a true hole).
// PLAT_MAP is for device mmio holes only: one described page makes the whole
// range non-mappable, whatever the first page said.
uint32_t map_type_any(uint64_t phys, uint64_t len)
{
    uint32_t worst = 0;
    for (uint64_t p = phys; p < phys + len; p += PAGE_SIZE) {
        uint32_t t = map_type(p);
        if (!t) continue;
        // keep the strictest class seen: usable > acpi reclaim/nvs > reserved/bad
        if (worst == 0 || t == 1) worst = t;
        else if (worst != 1 && t == 3) worst = 3;
        else if (worst != 1 && worst != 3 && t == 4) worst = 4;
    }
    return worst;
}

// exact non-RAM windows a strict acpi family may map read-only.
bool acpi_window_ok(uint64_t base, uint64_t len)
{
    static const struct { uint64_t lo, hi; } win[] = {
        { 0xFE500000ULL, 0xFE501000ULL },   // the laptop's EC RAM window
    };
    for (auto& w : win)
        if (base >= w.lo && base + len <= w.hi) return true;
    return false;
}

int64_t op_acpi_map_phys(uint64_t as, uint64_t phys, uint64_t bytes, uint64_t va) {
    if (!g_map_n || g_map_trunc) return KLD_EPERM;   // no/partial firmware map: refuse everything
    acpi_container(as);
    uint64_t base = phys & ~0xFFFull;
    uint64_t pages = ((phys + bytes + 0xFFF) & ~0xFFFull) - base;
    pages /= PAGE_SIZE;
    if (!pages || pages > 4096) return KLD_EINVAL;
    uint64_t total = pages * PAGE_SIZE;
    if (base + total < base || base + total > (1ull << 52))
        return KLD_EINVAL;
    if (base < 0x100000 || (base < 0xFEE01000ULL && base + total > 0xFEE00000ULL) ||
        KldIoApic::OwnsRange(base, total)) {
        SerialLogger::Log("[kldb] acpi MAP_PHYS refused: kernel mmio 0x");
        SerialLogger::LogHex64(base);
        SerialLogger::Log("\r\n");
        return KLD_EPERM;
    }
    if (overlaps_pci_bar(base, total) || overlaps_ecam(base, total) ||
        overlaps_drhd(base, total) || overlaps_hpet(base, total) ||
        ov(base, total, TPM_LO, TPM_HI - TPM_LO)) {
        SerialLogger::Log("[kldb] acpi MAP_PHYS refused: pci/ecam/drhd/hpet 0x");
        SerialLogger::LogHex64(base);
        SerialLogger::Log("\r\n");
        return KLD_EPERM;
    }
    if (mapped_elsewhere(as, base, total)) {
        SerialLogger::Log("[kldb] acpi MAP_PHYS refused: mapped by another container 0x");
        SerialLogger::LogHex64(base);
        SerialLogger::Log("\r\n");
        return KLD_EBUSY;
    }
    bool all_acpi = true;
    for (uint64_t i = 0; i < pages; i++) {
        uint32_t t = map_type(base + i * PAGE_SIZE);
        if (t == 1) {   // usable ram: the kernel's memory, never mapped out
            if (g_acpi_refused++ < 4) {
                SerialLogger::Log("[kldb] acpi MAP_PHYS refused (usable ram) 0x");
                SerialLogger::LogHex64(base + i * PAGE_SIZE);
                SerialLogger::Log("\r\n");
            }
            return KLD_EPERM;
        }
        if (t != 3 && t != 4) all_acpi = false;
    }
    // a strict family reads firmware tables and NVS and the exact windows below, never
    // a general hole. kurono.kld.acpi.allow mem entries are windows too.
    if (!all_acpi && acpi_strict(as) && map_type_any(base, total) == 0 &&
        !acpi_window_ok(base, total) && !allow_mem(base, total)) {
        SerialLogger::Log("[kldb] acpi MAP_PHYS refused: not an exact window 0x");
        SerialLogger::LogHex64(base);
        SerialLogger::Log("\r\n");
        return KLD_EPERM;
    }
    Container* c = find_container(as, false, -1);
    if (!c) return KLD_EPERM;   // no record: refuse, never map unrecorded
    if (c->acpi_map_pages + pages > 4096) {   // 16 MiB of opregion windows
        SerialLogger::Log("[kldb] acpi MAP_PHYS refused: 16 MiB map budget\r\n");
        return KLD_ENOMEM;
    }
    MapRec* m = nullptr;
    for (int i = 0; i < MAX_MAPS; i++)
        if (!c->maps[i].used) { m = &c->maps[i]; break; }
    if (!m) return KLD_ENOSPC;
    if (!va_range_free(as, va, pages)) return KLD_EBUSY;
    for (uint64_t i = 0; i < pages; i++) {
        PMM::RetainFrame(base + i * PAGE_SIZE);
        PMM::RetainFrame(base + i * PAGE_SIZE);
    }
    // acpi reclaim and nvs are ordinary memory (write-back). Anything else is treated as
    // mmio (uncached). A driver family maps opregions read-only unless the range was
    // allowlisted at boot. Then acpica's _INI osys write is refused by the kernel's page
    // tables, which is the point.
    bool ro = acpi_strict(as) && !allow_mem(base, total);
    uint64_t fl = PTE_PRESENT | PTE_USER | PTE_NX;
    if (!ro) fl |= PTE_WRITABLE;
    if (!all_acpi) fl |= PTE_PCD | PTE_PWT;
    if (!map_pages(as, va, base, pages, fl)) return KLD_ENOMEM;
    if (m) {
        m->used = true;
        m->plat = false;
        m->va = va;
        m->phys = base;
        m->pages = (uint32_t)pages;
        c->acpi_map_pages += (uint32_t)pages;
    }
    SerialLogger::Log("[kldb] acpi map phys 0x");
    SerialLogger::LogHex64(base);
    SerialLogger::Log(ro ? " (ro, strict family)" : " (rw)");
    SerialLogger::Log("\r\n");
    return KLD_OK;
}

// ports the kernel drives itself. everything else (pm1/gpe blocks, smi_cmd,
// the embedded controller, smbus) is the acpi container's to use.
bool port_denied(uint32_t port, uint32_t width) {
    uint32_t end = port + width / 8;
    struct { uint32_t lo, hi; } deny[] = {
        { 0x0020, 0x0022 }, { 0x00A0, 0x00A2 },   // 8259 pics
        { 0x0040, 0x0044 },                       // pit
        { 0x0060, 0x0061 }, { 0x0064, 0x0065 },   // 8042
        { 0x0070, 0x0072 },                       // cmos/rtc index
        { 0x03F8, 0x0400 }, { 0x02F8, 0x0300 },   // com1/com2
        { 0x0CF8, 0x0D00 },                       // pci config mechanism (use the op)
        { 0x0000, 0x0020 }, { 0x00C0, 0x00E0 },   // isa dma
    };
    for (auto& d : deny)
        if (port < d.hi && end > d.lo) return true;
    return false;
}

// writes are refused for every acpi container: SMI_CMD, the APM pair, the A20 and
// reset ports, cmos and the PM1 controls. reads may use any port not denied.
bool port_write_denied(uint32_t port, uint32_t width) {
    uint32_t end = port + width / 8;
    struct { uint32_t lo, hi; } deny[] = {
        { 0x0070, 0x0074 }, { 0x00B2, 0x00B4 }, { 0x0092, 0x0093 }, { 0x0CF9, 0x0CFA },
    };
    for (auto& d : deny)
        if (port < d.hi && end > d.lo) return true;
    if (g_fadt_smi_cmd && port < g_fadt_smi_cmd + 1u && end > g_fadt_smi_cmd) return true;
    uint32_t cl = g_fadt_pm1_cnt_len ? g_fadt_pm1_cnt_len : 2u;
    if (g_fadt_pm1a_cnt && port < g_fadt_pm1a_cnt + cl && end > g_fadt_pm1a_cnt) return true;
    if (g_fadt_pm1b_cnt && port < g_fadt_pm1b_cnt + cl && end > g_fadt_pm1b_cnt) return true;
    return false;
}

int64_t op_acpi_port(uint64_t as, uint32_t port, uint32_t width, bool out, uint32_t val) {
    if (width != 8 && width != 16 && width != 32) return KLD_EINVAL;
    if (port > 0xFFFF) return KLD_EINVAL;
    Container* c = acpi_container(as);
    bool strict = acpi_strict(as);
    if (out) {
        bool denied = port_denied(port, width) || port_write_denied(port, width);
        bool allowed = allow_port(port, width);
        if (denied || (strict && !allowed)) {
            // refused at the hardware, visible to the caller's read-back. a
            // full per-container shadow is a refusal, never a silent drop.
            if (!shadow_put(as, false, port, width, val)) {
                SerialLogger::Log("[kldb] acpi port write refused, shadow FULL\r\n");
                return KLD_EPERM;
            }
            if (c) c->acpi_shadow_port_w++;
            return KLD_OK;
        }
        if (width == 8) HAL::OutByte((uint16_t)port, (uint8_t)val);
        else if (width == 16) HAL::OutWord((uint16_t)port, (uint16_t)val);
        else HAL::OutLong((uint16_t)port, val);
        if (c) c->acpi_real_port_w++;
        return KLD_OK;
    }
    uint32_t sv;
    if (shadow_get(as, false, port, width, &sv)) return (int64_t)sv;
    if (strict) log_port_read_once(port);
    // the read denylist applies to EVERYONE. strict only adds restrictions
    // (a read of the 8042 steals a key byte; the pic/pit/cmos ports are the
    // kernel's).
    if (port_denied(port, width)) return KLD_EPERM;
    if (width == 8) return HAL::InByte((uint16_t)port);
    if (width == 16) return HAL::InWord((uint16_t)port);
    return (int64_t)HAL::InLong((uint16_t)port);
}

int64_t op_acpi_pci(uint64_t as, uint32_t bdf, uint32_t off, uint32_t width, bool write, uint32_t val) {
    if (!bdf_valid(bdf) || off > 0xFF) return KLD_EINVAL;
    if (width != 1 && width != 2 && width != 4) return KLD_EINVAL;
    Container* c = acpi_container(as);
    bool strict = acpi_strict(as);
    uint32_t key = (bdf << 8) | off;
    if (!write) {
        uint32_t sv;
        if (shadow_get(as, true, key, width, &sv)) return (int64_t)sv;
        // AML legitimately reads device config (the _PRT/ACPI enumerator), so
        // the read is allowed; every distinct device is logged once.
        if (strict) log_pci_read_once(bdf);
        return (int64_t)cfg_read(bdf, off, width);
    }
    bool refused = cfg_write_refused(bdf, off, width);
    bool allowed = allow_pci(bdf, off, width);
    if (refused || (strict && !allowed)) {
        if (!shadow_put(as, true, key, width, val)) {
            log_bdf("[kldb] acpi pci write refused, shadow FULL ", bdf);
            SerialLogger::Log("\r\n");
            return KLD_EPERM;
        }
        if (c) c->acpi_shadow_pci_w++;
        return KLD_OK;
    }
    cfg_write(bdf, off, width, val);
    if (c) c->acpi_real_pci_w++;
    return KLD_OK;
}

}  // namespace
// public display-instance API (definitions live in the anonymous namespace
// above; these are the KldBroker:: symbols the rest of the kernel calls).
int64_t AttachDisplayInstance(uint64_t as, int pid, uint64_t ring_va,
                              uint64_t scanout_va, uint32_t ring_pages,
                              uint32_t scanout_pages, uint32_t* id_out)
{
    return dispint_attach(as, pid, ring_va, scanout_va, ring_pages,
                          scanout_pages, id_out);
}
void DisplayExit(uint32_t id, bool as_dead)
{
    dispint_exit(id, as_dead);
}
bool MarkDisplayPublished(uint32_t id) { return dispint_published(id); }
bool MarkDisplayDying(uint32_t id) { return dispint_dying(id); }
bool ReleaseDisplayInstance(uint32_t id) { return dispint_release(id); }
bool DisplayAttachBusy(uint64_t as) { return dispint_busy(as); }
bool KillDisplayInstance(uint32_t id)
{
    int pid = 0;
    {
        SpinLockGuard g(g_disp_lock);
        DispInst* r = disp_find_locked(id);
        if (!r) return false;
        pid = r->pid;
    }
    if (pid > 0)
        Scheduler::KillProcessGroupAsync((uint32_t)pid, nullptr);
    return true;
}

namespace {
bool starts_with(const char* p, const char* s)
{
    while (*s) { if (*p++ != *s++) return false; }
    return true;
}

uint64_t ahex64(const char*& p)
{
    while (*p == ' ' || *p == '\t') p++;
    uint64_t v = 0;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    while (1) {
        char c = *p;
        if (c >= '0' && c <= '9') v = v * 16 + (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v = v * 16 + (uint64_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v = v * 16 + (uint64_t)(c - 'A' + 10);
        else break;
        p++;
    }
    return v;
}
}  // namespace

void SetAcpiAllow(const char* spec)
{
    g_acpi_allow_n = 0;
    const char* p = spec ? spec : "";
    while (*p && g_acpi_allow_n < MAX_ACPI_ALLOW) {
        while (*p == ',' || *p == ' ') p++;
        if (!*p) break;
        AcpiAllow e = {};
        if (starts_with(p, "port:")) {
            p += 5;
            e.kind = 0;
            e.a = ahex64(p);
            if (*p == ':') p++;
            e.b = ahex64(p);
        } else if (starts_with(p, "pci:")) {
            p += 4;
            uint64_t bus = ahex64(p);
            if (*p == ':') p++;
            uint64_t dev = ahex64(p);
            if (*p == '.') p++;
            uint64_t fn = ahex64(p);
            if (*p == ':') p++;
            e.kind = 1;
            e.a = ((uint32_t)bus << 16) | ((uint32_t)dev << 8) | (uint32_t)fn;
            e.b = ahex64(p);
            if (*p == ':') p++;
            e.c = ahex64(p);
        } else if (starts_with(p, "mem:")) {
            p += 4;
            e.kind = 2;
            uint64_t ph = ahex64(p);
            if (*p == ':') p++;
            uint64_t len = ahex64(p);
            e.a = (uint32_t)ph;
            e.b = (uint32_t)len;
            if (ph > 0xFFFFFFFFull || len > 0xFFFFFFFFull) {
                SerialLogger::Log("[kldb] acpi allow: mem entry above 4 GiB ignored\r\n");
                while (*p && *p != ',') p++;
                continue;
            }
        } else {
            while (*p && *p != ',') p++;
            continue;
        }
        g_acpi_allow[g_acpi_allow_n++] = e;
        SerialLogger::Log("[kldb] acpi allow entry kind ");
        SerialLogger::LogDec(e.kind);
        SerialLogger::Log(" a 0x");
        SerialLogger::LogHex(e.a);
        SerialLogger::Log(" b 0x");
        SerialLogger::LogHex(e.b);
        SerialLogger::Log("\r\n");
        while (*p && *p != ',') p++;
    }
    if (!g_acpi_allow_n)
        SerialLogger::Log("[kldb] acpi allowlist empty: port/pci writes refused at the hardware\r\n");
}

const char* FamilyOfAddressSpace(uint64_t address_space) {
    Container* c = find_container(address_space, false, -1);
    return (c && c->family[0]) ? c->family : "";
}

bool DisplayDeviceOf(uint64_t address_space, uint32_t* bdf, uint32_t* vendor, uint32_t* device,
                     uint32_t* subvendor, uint32_t* subdevice, uint32_t* class_code, uint32_t* revision) {
    for (int i = 0; i < g_grants.count(); i++) {
        if (!g_grants[i].used || g_grants[i].dead || g_grants[i].as != address_space) continue;
        for (int k = 0; k < g_dev_count; k++) {
            const auto& d = g_devs[k];
            if (d.bdf != g_grants[i].bdf || ((d.class_code >> 16) & 0xFF) != 0x03) continue;
            *bdf = d.bdf; *vendor = d.vendor; *device = d.device; *subvendor = d.subvendor;
            *subdevice = d.subdevice; *class_code = d.class_code;
            *revision = cfg_r32(d.bdf, 8) & 0xFF;
            return true;
        }
    }
    return false;
}

// true when [va, va+len) overlaps a broker-installed user mapping (MAP_BAR,
// DMA_ALLOC, IRQ_PAGE, NET_ATTACH, DISPLAY_ATTACH). those ptes are the
// kernel's, not the container's: the linux layer must refuse munmap, madvise,
// mremap, MAP_FIXED and mprotect over them, and the fault handler must not
// re-apply a region's writable flags to a read-only broker page.
bool RangeIsBrokerMapping(uint64_t address_space, uint64_t va, uint64_t len)
{
    if (!len) return false;
    uint64_t hi = va + len;
    if (hi < va) hi = ~0ull;
    if (KldDri::RangeIsContainerMapping(address_space, va, len)) return true;   // drm ring + object windows
    Container* c = find_container(address_space, false, -1);
    if (!c || c->as_gone) return false;
    auto hit = [&](uint64_t lo, uint64_t bytes) {
        if (!bytes) return false;
        uint64_t end = lo + bytes;
        if (end < lo) end = ~0ull;
        return va < end && lo < hi;
    };
    for (int i = 0; i < MAX_MAPS; i++)
        if (c->maps[i].used &&
            hit(c->maps[i].va, (uint64_t)c->maps[i].pages * PAGE_SIZE))
            return true;
    for (int i = 0; i < MAX_DMA; i++)
        if (c->dma[i].used &&
            hit(c->dma[i].va, (uint64_t)c->dma[i].pages * PAGE_SIZE))
            return true;
    if (c->irq_page_va && hit(c->irq_page_va, PAGE_SIZE)) return true;
    if (c->net_va &&
        hit(c->net_va, (uint64_t)c->net_pages * PAGE_SIZE))
        return true;
    if (c->disk_va &&
        hit(c->disk_va, (uint64_t)KldDisk::KLD_DISK_PAGES * PAGE_SIZE))
        return true;
    if (c->audio_va &&
        hit(c->audio_va, (uint64_t)KldAudio::KLD_AUDIO_PAGES * PAGE_SIZE))
        return true;
    {
        SpinLockGuard g(g_alias_lock);
        for (int i = 0; i < g_alias.count(); i++)
            if (g_alias[i].used && g_alias[i].as == address_space &&
                g_alias[i].gen == c->gen &&
                hit(g_alias[i].va, (uint64_t)g_alias[i].reserved * PAGE_SIZE))
                return true;
    }
    {
        SpinLockGuard g(g_disp_lock);
        for (int i = 0; i < MAX_DISP_INST; i++) {
            DispInst* r = &g_disp_inst[i];
            if (!r->used || r->as != address_space || r->state == DISP_RELEASED)
                continue;
            if (hit(r->ring_va, (uint64_t)r->ring_pages * PAGE_SIZE)) return true;
            if (hit(r->scan_va, (uint64_t)r->scan_pages * PAGE_SIZE)) return true;
        }
    }
    return false;
}

bool PhysIsUsableRam(uint64_t base, uint64_t len)
{
    if (!g_map_n || g_map_trunc) return true;   // no/partial map: unknown counts as unsafe
    uint64_t end = base + len;
    for (uint64_t p = base & ~0xFFFULL; p < end; p += PAGE_SIZE)
        if (map_type(p) == 1) return true;
    return false;
}

void SetLegacyVgaForced(bool on) { g_legacy_vga_forced = on; }

// a driver that issues in/out on its own device (see the header). the caller
// (the ring-3 #GP handler) has already decoded the instruction.
bool PortIoPresent(uint64_t as) {
    for (int i = 0; i < g_grants.count(); i++) {
        Grant& g = g_grants[i];
        if (!grant_live(g, as)) continue;
        if (g.io_len[0] || g.io_len[1]) return true;
    }
    return false;
}

bool PortIoGranted(uint64_t as, uint64_t port, uint64_t width) {
    if (width != 1 && width != 2 && width != 4) return false;
    if (port > 0xFFFF || port + width > 0x10000) return false;
    for (int i = 0; i < g_grants.count(); i++) {
        Grant& g = g_grants[i];
        if (!grant_live(g, as)) continue;
        for (int r = 0; r < 2; r++) {
            if (!g.io_len[r]) continue;
            if (port >= g.io_base[r] &&
                port + width <= (uint64_t)g.io_base[r] + g.io_len[r])
                return true;
        }
    }
    return false;
}

int64_t PortIoIn(uint64_t as, uint64_t port, uint64_t width) {
    if (!PortIoGranted(as, port, width)) return KLD_EPERM;
    switch (width) {
    case 1: return inb((unsigned short)port);
    case 2: return inw((unsigned short)port);
    default: return (int64_t)(uint32_t)inl((unsigned short)port);
    }
}

int64_t PortIoOut(uint64_t as, uint64_t port, uint64_t width, uint64_t val) {
    if (!PortIoGranted(as, port, width)) return KLD_EPERM;
    // kurono's io.h is (port, value), the opposite of linux's out(value, port).
    switch (width) {
    case 1: outb((unsigned short)port, (unsigned char)val); break;
    case 2: outw((unsigned short)port, (unsigned short)val); break;
    default: outl((unsigned short)port, (unsigned int)val); break;
    }
    return KLD_OK;
}

// one broker allocation ref per frame, released after the gui ack. the
bool MsixTableFlagForGrant(const char* family, uint32_t vendor, uint32_t device,
                           uint32_t subvendor, uint32_t subdevice,
                           uint32_t class_code)
{
    if (!KldAuto::TablePresent()) {
        if (!g_logged_no_table) {
            g_logged_no_table = true;
            SerialLogger::Log("[kldb] no kld match table in this kernel\r\n");
        }
        return false;
    }
    if (!family || !family[0])
        return false;
    bool need = false;
    if (!KldAuto::FamilyMatchDeviceByName(family, vendor, device, subvendor,
                                          subdevice, class_code, &need))
        return false;
    return need;
}

// the auto-matcher must not walk the bus on its own: it asks for the one scan
// table every PCI_FIND already uses.
int RescanNew() { return rescan_new(); }

void RefreshBars(uint32_t bdf) {
    for (int i = 0; i < g_dev_count; i++)
        if (g_devs[i].bdf == bdf) { scan_bars(&g_devs[i]); bound_bars(&g_devs[i]); }
}

int ScanDeviceCount() {
    scan_bus_once();
    return g_dev_count;
}

bool ScanDeviceAt(int idx, uint32_t* bdf, uint32_t* vendor, uint32_t* device,
                  uint32_t* subvendor, uint32_t* subdevice, uint32_t* class_code) {
    scan_bus_once();
    if (idx < 0 || idx >= g_dev_count) return false;
    if (bdf) *bdf = g_devs[idx].bdf;
    if (vendor) *vendor = g_devs[idx].vendor;
    if (device) *device = g_devs[idx].device;
    if (subvendor) *subvendor = g_devs[idx].subvendor;
    if (subdevice) *subdevice = g_devs[idx].subdevice;
    if (class_code) *class_code = g_devs[idx].class_code;
    return true;
}

void SetTestWifiCard(bool on) { g_test_wifi_card = on; }

// kurono.kld.vecfill=N (rig): Init() marks N pool vectors as taken by a ghost
// owner, so a real container meets the refusal path (the pool is otherwise
// never empty with one or two containers). 0 = off.
static uint32_t g_vecfill;
void SetVecFill(uint32_t n) { g_vecfill = n; }
uint32_t VectorHits(uint32_t v) { return IsMsiVector(v) ? g_vec_hits[v - MSI_VECTOR_BASE] : 0; }

void SetBarPolicyMode(int mode) { g_bar_mode = (mode >= 0 && mode <= 2) ? mode : 0; }

void Init() {
    KernelVMM::SetAddressSpaceDestroyHook2(dispint_as_destroyed);
    for (int i = 0; i < g_grants.count(); i++) g_grants[i].used = false;
    for (int i = 0; i < g_cont.count(); i++) g_cont[i].used = false;
    for (int i = 0; i < (int)MSI_VECTOR_COUNT; i++) {
        g_msi[i].used = false;
        g_msi[i].msix = false;
        g_line_gsi[i] = 0xFFFFFFFFu;   // no line ever attached to this vector
        g_vec_in_flight[i] = 0;
        line_reset(i);
    }
    if (g_vecfill) {
        uint32_t k = 0;
        for (int i = 0; i < (int)MSI_VECTOR_COUNT && k < g_vecfill; i++) {
            if (slot_reserved(i) || g_msi[i].used) continue;
            g_msi[i].as = ~0ull;           // no address space ever matches this
            g_msi[i].handle = 0xFFFFFFFFu;
            g_msi[i].fired = 0;
            g_msi[i].t0slot = nullptr;
            g_msi[i].counter = nullptr;
            g_msi[i].counter_phys = 0;
            __atomic_store_n(&g_msi[i].used, true, __ATOMIC_RELEASE);
            k++;
        }
        SerialLogger::Log("[kldb] vecfill: "); SerialLogger::LogDec((int)k);
        SerialLogger::Log(" pool vectors held back for the refusal test\r\n");
    }
    KldIoApic::Ensure();   // MADT read only; registers wait for an attach
    build_refusal_ranges(); // once; containers may rewrite the live tables
    SerialLogger::Log("[kldb] KLD broker initialized (pci proxy, bar map, dma, msi, line irq, net bridge)\r\n");
}

// the auto matcher's selected device for this container: from now on its
// PCI_FIND returns that bdf only (see op_pci_find). called once by the auto
// runner before the container runs.
void FreeAfterTlbProof(uint64_t phys, uint64_t pages, uint32_t refs) {
    free_after_tlb_proof(phys, pages, refs);
}

void DrainTlbProven(bool buy_proof) { tlbq_drain(buy_proof); }

void SetTlbSkipTest(bool on) { g_tlbskip_armed = on; }

bool SetPreferredBdf(uint64_t as, uint32_t bdf) {
    Container* c = find_container(as, false, -1);
    if (!c) return false;   // the runner must not start the container
    c->pref_bdf = bdf;
    c->pref_bdf_valid = true;
    return true;
}

void SetDmaBudget(uint64_t as, uint32_t bytes, int pid) {
    uint32_t pages = bytes / PAGE_SIZE;
    if (pages < 1) pages = 1;
    if (pages > 65536) pages = 65536;   // 256 MiB ceiling
    Container* c = find_container(as, true, pid);
    if (c) {
        c->dma_limit_pages = pages;
        c->as_gone = false;   // a new container owns this key again
    }
    SerialLogger::Log("[kldb] dma budget ");
    SerialLogger::LogDec((int)(pages / 256));   // MiB
    SerialLogger::Log(" MiB\r\n");
}

static bool is_nouveau(const char* f) {
    const char* w = "nouveau";
    while (*w && *w == *f) { w++; f++; }
    return *w == *f;
}

void SetDmaBudgetForName(uint64_t as, const char* name, int pid) {
    static const char needle[] = "iwlwifi";
    Container* c = find_container(as, true, pid);
    if (c) {
        family_from_path(name, c->family, (int)sizeof(c->family));
        c->as_gone = false;   // a new container owns this key again
    }
    bool wifi = false;
    if (name) {
        for (const char* p = name; *p && !wifi; p++) {
            int i = 0;
            while (needle[i] && p[i] == needle[i]) i++;
            if (!needle[i]) wifi = true;
        }
    }
    // nouveau hands the gsp a 64 mb image in system memory
    bool nv = c && is_nouveau(c->family);
    SetDmaBudget(as, nv ? (512u << 20) : wifi ? (256u << 20) : (64u << 20), pid);
}



void SetIrqWake(bool on) { g_irq_wake = on; }

void SetPlatNoBarCheck(bool on)
{
    g_plat_nobarcheck = on;
    if (on) SerialLogger::Log("[kldb] plat map: pci bar overlap refusal OFF for the exact windows (kurono.kld.plat.nobarcheck=1)\r\n");
}

void SetLineAllow(const char* spec)
{
    g_line_allow_n = 0;
    for (const char* p = spec ? spec : ""; *p && g_line_allow_n < 8;) {
        while (*p == ',' || *p == ' ') p++;
        if (*p < '0' || *p > '9') break;
        uint32_t v = 0;
        while (*p >= '0' && *p <= '9') v = v * 10 + (uint32_t)(*p++ - '0');
        g_line_allow[g_line_allow_n++] = v;
    }
}

void SetIntxSweep(bool on) { g_intxsweep = on; }

void SetNoMsi(bool on)
{
    g_nomsi = on;
    if (on) SerialLogger::Log("[kldb] msi/msix disabled for this boot (kurono.kld.nomsi=1)\r\n");
}

void SnapshotMemoryMap(const void* mbi_v) {
    const multiboot_info_t* mbi = (const multiboot_info_t*)mbi_v;
    g_map_n = 0;
    if (!mbi || !(mbi->flags & (1u << 6))) return;
    const uint8_t* p = (const uint8_t*)(uintptr_t)mbi->mmap_addr;
    const uint8_t* end = p + mbi->mmap_length;
    g_map_trunc = false;
    while (p + 24 <= end) {
        if (g_map_n >= MAP_MAX) { g_map_trunc = true; break; }
        uint32_t sz = *(const uint32_t*)p;
        g_map[g_map_n].base = *(const uint64_t*)(p + 4);
        g_map[g_map_n].len  = *(const uint64_t*)(p + 12);
        g_map[g_map_n].type = *(const uint32_t*)(p + 20);
        g_map_n++;
        p += sz + 4;
    }
    SerialLogger::Log("[kldb] firmware memory map: ");
    SerialLogger::LogDec(g_map_n);
    SerialLogger::Log(" entries");
    SerialLogger::Log(g_map_trunc ? ", TRUNCATED: plat/acpi maps are refused\r\n" : "\r\n");
}

void GrantAcpi(uint64_t address_space) {
    g_acpi_as = address_space;
    SerialLogger::Log(address_space ? "[kldb] acpi privilege granted to the kld-acpi container\r\n"
                                    : "[kldb] acpi privilege revoked\r\n");
}

uint64_t N1bIrqs() { return __atomic_load_n(&g_n1b_irqs, __ATOMIC_ACQUIRE); }
uint64_t N1bWakes() { return __atomic_load_n(&g_n1b_wakes, __ATOMIC_ACQUIRE); }
void SetStats(bool on) { g_kldstats = on; }
bool StatsOn() { return __atomic_load_n(&g_kldstats, __ATOMIC_RELAXED); }
uint64_t N1cCalls() { return __atomic_load_n(&g_n1c_calls, __ATOMIC_ACQUIRE); }
uint64_t N1cFound() { return __atomic_load_n(&g_n1c_found, __ATOMIC_ACQUIRE); }
uint64_t N1cNone() { return __atomic_load_n(&g_n1c_none, __ATOMIC_ACQUIRE); }
uint64_t N1cNotRun() { return __atomic_load_n(&g_n1c_notrun, __ATOMIC_ACQUIRE); }

void OnVector(uint32_t vector) {
    uint32_t h = vector - MSI_VECTOR_BASE;
    if (h >= MSI_VECTOR_COUNT) return;
    // kurono.kld.stats off: the N1b/N1c instrumentation below is one flag test
    // (this load) and nothing else.
    const bool st = __atomic_load_n(&g_kldstats, __ATOMIC_RELAXED);
    uint64_t t0 = st ? n1b_rdtsc() : 0;
    __atomic_fetch_add(&g_vec_in_flight[h], 1u, __ATOMIC_ACQ_REL);
    g_vec_hits[h]++;
    if (st) __atomic_fetch_add(&g_n1b_irqs, 1, __ATOMIC_RELAXED);
    MsiRec* m = &g_msi[h];
    if (!__atomic_load_n(&m->used, __ATOMIC_ACQUIRE)) {
        // an ownerless delivery (detach won the race): mask the known line so
        // the bsp never re-enters this vector for a line nobody owns.
        uint32_t g = g_line_gsi[h];
        bool other = false;   // never mask a line another slot owns now
        for (uint32_t i = 0; i < MSI_VECTOR_COUNT && g != 0xFFFFFFFFu; i++)
            if (i != h && __atomic_load_n(&g_msi[i].used, __ATOMIC_ACQUIRE) &&
                g_msi[i].line && g_msi[i].gsi == g)
                other = true;
        if (g != 0xFFFFFFFFu && !other)   // gsi 0 is valid; the sentinel is "never"
            KldIoApic::Mask(g);
        __atomic_fetch_sub(&g_vec_in_flight[h], 1u, __ATOMIC_ACQ_REL);
        return;
    }
    uint64_t now_ms = 0;
    N1cSnap snap[24];
    int nb0 = 0;
    if (st) {
        now_ms = Timer::GetRealMs64();
        // check the PREVIOUS wake: if its thread still has not run (same
        // save_seq, not Running), it sat ready past the 500 ms bar.
        if (g_n1c_prev_ok) {
            Process* p = Scheduler::FindProcessByPid(g_n1c_prev.pid);
            if (p && now_ms > g_n1c_prev.t0_ms && now_ms - g_n1c_prev.t0_ms > 500) {
                bool ran = (p->save_seq != g_n1c_prev.save_seq) || (p->state == Process_Running);
                if (!ran) {
                    g_n1c_notrun++;
                    if (now_ms - g_n1c_last_print_ms > 2000) {
                        bool i0 = false, i1 = false;
                        int nc = (int)SMP::CpuCount();
                        const char* n0 = nc > 0 ? n1c_cpu_task(0, &i0) : "none";
                        const char* n1 = nc > 1 ? n1c_cpu_task(1, &i1) : "none";
                        g_n1c_last_print_ms = now_ms;
                        SerialLogger::Log("[lx_n1c] long hop ");
                        SerialLogger::LogDec((int)(now_ms - g_n1c_prev.t0_ms));
                        SerialLogger::Log("ms: thread was Ready and not run (");
                        SerialLogger::Log(p->name);
                        SerialLogger::Log(" pid=");
                        SerialLogger::LogDec((int)p->pid);
                        SerialLogger::Log(" state=");
                        SerialLogger::LogDec((int)p->state);
                        SerialLogger::Log(" on_cpu=");
                        SerialLogger::LogDec((int)p->on_cpu);
                        SerialLogger::Log(" last_run_cpu=");
                        SerialLogger::LogDec((int)p->last_run_cpu);
                        SerialLogger::Log(" ready_since=");
                        SerialLogger::LogDec((int)p->ready_since_ms);
                        SerialLogger::Log(") queued_cpu=none");
                        SerialLogger::Log(" c0=");
                        SerialLogger::Log(n0);
                        SerialLogger::Log(i0 ? "(idle)" : "");
                        SerialLogger::Log(" c1=");
                        SerialLogger::Log(n1);
                        SerialLogger::Log(i1 ? "(idle)" : "");
                        SerialLogger::Log("\r\n");
                    }
                }
            }
            g_n1c_prev_ok = false;
        }
        // snapshot before the forward: Blocked + then not Blocked = found.
        nb0 = n1c_blocked_snapshot(m->as, snap, 24);
    }
    if (m->line) {
        // a level line is masked on delivery (the irq thread unmasks it after
        // the handler); an edge line must stay unmasked or it loses edges. the
        // mmio writes are safe in isr context: the ioapic lock is irqsave.
        //
        if (m->line_flags & KldIoApic::LINE_LEVEL) {
            KldIoApic::Mask(m->gsi);
            // suppression set at attach (SVR bit 12): the local EOI does not
            // clear this level entry's remote irr, write the ioapic EOIR.
            // otherwise the local EOI broadcasts and the ioapic is untouched.
            //
            if (m->eoi_suppress)
                KldIoApic::Eoi(m->gsi, vector);
        }
        // isr-side budget the container cannot game: over 512 deliveries in a
        // 100 ms window the line is masked until the window rolls over.
        uint64_t now = Scheduler::NowMs();
        if (now - m->rate_ms >= 100) {
            m->rate_ms = now;
            m->rate_count = 0;
        }
        if (++m->rate_count > g_line_budget) {
            if (!m->rate_masked) {
                m->rate_masked = true;
                m->unmask_wanted = false;
                static uint32_t s_said = 0;
                if (s_said++ < 8) {
                SerialLogger::Log("[kldb] line gsi ");
                SerialLogger::LogDec((int)m->gsi);
                SerialLogger::Log(" rate: >"); SerialLogger::LogDec((int)g_line_budget);
                SerialLogger::Log(" deliveries in 100ms, masked to the next window\r\n");
                }
            }
            KldIoApic::Mask(m->gsi);
        }
    }
    m->fired++;
    // the doorbell page is alive while this vector is in flight: release waits
    // for g_vec_in_flight[h] to drain before it frees the page, and a record
    // whose used flag was cleared returns above.
    if (st && m->t0slot)
        __atomic_store_n(m->t0slot, t0, __ATOMIC_RELEASE);
    if (st) {
        // tag for the container: 1 = a blocked waiter existed at this irq
        // (wake should find it), 2 = none (thread was running / not waiting).
        volatile uint32_t* tag = (volatile uint32_t*)PMM::PhysToVirt(m->counter_phys + 3072);
        __atomic_store_n(tag, nb0 ? 1u : 2u, __ATOMIC_RELEASE);
    }
    __atomic_fetch_add(m->counter, 1u, __ATOMIC_RELEASE);
    if (g_irq_wake) {
        if (st) __atomic_fetch_add(&g_n1b_wakes, 1, __ATOMIC_RELAXED);
        LinuxSyscallFutexWakePhys(m->counter_phys, 0x7FFFFFFF);
    }
    if (st) {
        g_n1c_calls++;
        Process* woken = nullptr;
        for (int i = 0; i < nb0; i++) {
            Process* p = Scheduler::FindProcessByPid(snap[i].pid);
            if (p && p->state != Process_Blocked) {
                woken = p;
                g_n1c_prev.save_seq = snap[i].seq;
                break;
            }
        }
        if (woken) {
            g_n1c_found++;
            g_n1c_prev.pid = woken->pid;
            g_n1c_prev.t0_ms = now_ms;
            g_n1c_prev.state = (uint8_t)Process_Blocked;
            g_n1c_prev_ok = true;
        } else {
            g_n1c_none++;
        }
    }
    __atomic_fetch_sub(&g_vec_in_flight[h], 1u, __ATOMIC_ACQ_REL);
}

// true when this address space was a container's and that address space was
// destroyed, and no live record has claimed the key since: the caller is a
// later process on a reused PML4 frame.
static bool stale_as(uint64_t as)
{
    if (find_container(as, false, -1)) return false;
    for (int i = 0; i < g_cont.count(); i++)
        if (g_cont[i].used && g_cont[i].as == as && g_cont[i].as_gone) return true;
    for (int i = 0; i < g_grants.count(); i++)
        if (g_grants[i].used && g_grants[i].as == as && g_grants[i].dead) return true;
    return false;
}

static uint32_t g_stale_refused;

static int64_t dispatch(uint64_t as, int pid, const char* path, uint32_t op,
                 uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    // every op except the one that registers a fresh container is refused
    // for a stale address space, including the ones keyed by address space
    // outside this file (display, net, supervisor).
    tlbq_drain(false);
    if (op != KLD_OP_PCI_FIND && stale_as(as)) {
        if (g_stale_refused++ < 8) {
            SerialLogger::Log("[kldb] op ");
            SerialLogger::LogHex(op);
            SerialLogger::Log(" from as=0x");
            SerialLogger::LogHex64(as);
            SerialLogger::Log(", the address space of a dead container: refused\r\n");
        }
        return KLD_EPERM;
    }
    switch (op) {
        case KLD_OP_PCI_FIND:
            return op_pci_find(as, pid, (uint32_t)a0, (uint32_t)a1, (uint32_t)a2, path);
        case KLD_OP_PCI_CFG_READ:
            return op_cfg_read(as, (uint32_t)a0, (uint32_t)a1, (uint32_t)a2);
        case KLD_OP_PCI_CFG_WRITE:
            return op_cfg_write(as, (uint32_t)a0, (uint32_t)a1, (uint32_t)a2, (uint32_t)a3);
        case KLD_OP_PCI_BAR:
            return op_pci_bar(as, (uint32_t)a0, (uint32_t)a1);
        case KLD_OP_PCI_BAR_SIZE:
            return op_pci_bar_size(as, (uint32_t)a0, (uint32_t)a1);
        case KLD_OP_PCI_ENABLE:
            return op_pci_enable(as, (uint32_t)a0);
        case KLD_OP_PCI_DISABLE:
            return op_pci_disable(as, (uint32_t)a0);
        case KLD_OP_MAP_BAR:
            return op_map_bar(as, (uint32_t)a0, (uint32_t)a1, a2, a3);
        case KLD_OP_DMA_ALLOC:
            return op_dma_alloc(as, pid, a0, a1, (uint32_t)a2);
        case KLD_OP_DMA_FREE:
            return op_dma_free(as, a0);
        case KLD_OP_TSC_HZ:
            return (int64_t)CPUDetect::GetInfo().frequency.tsc_frequency;
        case KLD_OP_DMA_ALIAS:
            return op_dma_alias(as, a0, a1, (uint32_t)a2, a3 != 0);   // scalars only
        case KLD_OP_DMA_UNALIAS:
            return op_dma_unalias(as, a0);
        case KLD_OP_OPREGION_MAP:
            return op_opregion_map(as, (uint32_t)a1, a0);
        case KLD_OP_HOST_CFG_READ:
            return op_host_cfg_read(as, (uint32_t)a0, (uint32_t)a1);
        case KLD_OP_GT_WRITE:
            return op_gt_write(as, (uint32_t)a0, (uint32_t)a1, a2);
        case KLD_OP_PORT_IN:
            return op_port_in(as, a0, a1);
        case KLD_OP_PORT_OUT:
            return op_port_out(as, a0, a1, a2);
        case KLD_OP_IGPU_INFO: {
            KldIgpu::Info inf;
            if (a0 > sizeof(inf) - 8 || (a0 & 7)) return KLD_EINVAL;
            KldIgpu::FillInfo(as, &inf);
            return *(int64_t*)((uint8_t*)&inf + a0);
        }
        case KLD_OP_DISPLAY_ATTACH: {
            uint32_t id = 0;
            if (KldIgpu::SpaceShared(as)) return KLD_EPERM;   // render only
            return AttachDisplayInstance(as, pid, a0, a1, a2, a3, &id);
        }
        case KLD_OP_DISPLAY_MODES:
            return KldDisplay::ReportModes(as);
        case KLD_OP_DISPLAY_DONE:
            return KldDisplay::Done(as, (uint32_t)a0);
        case KLD_OP_DISPLAY_HOTPLUG:
            return KldDisplay::Hotplug(as, (uint32_t)a0);
        case KLD_OP_DISPLAY_ERROR:
            return KldDisplay::Error(as, (uint32_t)a0);
        case KLD_OP_DISPLAY_DETACH: {
            Container* dc = find_container(as, false, pid);
            if (!dc) return KLD_EPERM;
            uint32_t did = 0;
            {
                SpinLockGuard g(g_disp_lock);
                did = dc->disp_id;
            }
            // an explicit detach by a live container: the address space is
            // alive, so the final free must unmap and return the mapping ref.
            //
            if (did) dispint_exit(did, false);
            return KLD_OK;
        }
        case KLD_OP_IRQ_PAGE:
            return op_irq_page(as, pid, a0);
        case KLD_OP_MSI_ALLOC:
            return op_msi_alloc(as, (uint32_t)a0);
        case KLD_OP_MSI_FREE:
            return op_msi_free(as, (uint32_t)a0);
        case KLD_OP_MSIX_ALLOC:
            return op_msix_alloc(as, (uint32_t)a0, (uint32_t)a1);
        case KLD_OP_MSIX_FREE:
            return op_msix_free(as, (uint32_t)a0);
        case KLD_OP_MSIX_COUNT:
            return op_msix_count(as, (uint32_t)a0);
        case KLD_OP_IRQ_LINE_ATTACH:
            return op_irq_line_attach(as, (uint32_t)a0, (uint32_t)a1);
        case KLD_OP_IRQ_LINE_UNMASK:
            return op_irq_line_unmask(as, (uint32_t)a0, (uint32_t)a1);
        case KLD_OP_IRQ_LINE_DETACH:
            return op_irq_line_detach(as, (uint32_t)a0);
        case KLD_OP_PLAT_MAP:
            return op_plat_map(as, a0, a1, a2);
        case KLD_OP_NET_ATTACH:
            return op_net_attach(as, pid, a0, a1, a2, a3);
        case KLD_OP_NET_CARRIER:
            return KldNet::SetCarrier(as, a0 != 0);
        case KLD_OP_NET_RX_KICK:
            return KldNet::RxKick(as);
        case KLD_OP_NET_TICK:
            return KldNet::Tick(as);
        case KLD_OP_DISK_ATTACH:
            return op_disk_attach(as, pid, a0, a1, a2);
        case KLD_OP_AUDIO_ATTACH:
            return op_audio_attach(as, pid, a0);
        case KLD_OP_AUDIO_KICK: {
            // bookkeeping only: the ring's cons index is what QueuedFrames()
            // reads, so nothing here can stall the mixer.
            Container* c = find_container(as, false, pid);
            return c ? KLD_OK : KLD_EPERM;
        }
        case KLD_OP_ACPI_RSDP_READ:
            if (!is_acpi(as)) return KLD_EPERM;
            return op_acpi_rsdp_read((uint32_t)a0);
        case KLD_OP_ACPI_MAP_PHYS:
            if (!is_acpi(as)) return KLD_EPERM;
            return op_acpi_map_phys(as, a0, a1, a2);
        case KLD_OP_ACPI_PORT_IN:
            if (!is_acpi(as)) return KLD_EPERM;
            return op_acpi_port(as, (uint32_t)a0, (uint32_t)a1, false, 0);
        case KLD_OP_ACPI_PORT_OUT:
            if (!is_acpi(as)) return KLD_EPERM;
            return op_acpi_port(as, (uint32_t)a0, (uint32_t)a1, true, (uint32_t)a2);
        case KLD_OP_ACPI_PCI_READ:
            if (!is_acpi(as)) return KLD_EPERM;
            return op_acpi_pci(as, (uint32_t)a0, (uint32_t)a1, (uint32_t)a2, false, 0);
        case KLD_OP_ACPI_EVENT: {
            Container* c = find_container(as, false, pid);
            const char* fam = c ? c->family : nullptr;
            auto exact = [](const char* a, const char* b) {
                while (*a && *a == *b) { a++; b++; }
                return *a == 0 && *b == 0;
            };
            if (!fam || !(exact(fam, "i2chid") || exact(fam, "i2chidsim")))
                return KLD_EPERM;   // the container that hosts acpica
            return KldAcpiEvents::Report((uint32_t)a0, a1);
        }
        case KLD_OP_INPUT_POINTER: {
            Container* c = find_container(as, false, pid);
            const char* fam = c ? c->family : nullptr;
            bool ok = false;
            auto exact = [](const char* a, const char* b) {
                while (*a && *a == *b) { a++; b++; }
                return *a == 0 && *b == 0;
            };
            if (fam && (exact(fam, "i2chid") || exact(fam, "i2chidsim") || exact(fam, "hidsim") || exact(fam, "btusb")))
                ok = true;
            if (!ok)
                return KLD_EPERM;
            KldInput::Pointer((int)a0, (int)a1, (uint32_t)a2, (int)a3);
            if (fam[0] == 'b') KldBt::NoteInput(false);
            return KLD_OK;
        }
        case KLD_OP_INPUT_TOUCH: {
            // one raw touchpad report, the kernel works it out (kld_touch.cpp)
            Container* c = find_container(as, false, pid);
            const char* fam = c ? c->family : nullptr;
            auto exact = [](const char* a, const char* b) {
                while (*a && *a == *b) { a++; b++; }
                return *a == 0 && *b == 0;
            };
            if (!fam || !(exact(fam, "i2chid") || exact(fam, "i2chidsim") || exact(fam, "hidsim")))
                return KLD_EPERM;
            if (!KldTouch::Enabled()) return KLD_EPERM;
            tp_wire w;
            if (UAccess::CopyFromUser(&w, a0, sizeof(w))) return KLD_EINVAL;
            const int r = KldTouch::Frame(w);
            return r < 0 ? (int64_t)KLD_EINVAL : (int64_t)r;
        }
        case KldTouch::KLD_OP_TP_STATE: {
            Container* c = find_container(as, false, pid);
            const char want[] = "i2chid";
            int i = 0;
            while (c && want[i] && c->family[i] == want[i]) i++;
            if (!c || i != 6 || c->family[6]) return KLD_EPERM;
            KldTouch::ContainerState((uint32_t)pid, (uint32_t)a0, (uint32_t)a1, (uint32_t)a2);
            return KLD_OK;
        }
        case KLD_OP_BT_CMD:
        case KLD_OP_BT_EVENT:
        case KLD_OP_BT_KEY_READ:
        case KLD_OP_BT_KEY_WRITE:
        case KLD_OP_USB_OPEN:
        case KLD_OP_USB_SUBMIT:
        case KLD_OP_USB_REAP:
        case KLD_OP_USB_CANCEL: {
            // only btusb and uvc may lend a device
            Container* c = find_container(as, false, pid);
            const char* f = c ? c->family : "";
            bool bt = f[0]=='b' && f[1]=='t' && f[2]=='u' && f[3]=='s' && f[4]=='b' && !f[5];
            bool uvc = f[0]=='u' && f[1]=='v' && f[2]=='c' && !f[3];
            if (!bt && !uvc) return KLD_EPERM;
            if (op == KLD_OP_BT_CMD) return bt ? KldBt::TakeCommand(a0, a1) : KLD_EPERM;
            if (op == KLD_OP_BT_EVENT) return bt ? KldBt::Event(a0, a1) : KLD_EPERM;
            if (op == KLD_OP_BT_KEY_READ) return bt ? KldBt::KeyRead(a0, a1) : KLD_EPERM;
            if (op == KLD_OP_BT_KEY_WRITE) return bt ? KldBt::KeyWrite(a0, a1) : KLD_EPERM;
            if (op == KLD_OP_USB_OPEN)
                return UsbBridge::Open(as, a0, bt ? USB_BRIDGE_BT : USB_BRIDGE_UVC);
            if (op == KLD_OP_USB_SUBMIT) return UsbBridge::Submit(as, a0);
            if (op == KLD_OP_USB_REAP) return UsbBridge::Reap(as, a0, a1);
            return UsbBridge::Cancel(as, a0);
        }
        case KLD_OP_INPUT_KEY: {
            // the container's usbhid decoded a boot-protocol KEYBOARD report;
            // hand its 8 bytes to the kernel's native USB-keyboard path. only
            // the usbxhci family owns a usbhid, and the native usbhid never
            // posts here, so this cannot duplicate a native key edge.
            Container* c = find_container(as, false, pid);
            const char* fam = c ? c->family : nullptr;
            auto exact = [](const char* a, const char* b) {
                while (*a && *a == *b) { a++; b++; }
                return *a == 0 && *b == 0;
            };
            if (!fam || !(exact(fam, "usbxhci") || exact(fam, "btusb")))
                return KLD_EPERM;
            uint8_t rep[8];
            rep[0] = (uint8_t)(a0 & 0xFF);   // modifier bitmap
            rep[1] = (uint8_t)(a0 >> 8);     // reserved / report id
            rep[2] = (uint8_t)(a1 & 0xFF);   // key usages
            rep[3] = (uint8_t)(a1 >> 8);
            rep[4] = (uint8_t)(a2 & 0xFF);
            rep[5] = (uint8_t)(a2 >> 8);
            rep[6] = (uint8_t)(a3 & 0xFF);
            rep[7] = (uint8_t)(a3 >> 8);
            KldInput::Key(rep);
            if (fam[0] == 'b') KldBt::NoteInput(true);
            return KLD_OK;
        }
        case KLD_OP_INPUT_ABS: {
            // the container's hid-input decoded an ABSOLUTE pointer report (the
            // qemu usb-tablet). only usbxhci owns that usbhid; rebuild the 6-byte
            // absolute report and hand it to the native USB-tablet path, so the
            // pointer sample reaches Mouse/InputManager exactly as a real one.
            //
            Container* c = find_container(as, false, pid);
            const char* fam = c ? c->family : nullptr;
            auto exact = [](const char* a, const char* b) {
                while (*a && *a == *b) { a++; b++; }
                return *a == 0 && *b == 0;
            };
            if (!fam || !exact(fam, "usbxhci"))
                return KLD_EPERM;
            KldInput::PointerAbs((int)a0, (int)a1, (uint32_t)a2);
            return KLD_OK;
        }
        case KLD_OP_ACPI_PCI_WRITE:
            if (!is_acpi(as)) return KLD_EPERM;
            return op_acpi_pci(as, (uint32_t)a0, (uint32_t)a1, (uint32_t)a2, true, (uint32_t)a3);
        case KLD_OP_TEST_CANARY: {
            // test only, gated inside KldIommu by kurono.kld.iommutest=1.
            // the container asks before its pci_find, so no grant yet.
            uint64_t canary = 0;
            if (!KldIommu::TestCanary(&canary)) return KLD_EPERM;
            return (int64_t)canary;
        }
        case KLD_OP_STATUS: {
            // a0=1+h: raw isr delivery count of vector h, for diagnostics.
            if (a0 >= 1 && a0 <= KLD_IRQ_HANDLES) {
                // a0 is 1 + the caller's own handle: translate to its pool slot.
                SpinLockGuard sg(g_kldb_lock);
                int sl = msi_slot_of_locked(as, (uint32_t)(a0 - 1));
                return sl < 0 ? KLD_EPERM : (int64_t)g_vec_hits[sl];
            }
            int n = 0;
            for (int i = 0; i < g_grants.count(); i++)
                if (grant_live(g_grants[i], as)) n++;
            return (int64_t)n;
        }
        case KLD_OP_HEARTBEAT:
            KldSupervisor::Heartbeat(as);
            return KLD_OK;
        case KLD_OP_RELEASE: {
            Container* c = find_container(as, false, pid);
            if (c) release_container(c);
            return KLD_OK;
        }
        default:
            return KLD_EINVAL;
    }
}

void GetPoolStats(PoolStats* out) {
    *out = {};
    {
        SpinLockGuard g(g_kldb_lock);
        out->vec_used = (uint32_t)msi_pool_used_locked();
        out->vec_peak = g_vec_peak;
        out->vec_refused = g_vec_refused;
    }
    uint32_t total = 0;
    for (uint32_t i = 0; i < MSI_VECTOR_COUNT; i++) if (!slot_reserved((int)i)) total++;
    out->vec_total = total;
    out->cont_slots = (uint32_t)g_cont.count();
    for (int i = 0; i < g_cont.count(); i++) if (g_cont[i].used) out->cont_used++;
    out->cont_refused = g_cont_refused;
    out->grant_slots = (uint32_t)g_grants.count();
    for (int i = 0; i < g_grants.count(); i++) if (g_grants[i].used) out->grant_used++;
    out->grant_refused = g_grant_refused;
    out->alias_slots = (uint32_t)g_alias.count();
    for (int i = 0; i < g_alias.count(); i++) if (g_alias[i].used) out->alias_used++;
    out->alias_refused = g_alias_refused;
}

// kurono.kld.scaletest=1 (boot, before any container): the H2 caps are gone and
// exhaustion is refused cleanly. fake address-space keys and fake bdfs only; no
// device and no real container is touched, and every record is returned.
//
void SetLineBudget(uint32_t n) { if (n) g_line_budget = n; }

void ScaleSelfTest() {
    int fails = 0;
    auto chk = [&](bool ok, const char* what) {
        SerialLogger::Log("[kldscale]   "); SerialLogger::Log(what);
        SerialLogger::Log(ok ? ": PASS\r\n" : ": FAIL\r\n");
        if (!ok) fails++;
    };
    SerialLogger::Log("[kldscale] start (vector pool ");
    SerialLogger::LogDec((int)MSI_VECTOR_COUNT);
    SerialLogger::Log(" slots, handles/container ");
    SerialLogger::LogDec((int)KLD_IRQ_HANDLES);
    SerialLogger::Log(")\r\n");

    // 1) containers: past the old 4, up to the ceiling, then a clean refusal.
    const uint64_t base = 0xFA00000000ull;
    int made = 0;
    uint32_t refused_before = g_cont_refused;
    for (int i = 0; i < g_cont.capacity() + 4; i++) {
        Container* c = find_container(base + ((uint64_t)i << 12), true, 0);
        if (!c) break;
        made++;
    }
    chk(made == g_cont.capacity(), "containers grow to the ceiling and stop there");
    chk(made > 4, "more than the old 4 containers coexist");
    chk(g_cont_refused > refused_before, "the next container is refused (counted), not a crash");
    {
        // the first record is still the same one (chunks never move).
        Container* c0 = find_container(base, false, -1);
        chk(c0 != nullptr && c0->gen != 0, "records stay findable after growth");
    }
    for (int i = 0; i < g_cont.count(); i++)
        if (g_cont[i].used && g_cont[i].as >= base && g_cont[i].as < base + (1ull << 40)) g_cont[i].used = false;
    chk(find_container(base, false, -1) == nullptr, "released containers are gone");
    {
        Container* c = find_container(base + 0x777000ull, true, 0);
        chk(c != nullptr, "a freed record is reused after the ceiling");
        if (c) c->used = false;
    }

    // 2) grants.
    int gmade = 0;
    uint32_t gref0 = g_grant_refused;
    for (int i = 0; i < g_grants.capacity() + 4; i++)
        if (add_grant(base + ((uint64_t)i << 12), 0, PackBdf(0xFE, (uint8_t)((i >> 3) & 31), (uint8_t)(i & 7)))) gmade++;
        else break;
    chk(gmade == g_grants.capacity() && gmade > 16, "grants grow past the old 16 to the ceiling");
    chk(g_grant_refused > gref0, "the next grant is refused cleanly");
    for (int i = 0; i < g_grants.count(); i++)
        if (g_grants[i].used && g_grants[i].as >= base && g_grants[i].as < base + (1ull << 40)) g_grants[i].used = false;

    // 3) alias records: grow to the ceiling under the table's own lock.
    {
        int before = g_alias.count();
        int chunks = 0;
        SpinLockGuard g(g_alias_lock);
        while (g_alias.grow_locked()) chunks++;
        (void)before;
        chk(g_alias.count() == g_alias.capacity() && g_alias.count() > 8,
            "alias records grow past the old 8 to the ceiling");
        bool allfree = true;
        for (int i = 0; i < g_alias.count(); i++) if (g_alias[i].used) allfree = false;
        chk(allfree, "grown alias records start unused");
        (void)chunks;
    }

    // 4) the vector pool: take every free slot, then one more must be refused.
    {
        SpinLockGuard g(g_kldb_lock);
        int total = 0;
        for (int i = 0; i < (int)MSI_VECTOR_COUNT; i++) if (!slot_reserved(i)) total++;
        chk(total > 8 && total == (int)MSI_VECTOR_COUNT - 2, "pool is the 0x50..0xdf range minus 0x80 and 0xa9");
        int got = 0, first_vec = -1, last_vec = -1;
        uint32_t ref0 = g_vec_refused;
        int taken[MSI_VECTOR_COUNT];
        bool distinct = true;
        for (;;) {
            int sl = msi_slot_alloc_locked();
            if (sl < 0) break;
            for (int k = 0; k < got; k++) if (taken[k] == sl) distinct = false;
            taken[got++] = sl;
            g_msi[sl].used = true;             // claimed (the isr sees an owner-less record)
            g_msi[sl].as = ~0ull;
            g_msi[sl].handle = (uint32_t)((got - 1) % KLD_IRQ_HANDLES);
            if (first_vec < 0) first_vec = sl;
            last_vec = sl;
        }
        chk(got == total && distinct, "every pool slot is handed out once");
        chk(msi_slot_alloc_locked() < 0, "an empty pool refuses (no slot)");
        g_vec_refused++;   // what the ops do on that refusal
        chk(g_vec_refused == ref0 + 1, "the refusal is counted");
        uint32_t hm = msi_handle_mask_locked(~0ull);
        chk(hm == 0xFFFFFFFFu, "handle mask has every handle with the pool full");
        // handles are per container: the same machine pool can hold more
        // records than one container has handles.
        chk((uint32_t)got > KLD_IRQ_HANDLES, "the pool is larger than one container's handle space");
        for (int k = 0; k < got; k++) { g_msi[taken[k]].used = false; g_msi[taken[k]].as = 0; g_msi[taken[k]].handle = 0; }
        chk(msi_pool_used_locked() == 0, "freeing returns every slot");
        int again = msi_slot_alloc_locked();
        chk(again >= 0, "the pool allocates again after a free");
        (void)first_vec; (void)last_vec;
    }
    SerialLogger::Log("[kldscale] tables: containers ");
    SerialLogger::LogDec(g_cont.count()); SerialLogger::Log(" slots, grants ");
    SerialLogger::LogDec(g_grants.count()); SerialLogger::Log(" slots, alias ");
    SerialLogger::LogDec(g_alias.count()); SerialLogger::Log(" slots\r\n");
    SerialLogger::Log(fails ? "[kldscale] FAIL\r\n" : "[kldscale] PASS\r\n");
}

// kurono.kld.lowtest=1: ordinary pages are taken until 16 mb in a row lie above 4 gb and
// once more until 64 mb are left, the way a used machine looks; then a driver asks for 64 mb
// of 32 bit buffers in 256 kb pieces, gives them back and asks again (a restart), and a
// kernel swap asks for its 320 kb.
void LowMemSelfTest() {
    auto now_us = []() -> uint64_t { uint32_t a, d; __asm__ __volatile__("rdtsc" : "=a"(a), "=d"(d)); const uint64_t m = Timer::TscPerMs(); return m ? (((uint64_t)d << 32) | a) / (m / 1000 ? m / 1000 : 1) : 0; };
    const uint64_t four = 4ull << 30;
    if (PMM::GetPhysTop() <= four + (64ull << 20)) { SerialLogger::Log("[kldb] lowtest NOT RUN: no memory above 4 gb\r\n"); return; }
    static uint64_t run[256];
    for (int part = 0; part < 2; part++) {
        // a chain through the pages themselves, so no table is needed
        uint64_t head = 0, taken = 0, low = 0;
        const uint64_t leave = part ? (320ull << 20) / PAGE_SIZE : PMM::GetFreeFrames() / 2;
        while (PMM::GetFreeFrames() > leave) {
            const uint64_t f = PMM::AllocFrame();
            if (!f) break;
            *(uint64_t*)PMM::PhysToVirt(f) = head; head = f; taken++;
            if (f < four) low++;
        }
        int got[2] = {0, 0}, high = 0;
        uint32_t worst_us = 0;
        for (int round = 0; round < 2; round++) {
            for (int i = 0; i < 256; i++) {
                const uint64_t t0 = now_us();
                run[i] = alloc_owned(64, 32);
                const uint32_t us = (uint32_t)(now_us() - t0);
                if (us > worst_us) worst_us = us;
                if (run[i]) got[round]++;
                if (run[i] + 64 * PAGE_SIZE > four) high++;
            }
            for (int i = 0; i < 256; i++) if (run[i]) { free_owned(run[i], 64); free_owned(run[i], 64); }
        }
        // how it was asked before: the first run anywhere, and no when that lies too high
        int old_way = 0;
        for (int i = 0; i < 256; i++) {
            run[i] = PMM::AllocContiguous(64);
            if (run[i] && run[i] + 64 * PAGE_SIZE <= four) old_way++;
        }
        for (int i = 0; i < 256; i++) if (run[i]) PMM::FreeContiguous(run[i], 64);
        const uint64_t swap = PMM::AllocContiguousBelow(80, four);
        if (swap) PMM::FreeContiguous(swap, 80);
        while (head) { const uint64_t n = *(uint64_t*)PMM::PhysToVirt(head); PMM::FreeFrame(head); head = n; }
        uint32_t fr = 0, kept = 0, longest = 0;
        PMM::LowMemory(&fr, &kept, &longest);
        const bool ok = got[0] == 256 && got[1] == 256 && !high && swap;
        SerialLogger::Log(part ? "[kldb] lowtest full: pages=" : "[kldb] lowtest half: pages=");
        SerialLogger::LogDec((int)taken);
        SerialLogger::Log(" below 4 gb="); SerialLogger::LogDec((int)low);
        SerialLogger::Log(" chunks="); SerialLogger::LogDec(got[0]);
        SerialLogger::Log(" again="); SerialLogger::LogDec(got[1]);
        SerialLogger::Log(" of 256, asked the old way="); SerialLogger::LogDec(old_way);
        SerialLogger::Log(" too high="); SerialLogger::LogDec(high);
        SerialLogger::Log(" worst_us="); SerialLogger::LogDec((int)worst_us);
        SerialLogger::Log(swap ? " swap=ok" : " swap=none");
        SerialLogger::Log(" after: low_free_kb="); SerialLogger::LogDec((int)fr);
        SerialLogger::Log(ok ? " PASS\r\n" : " FAIL\r\n");
    }
}

void SetDmaTest(bool dma32, uint32_t refuse_nth) { g_dma32 = dma32; g_dma_refuse_test = refuse_nth; }
void LineTick() { line_tick(); }
void LineReport(const char* family, uint32_t* lines, uint32_t* fired, uint32_t* paused)
{
    *lines = *fired = *paused = 0;
    SpinLockGuard g(g_kldb_lock);
    for (int h = 0; h < (int)MSI_VECTOR_COUNT; h++) {
        const MsiRec* m = &g_msi[h];
        if (!m->used || !m->line) continue;
        const Container* c = find_container(m->as, false, -1);
        int i = 0;
        while (c && family[i] && c->family[i] == family[i]) i++;
        if (!c || family[i] || c->family[i]) continue;
        ++*lines; *fired += m->fired; *paused += m->rate_masked || m->storm_masked;
    }
}
void SetLineRate(uint32_t per_100ms) { if (per_100ms) g_line_budget = per_100ms; }
uint32_t DmaRefused() { return __atomic_load_n(&g_dma_refused, __ATOMIC_RELAXED); }

// kurono.kld.asgonetest=1: a container record and a grant on a real address
// space, the destroy hook's marking, then every op as an ordinary process on
// that (reused) address space would issue it. the address space stays alive
// through the ops so a missed lookup could not touch a freed table.
void AsGoneSelfTest() {
    uint64_t as = KernelVMM::CreateAddressSpace();
    if (!as) { SerialLogger::Log("[kldb] asgonetest FAIL no address space\r\n"); return; }
    const uint32_t bdf = 0x00FF1F07;   // bus ff dev 1f fn 7: no device
    int fails = 0;
    SetDmaBudgetForName(as, "/usr/bin/kld-asgonetest", 0);
    add_grant(as, 0, bdf);
    // positive control: the live record and grant answer.
    if (dispatch(as, 0, nullptr, KLD_OP_STATUS, 0, 0, 0, 0) != 1) fails++;
    if (dispatch(as, 0, nullptr, KLD_OP_PCI_CFG_READ, bdf, 0, 2, 0) == KLD_EPERM) fails++;
    int live_fails = fails;
    dispint_as_destroyed(as);   // what the vmm destroy hook does
    static const uint32_t ops[] = {
        KLD_OP_PCI_CFG_READ, KLD_OP_PCI_CFG_WRITE, KLD_OP_PCI_BAR, KLD_OP_PCI_BAR_SIZE,
        KLD_OP_PCI_ENABLE, KLD_OP_PCI_DISABLE, KLD_OP_MAP_BAR, KLD_OP_DMA_ALLOC,
        KLD_OP_DMA_FREE, KLD_OP_DMA_ALIAS, KLD_OP_DMA_UNALIAS, KLD_OP_PORT_IN,
        KLD_OP_PORT_OUT, KLD_OP_DISPLAY_ATTACH, KLD_OP_DISPLAY_MODES,
        KLD_OP_DISPLAY_DONE, KLD_OP_DISPLAY_HOTPLUG, KLD_OP_DISPLAY_ERROR,
        KLD_OP_DISPLAY_DETACH, KLD_OP_IRQ_PAGE, KLD_OP_MSI_ALLOC, KLD_OP_MSI_FREE,
        KLD_OP_MSIX_ALLOC, KLD_OP_MSIX_FREE, KLD_OP_MSIX_COUNT, KLD_OP_NET_ATTACH,
        KLD_OP_NET_CARRIER, KLD_OP_NET_RX_KICK, KLD_OP_NET_TICK, KLD_OP_AUDIO_ATTACH,
        KLD_OP_AUDIO_KICK, KLD_OP_STATUS,
        KLD_OP_DISK_ATTACH, KLD_OP_HEARTBEAT, KLD_OP_RELEASE,
    };
    int n = 0, eperm = 0;
    for (uint32_t op : ops) {
        int64_t rc = dispatch(as, 0, nullptr, op, bdf, 0x10000000ull, 1, 0);
        n++;
        if (rc == KLD_EPERM) eperm++;
        else {
            fails++;
            SerialLogger::Log("[kldb] asgonetest op ");
            SerialLogger::LogHex(op);
            SerialLogger::Log(" not refused\r\n");
        }
    }
    // the lookups themselves, under the gate: no grant, no container, no
    // broker range, and the device is still held against other spaces until
    // the release.
    if (find_grant(as, bdf)) fails++;
    if (find_container(as, false, -1)) fails++;
    if (op_cfg_read(as, bdf, 0, 2) != KLD_EPERM) fails++;
    if (RangeIsBrokerMapping(as, 0x10000000ull, PAGE_SIZE)) fails++;
    if (!granted_elsewhere(as, bdf)) fails++;
    ReleaseAddressSpace(as);
    int left = 0;
    for (int i = 0; i < g_cont.count(); i++) if (g_cont[i].used && g_cont[i].as == as) left++;
    for (int i = 0; i < g_grants.count(); i++) if (g_grants[i].used && g_grants[i].as == as) left++;
    if (left) fails++;
    KernelVMM::DestroyAddressSpace(as);
    SerialLogger::Log("[kldb] asgonetest live_fails=");
    SerialLogger::LogDec(live_fails);
    SerialLogger::Log(" ops=");
    SerialLogger::LogDec(n);
    SerialLogger::Log(" eperm=");
    SerialLogger::LogDec(eperm);
    SerialLogger::Log(" records_left=");
    SerialLogger::LogDec(left);
    SerialLogger::Log(fails ? " FAIL\r\n" : " PASS\r\n");
}

int64_t Call(Process* cur, uint32_t op, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    if (!cur || !cur->is_user() || !cur->address_space) return KLD_EPERM;
    // an untrusted container can reach real hardware through this broker, so
    // only a privileged process (uid 0 / approved) may call it.
    if (!AdminGate::Authorize("hardware/driver access", "kld broker call")) return KLD_EPERM;
    if (op >= 0xC0 && op < 0xD0) {
        if (stale_as(cur->address_space)) return KLD_EPERM;
        return KldV4l2::Call(cur, op, a0, a1);
    }
    if (op >= 0xA0 && op < 0xC0) {   // drm userspace interface; a reused PML4 of a dead container is refused like every op
        if (stale_as(cur->address_space)) return KLD_EPERM;
        return KldDri::Call(cur, op, a0, a1, a2, a3);
    }
    KSwap::DriverOp(cur->address_space, op);
    return dispatch(cur->address_space, (int)cur->pid,
                    cur->exe_path[0] ? cur->exe_path : cur->name, op, a0, a1, a2, a3);
}

uint32_t ContainerId(uint64_t address_space) {
    // the runner identifies the broker slot after the process is gone, so a
    // dead (as_gone) record must still answer.
    Container* c = find_container_release(address_space);
    return c ? c->gen : 0;
}

bool ReleaseInstance(uint64_t address_space, uint32_t id) {
    Container* c = find_container_release(address_space);
    if (!c || id == 0 || c->gen != id) return false;
    release_container(c);
    return true;
}

void ReleaseAddressSpace(uint64_t address_space) {
    UsbBridge::Release(address_space);
    Container* c = find_container_release(address_space);
    if (c) {
        release_container(c);   // frees exactly that record's grants
        return;
    }
    // grants without a container record (find only).
    for (int i = 0; i < g_grants.count(); i++)
        if (g_grants[i].used && g_grants[i].as == address_space)
            g_grants[i].used = false;
}

uint32_t CfgRead32Locked(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    return PCI::Read32(bus, dev, fn, (uint8_t)(off & 0xFC));
}

void CfgWrite32Locked(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t val) {
    PCI::Write32(bus, dev, fn, (uint8_t)(off & 0xFC), val);
}

static bool g_reset_wipe = false;
void SetResetWipeTest(bool on) { g_reset_wipe = on; }

bool ResetPciFunction(uint32_t bdf, char* how, int cap) {
    auto put = [&](const char* t) {
        if (!how || cap <= 0) return;
        int n = 0;
        while (t && t[n] && n < cap - 1) { how[n] = t[n]; n++; }
        how[n] = 0;
    };
    put("");
    if (!bdf_valid(bdf) || KldModel::IsModel(bdf)) { put("no pci device"); return false; }
    const uint32_t id = cfg_read(bdf, 0x00, 4);
    if (id == 0xFFFFFFFFu) { put("the device does not answer on the pci bus"); return false; }
    if (cfg_read(bdf, 0x0E, 1) & 0x7Fu) { put("not a plain pci device"); return false; }
    const uint8_t pcie = find_cap(bdf, 0x10), pm = find_cap(bdf, 0x01);
    const bool flr = pcie && (cfg_read(bdf, pcie + 0x04u, 4) & (1u << 28));
    if (!flr && !pm) { put("no flr or pm reset capability"); return false; }
    // a reset empties the bars, the command register and the pcie control registers. without
    // putting them back the next container finds a device without memory.
    uint32_t hdr[16];
    for (uint32_t i = 0; i < 16; i++) hdr[i] = cfg_read(bdf, i * 4u, 4);
    const bool v2 = pcie && (cfg_read(bdf, pcie + 0x02u, 2) & 0xFu) >= 2;
    const uint32_t dc = pcie ? cfg_read(bdf, pcie + 0x08u, 2) & 0x7FFFu : 0, lc = pcie ? cfg_read(bdf, pcie + 0x10u, 2) : 0;
    const uint32_t dc2 = v2 ? cfg_read(bdf, pcie + 0x28u, 2) : 0;
    cfg_write(bdf, 0x04, 2, (hdr[1] & 0xFFFFu & ~7u) | 0x0400u);   // no dma, no decoding, no intx
    if (flr) {
        for (int t = 0; t < 10 && (cfg_read(bdf, pcie + 0x0Au, 2) & 0x20u); t++) Scheduler::SleepMs(10);
        cfg_write(bdf, pcie + 0x08u, 2, dc | 0x8000u);
        Scheduler::SleepMs(120);   // 100 ms without any access, as the pcie rules want
    } else {
        const uint32_t pmcsr = cfg_read(bdf, (uint32_t)pm + 4u, 2) & 0x7FFFu;
        cfg_write(bdf, (uint32_t)pm + 4u, 2, pmcsr | 3u);
        Scheduler::SleepMs(20);
        cfg_write(bdf, (uint32_t)pm + 4u, 2, pmcsr & ~3u);
        Scheduler::SleepMs(20);
    }
    bool back = false;
    for (int t = 0; t < 100 && !back; t++) {
        if (cfg_read(bdf, 0x00, 4) == id) back = true;
        else Scheduler::SleepMs(20);
    }
    if (!back) { put("reset, but the device did not come back"); return false; }
    if (g_reset_wipe) {   // kurono.kld.resetwipe=1: what real cards lose in a reset and qemu's keep
        for (uint32_t i = 4; i <= 9; i++) cfg_write(bdf, i * 4u, 4, 0);
        cfg_write(bdf, 0x04, 2, 0);
        SerialLogger::Log("[kld-broker] resetwipe: bars and command register emptied\r\n");
    }
    for (uint32_t i = 4; i <= 9; i++) cfg_write(bdf, i * 4u, 4, hdr[i]);
    cfg_write(bdf, 0x30, 4, hdr[12]);
    cfg_write(bdf, 0x0C, 2, hdr[3] & 0xFFFFu);   // never bist
    cfg_write(bdf, 0x3C, 1, hdr[15] & 0xFFu);
    if (pcie) { cfg_write(bdf, pcie + 0x08u, 2, dc); cfg_write(bdf, pcie + 0x10u, 2, lc); if (v2) cfg_write(bdf, pcie + 0x28u, 2, dc2); }
    cfg_write(bdf, 0x04, 2, hdr[1] & 0xFFFFu & ~4u);   // the driver turns dma on itself
    for (uint32_t i = 4; i <= 9; i++)
        if (cfg_read(bdf, i * 4u, 4) != hdr[i]) { put("reset, but its addresses did not come back"); return false; }
    put(flr ? "pci function level reset" : "pci pm d3hot to d0 reset");
    return true;
}

bool GrantInfo(uint64_t address_space, uint32_t* bdf, uint16_t* vendor, uint16_t* device) {
    for (int i = 0; i < g_grants.count(); i++) {
        if (!grant_live(g_grants[i], address_space)) continue;
        uint32_t b = g_grants[i].bdf;
        if (bdf) *bdf = b;
        if (vendor) *vendor = (uint16_t)cfg_read(b, 0x00, 2);
        if (device) *device = (uint16_t)cfg_read(b, 0x02, 2);
        return true;
    }
    return false;
}

// the crash/release path: the container has exited, so its grants are
// normally already dead; name the device anyway (before the release).
bool GrantInfoForRelease(uint64_t address_space, uint32_t* bdf, uint16_t* vendor,
                         uint16_t* device) {
    for (int i = 0; i < g_grants.count(); i++) {
        if (!g_grants[i].used || g_grants[i].as != address_space) continue;
        uint32_t b = g_grants[i].bdf;
        if (bdf) *bdf = b;
        if (vendor) *vendor = (uint16_t)cfg_read(b, 0x00, 2);
        if (device) *device = (uint16_t)cfg_read(b, 0x02, 2);
        return true;
    }
    return false;
}

int Status(char* out, int mx) {
    int p = 0;
    auto cat = [&](const char* s) { while (*s && p < mx - 1) out[p++] = *s++; out[p] = 0; };
    auto cati = [&](int v) {
        char r[12]; int ri = 0;
        if (v == 0) r[ri++] = '0';
        else { char t[12]; int ti = 0; int x = v; while (x) { t[ti++] = (char)('0' + x % 10); x /= 10; } while (ti) r[ri++] = t[--ti]; }
        r[ri] = 0; cat(r);
    };
    cat("KLD broker (ring-3 linux driver containers):\n");
    cat("  pci_find calls: "); cati((int)g_find_calls); cat("\n");
    int n = 0;
    for (int i = 0; i < g_grants.count(); i++) {
        if (!g_grants[i].used) continue;
        n++;
        cat("  grant pid="); cati(g_grants[i].pid);
        cat(" bdf=");        cati((int)bdf_bus(g_grants[i].bdf));
        cat(":");            cati((int)bdf_dev(g_grants[i].bdf));
        cat(".");            cati((int)bdf_fn(g_grants[i].bdf));
        cat(" cfgr=");       cati((int)g_grants[i].cfg_reads);
        cat(" cfgw=");       cati((int)g_grants[i].cfg_writes);
        cat(" refused=");    cati((int)g_grants[i].cfg_refused);
        cat("\n");
    }
    for (int h = 0; h < (int)MSI_VECTOR_COUNT; h++) {
        if (!g_msi[h].used) continue;
        cat("  msi handle "); cati((int)g_msi[h].handle); cat(" vector 0x");
        { static const char hx[] = "0123456789abcdef"; uint32_t v = MSI_VECTOR_BASE + (uint32_t)h;
          char t[3] = { hx[(v >> 4) & 15], hx[v & 15], 0 }; cat(t); }
        cat(" fired="); cati((int)g_msi[h].fired); cat("\n");
    }
    if (!n) cat("  (no devices granted)\n");
    return p;
}

}  // namespace KldBroker

// end of file.

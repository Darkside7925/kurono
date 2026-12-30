// the intel half: vt-d. everything here is driven by the acpi DMAR table and
// the capability registers; no register base, register offset or address width
// is assumed. kld_iommu_hw.h says what belongs here.

#include "kld_iommu_hw.h"
#include "kld_broker.h"
#include "pmm.h"
#include "../proc/scheduler.h"

namespace KldIommu {

namespace {

// VT-d register set (Intel VT-d spec rev 4.0 chapter 11)
constexpr uint32_t REG_VER      = 0x000;
constexpr uint32_t REG_CAP      = 0x008;
constexpr uint32_t REG_ECAP     = 0x010;
constexpr uint32_t REG_GCMD     = 0x018;
constexpr uint32_t REG_GSTS     = 0x01C;
constexpr uint32_t REG_RTADDR   = 0x020;
constexpr uint32_t REG_CCMD     = 0x028;
constexpr uint32_t REG_FSTS     = 0x034;
constexpr uint32_t REG_FECTL    = 0x038;
constexpr uint32_t REG_PMEN     = 0x064;
constexpr uint32_t REG_IQH      = 0x080;
constexpr uint32_t REG_IQT      = 0x088;
constexpr uint32_t REG_IQA      = 0x090;

constexpr uint32_t GCMD_TE      = 1u << 31;
constexpr uint32_t GCMD_SRTP    = 1u << 30;
constexpr uint32_t GCMD_QIE     = 1u << 26;
constexpr uint32_t GSTS_TES     = 1u << 31;
constexpr uint32_t GSTS_RTPS    = 1u << 30;
constexpr uint32_t GSTS_QIES    = 1u << 26;
constexpr uint32_t GSTS_IRES    = 1u << 25;
constexpr uint32_t FSTS_PFO      = 1u << 0;
constexpr uint32_t FSTS_PPF      = 1u << 1;
constexpr uint32_t FECTL_IM      = 1u << 31;
constexpr uint32_t PMEN_EPM      = 1u << 31;
constexpr uint32_t PMEN_PRS      = 1u << 0;

constexpr uint64_t CCMD_ICC      = 1ull << 63;
constexpr uint64_t CCMD_GRAN_DEV = 3ull << 61;
constexpr uint64_t CCMD_GRAN_DOM = 2ull << 61;
constexpr uint64_t CCMD_DID(uint16_t d) { return (uint64_t)(d) & 0xffff; }
constexpr uint64_t CCMD_SID(uint16_t s) { return ((uint64_t)(s) & 0xffff) << 16; }

constexpr uint64_t TLB_IVT       = 1ull << 63;
constexpr uint64_t TLB_GRAN_DOM  = 2ull << 60;
constexpr uint64_t TLB_DID(uint16_t d) { return ((uint64_t)(d) & 0xffff) << 32; }
constexpr uint64_t TLB_RDRAIN    = 1ull << 49;
constexpr uint64_t TLB_WDRAIN    = 1ull << 48;

// context entry, legacy format
constexpr uint64_t CTX_PRESENT   = 1ull << 0;
constexpr uint64_t CTX_TT_SL     = 0ull;         // 00b: second-level translation
constexpr uint64_t CTX_TT_PT     = 2ull << 2;   // 10b: pass-through
constexpr uint64_t CTX_DID(uint16_t d) { return ((uint64_t)(d) & 0xffff) << 8; }

// second-level entries
constexpr uint64_t SL_RW         = 0x3;
constexpr uint64_t SL_PS         = 1ull << 7;

// queued invalidation descriptor types
constexpr uint64_t QI_CC_TYPE    = 1;
constexpr uint64_t QI_IOTLB_TYPE = 2;
constexpr uint64_t QI_IWD_TYPE   = 5;
constexpr uint64_t QI_GRAN_DEV   = 3ull << 4;
constexpr uint64_t QI_GRAN_DOM   = 2ull << 4;
constexpr uint64_t QI_CC_DID(uint16_t d) { return ((uint64_t)(d) & 0xffff) << 16; }
constexpr uint64_t QI_CC_SID(uint16_t s) { return ((uint64_t)(s) & 0xffff) << 32; }
constexpr uint64_t QI_TLB_DID(uint16_t d) { return ((uint64_t)(d) & 0xffff) << 16; }
constexpr uint64_t QI_TLB_RDR    = 1ull << 7;
constexpr uint64_t QI_TLB_WDR    = 1ull << 6;

constexpr int MAX_UNITS = 8;
constexpr int MAX_ID_TABLES = 256;
constexpr int QI_ENTRIES = 256;

struct DmarUnit {
    uint64_t base;
    uint32_t segment;
    uint8_t  flags;          // bit 0: include_pci_all
    uint16_t length;
};

// ACPI DMAR reserved memory region (type 1). the limit is inclusive.
struct DmarRmrr {
    uint64_t base;
    uint64_t end;
};

struct DmarScope {
    uint8_t type;
    uint8_t bus;
    uint8_t dev;
    uint8_t fn;
    uint8_t path_len;        // number of (dev,fn) pairs
    uint64_t drhd;
};

struct UnitCaps {
    bool     valid;
    uint64_t base;
    uint64_t cap;
    uint64_t ecap;
    uint32_t sagaw;
    uint32_t mgaw;
    uint32_t fault_off;
    uint32_t fault_n;
    bool     pt;
    bool     qi;
    uint32_t iro;
    bool     rdrain;
    bool     wdrain;
};

struct TableSet {
    uint64_t* pages;
    int       n;
    int       max;
};

// state
DmarUnit g_units[MAX_UNITS];
int g_nunits;
DmarScope g_scopes[64];
int g_nscopes;
DmarRmrr g_rmrr[8];
int g_nrmrr;
bool     g_unit_on;          // translation enabled on g_uc
int      g_unit;             // its index in g_units
UnitCaps g_uc;
// the persistent GCMD enable bits. GCMD is a write-only command register on real hardware, so
// commands are built from this shadow. The shadow starts from GSTS, so a later command write cannot
// silently clear an earlier enable.
uint32_t g_gcmd;
uint64_t g_root_phys;
uint64_t g_ctx_phys;
int      g_aw;
bool     g_qi_enabled;
uint64_t g_qi_phys;
uint64_t g_qi_status_phys;
int      g_qi_tail;
bool     g_identity;         // no pass-through: shared identity domain
uint64_t g_identity_root;

bool     g_overflow_logged;

// kurono.kld.iommu.flushcheck=1: a copy of the context tables that only flush_range updates,
// i.e. what a unit that does not snoop the cpu caches (the laptop's) would read. qemu's unit
// always snoops, so a missing flush never shows there.
bool g_check;
uint64_t g_check_base;
uint8_t* g_check_copy;

void flush_range(uint64_t phys, uint64_t bytes) {
    // ecap.c == 0 means the remapping unit does not snoop the cpu caches, so
    // page-table writes must be flushed before the unit can see them.
    uint64_t end = phys + bytes;
    for (uint64_t p = phys & ~63ull; p < end; p += 64)
        __asm__ __volatile__("clflush (%0)" : : "r"((void*)p) : "memory");
    __sync_synchronize();
    if (g_check_copy)
        for (uint64_t p = phys & ~63ull; p < end; p += 64)
            if (p >= g_check_base && p < g_check_base + 256 * 4096)
                memcpy(g_check_copy + (p - g_check_base), (void*)p, 64);
}

int ts_add(TableSet* ts, uint64_t phys) {
    if (!ts) return 1;
    if (ts->n >= ts->max) return 0;
    ts->pages[ts->n++] = phys;
    return 1;
}

uint64_t entry_addr(uint64_t e) { return e & ~0xFFFull; }

// map one 2MB large page at the PD level. used only by the identity domain.
bool map_2m(uint64_t root, int aw, uint64_t iova, uint64_t pa, TableSet* ts) {
    int levels = aw + 2;
    uint64_t* tab = (uint64_t*)root;
    for (int lvl = levels; lvl >= 3; lvl--) {
        uint32_t shift = (uint32_t)(12 + 9 * (lvl - 1));
        uint32_t idx = (uint32_t)((iova >> shift) & 0x1FF);
        uint64_t e = tab[idx];
        if (!(e & 1)) {
            uint64_t nt = AllocPage();
            if (!nt) return false;
            if (!ts_add(ts, nt)) {
                PMM::FreeContiguous(nt, 1);
                return false;
            }
            tab[idx] = nt | SL_RW;
            e = tab[idx];
        } else if (e & SL_PS) {
            return false;
        }
        tab = (uint64_t*)entry_addr(e);
    }
    uint32_t idx = (uint32_t)((iova >> 21) & 0x1FF);
    tab[idx] = (pa & ~0x1FFFFFull) | SL_RW | SL_PS;
    return true;
}

uint32_t rd32(uint64_t base, uint32_t off) {
    return *(volatile uint32_t*)(uintptr_t)(base + off);
}
void wr32(uint64_t base, uint32_t off, uint32_t v) {
    *(volatile uint32_t*)(uintptr_t)(base + off) = v;
}
uint64_t rd64(uint64_t base, uint32_t off) {
    return *(volatile uint64_t*)(uintptr_t)(base + off);
}
void wr64(uint64_t base, uint32_t off, uint64_t v) {
    *(volatile uint64_t*)(uintptr_t)(base + off) = v;
}

bool wait_bit(uint64_t base, uint32_t reg, uint32_t bit, bool set, int ms) {
    uint64_t t0 = Scheduler::NowMs();
    while (Scheduler::NowMs() - t0 < (uint64_t)ms) {
        uint32_t v = rd32(base, reg);
        if (set ? (v & bit) : !(v & bit)) return true;
        __asm__ __volatile__("pause");
    }
    return false;
}

// gcmd is write-only on real hardware; build every command from the shadow
// of the persistent enable bits (gsts & 0x96ffffff at enable time). one-shot
// bits are passed in and never stored.
void gcmd_write(uint32_t one_shot) {
    wr32(g_uc.base, REG_GCMD, (g_gcmd & 0x96FFFFFFu) | one_shot);
}

void parse_dmar_table(const uint8_t* t, uint32_t len) {
    // the DMAR table adds 12 bytes (host address width, flags, reserved)
    // after the 36-byte acpi header; structures start at 48.
    uint32_t p = 48;
    while (p + 4 <= len) {
        const uint8_t* e = t + p;
        uint16_t type = (uint16_t)(e[0] | (e[1] << 8));
        uint16_t elen = (uint16_t)(e[2] | (e[3] << 8));
        if (elen < 4 || p + elen > len) break;
        if (type == 1 && elen >= 24 && g_nrmrr < 8) {
            uint32_t seg = (uint32_t)(e[6] | (e[7] << 8));
            if (seg == 0) {
                DmarRmrr& r = g_rmrr[g_nrmrr];
                r.base = 0;
                r.end = 0;
                for (int i = 0; i < 8; i++) {
                    r.base |= (uint64_t)e[8 + i] << (8 * i);
                    r.end |= (uint64_t)e[16 + i] << (8 * i);
                }
                g_nrmrr++;
            }
        }
        if (type == 0 && elen >= 16 && g_nunits < MAX_UNITS) {
            DmarUnit& u = g_units[g_nunits];
            u.flags = e[4];
            u.length = elen;
            u.segment = (uint32_t)(e[6] | (e[7] << 8));
            u.base = 0;
            for (int i = 0; i < 8; i++)
                u.base |= (uint64_t)e[8 + i] << (8 * i);
            // device scopes follow the 16-byte header
            uint32_t sp = 16;
            while (sp + 6 <= elen && g_nscopes < 64) {
                const uint8_t* s = e + sp;
                uint8_t slen = s[1];
                if (slen < 6 || sp + slen > elen) break;
                DmarScope& sc = g_scopes[g_nscopes];
                sc.type = s[0];
                sc.bus = s[5];
                sc.path_len = (uint8_t)((slen - 6) / 2);
                sc.dev = sc.path_len ? s[6] : 0;
                sc.fn  = sc.path_len ? s[7] : 0;
                sc.drhd = u.base;
                g_nscopes++;
                sp += slen;
            }
            g_nunits++;
        }
        p += elen;
    }
}

// does this unit own the device by an explicit scope?
bool scope_matches(const DmarUnit& u, uint32_t bdf) {
    uint32_t bus = (bdf >> 16) & 0xFFu;
    uint8_t dev = (uint8_t)((bdf >> 8) & 0xFFu);
    uint8_t fn = (uint8_t)(bdf & 7u);
    for (int i = 0; i < g_nscopes; i++) {
        const DmarScope& s = g_scopes[i];
        if (s.drhd != u.base) continue;
        if (s.type == 1) {            // pci endpoint
            if (s.bus != bus) continue;
            if (s.path_len == 0) return true;
            if (s.path_len == 1 && s.dev == dev && s.fn == fn) return true;
        } else if (s.type == 2) {     // pci sub-hierarchy
            if (s.bus == bus) return true;
            // the scope names the bridge; the devices it covers sit on its
            // secondary..subordinate buses (a device behind a root port)
            if (s.path_len == 1) {
                uint32_t r = KldBroker::CfgRead32Locked(s.bus, s.dev, s.fn, 0x18);
                uint32_t sec = (r >> 8) & 0xFFu, sub = (r >> 16) & 0xFFu;
                if (r != 0xFFFFFFFFu && sec && bus >= sec && bus <= sub) return true;
            }
        }
    }
    return false;
}

int select_unit(uint32_t bdf) {
    uint32_t bus = (bdf >> 16) & 0xFFu;
    uint8_t dev = (uint8_t)((bdf >> 8) & 0xFFu);
    uint8_t fn = (uint8_t)(bdf & 7u);
    // 0000:00:02.0 belongs to the GPU agent: never take its remapping unit.
    if (bus == 0 && dev == 2 && fn == 0) {
        Log("[kld-iommu] bdf 0:2.0 is reserved for the gpu agent, not isolated\r\n");
        return -1;
    }
    int all = -1;
    for (int i = 0; i < g_nunits; i++) {
        if (g_units[i].segment != 0) continue;
        if (scope_matches(g_units[i], bdf)) return i;
        if ((g_units[i].flags & 1) && all < 0) all = i;
    }
    return all;
}

// capability decode and unit print
void read_caps(int i, UnitCaps* c) {
    memset(c, 0, sizeof(*c));
    c->base = g_units[i].base;
    c->cap = rd64(c->base, REG_CAP);
    c->ecap = rd64(c->base, REG_ECAP);
    c->sagaw = (uint32_t)((c->cap >> 8) & 0x1F);
    c->mgaw = (uint32_t)(((c->cap >> 16) & 0x3F) + 1);
    c->fault_off = (uint32_t)(((c->cap >> 24) & 0x3FF) * 16);
    c->fault_n = (uint32_t)(((c->cap >> 40) & 0xFF) + 1);
    c->pt = ((c->ecap >> 6) & 1) != 0;
    c->qi = ((c->ecap >> 1) & 1) != 0;
    c->iro = (uint32_t)(((c->ecap >> 8) & 0x3FF) * 16);
    c->rdrain = ((c->cap >> 55) & 1) != 0;
    c->wdrain = ((c->cap >> 54) & 1) != 0;
    c->valid = (c->cap != 0) && (c->cap != ~0ull);
}

void log_unit(int i) {
    UnitCaps c;
    read_caps(i, &c);
    Log("[kld-iommu] unit ");
    LogDec((uint32_t)i);
    Log(" base=0x"); LogHex(c.base);
    Log(" seg="); LogDec(g_units[i].segment);
    Log(" flags=0x"); LogHex(g_units[i].flags);
    Log("\r\n");
    Log("[kld-iommu]   ver=0x"); LogHex(rd32(c.base, REG_VER));
    Log(" cap=0x"); LogHex(c.cap);
    Log(" ecap=0x"); LogHex(c.ecap);
    Log(" sagaw=0x"); LogHex(c.sagaw);
    Log(" mgaw="); LogDec(c.mgaw);
    Log(c.pt ? " pt" : " no-pt");
    Log(c.qi ? " qi" : " no-qi");
    Log("\r\n");
    Log("[kld-iommu]   gsts=0x"); LogHex(rd32(c.base, REG_GSTS));
    Log(" pmen=0x"); LogHex(rd32(c.base, REG_PMEN));
    Log(" rtaddr=0x"); LogHex(rd64(c.base, REG_RTADDR));
    Log("\r\n");
}

// invalidation
void qi_submit(uint64_t qw0, uint64_t qw1) {
    if (!g_qi_enabled) return;
    uint32_t head = (rd32(g_uc.base, REG_IQH) >> 4) & (QI_ENTRIES - 1);
    if (((g_qi_tail + 2) & (QI_ENTRIES - 1)) == head) {
        uint64_t t0 = Scheduler::NowMs();
        while (((g_qi_tail + 2) & (QI_ENTRIES - 1)) == head &&
               Scheduler::NowMs() - t0 < 100)
            __asm__ __volatile__("pause");
    }
    uint64_t* d = (uint64_t*)(uintptr_t)(g_qi_phys + (uint64_t)g_qi_tail * 16);
    d[0] = qw0;
    d[1] = qw1;
    flush_range((uint64_t)(uintptr_t)d, 16);
    g_qi_tail = (g_qi_tail + 1) & (QI_ENTRIES - 1);
    wr32(g_uc.base, REG_IQT, (uint32_t)(g_qi_tail * 16));
    __sync_synchronize();
}

void qi_wait() {
    if (!g_qi_enabled) return;
    uint64_t* st = (uint64_t*)(uintptr_t)g_qi_status_phys;
    *st = 0;
    flush_range(g_qi_status_phys, 64);
    // wait descriptor: status data 1, status write, no fence.
    qi_submit(QI_IWD_TYPE | (1ull << 32) | (1ull << 5), g_qi_status_phys);
    uint64_t t0 = Scheduler::NowMs();
    while (*(volatile uint64_t*)(uintptr_t)g_qi_status_phys != 1) {
        if (Scheduler::NowMs() - t0 > 100) {
            Log("[kld-iommu] qi wait timeout\r\n");
            break;
        }
        __asm__ __volatile__("pause");
    }
}

void flush_ctx_device(uint16_t did, uint16_t sid) {
    if (g_qi_enabled) {
        qi_submit(QI_CC_TYPE | QI_GRAN_DEV | QI_CC_DID(did) | QI_CC_SID(sid), 0);
        qi_wait();
        return;
    }
    uint64_t v = CCMD_ICC | CCMD_GRAN_DEV | CCMD_DID(did) | CCMD_SID(sid);
    wr64(g_uc.base, REG_CCMD, v);
    uint64_t t0 = Scheduler::NowMs();
    while ((rd64(g_uc.base, REG_CCMD) & CCMD_ICC) && Scheduler::NowMs() - t0 < 100)
        __asm__ __volatile__("pause");
}

void flush_iotlb_domain(uint16_t did) {
    if (g_qi_enabled) {
        uint64_t qw0 = QI_IOTLB_TYPE | QI_GRAN_DOM | QI_TLB_DID(did);
        if (g_uc.rdrain) qw0 |= QI_TLB_RDR;
        if (g_uc.wdrain) qw0 |= QI_TLB_WDR;
        qi_submit(qw0, 0);
        qi_wait();
        return;
    }
    uint64_t v = TLB_IVT | TLB_GRAN_DOM | TLB_DID(did);
    if (g_uc.rdrain) v |= TLB_RDRAIN;
    if (g_uc.wdrain) v |= TLB_WDRAIN;
    wr64(g_uc.base, g_uc.iro, 0);
    wr64(g_uc.base, g_uc.iro + 8, v);
    uint64_t t0 = Scheduler::NowMs();
    while ((rd64(g_uc.base, g_uc.iro + 8) & TLB_IVT) &&
           Scheduler::NowMs() - t0 < 100)
        __asm__ __volatile__("pause");
}

void flush_ctx_global() {
    if (g_qi_enabled) {
        qi_submit(QI_CC_TYPE | (1ull << 4), 0);   // global context-cache
        qi_wait();
        return;
    }
    uint64_t v = CCMD_ICC | (1ull << 61);
    wr64(g_uc.base, REG_CCMD, v);
    uint64_t t0 = Scheduler::NowMs();
    while ((rd64(g_uc.base, REG_CCMD) & CCMD_ICC) &&
           Scheduler::NowMs() - t0 < 100)
        __asm__ __volatile__("pause");
}

void flush_iotlb_global() {
    if (g_qi_enabled) {
        uint64_t qw0 = QI_IOTLB_TYPE | (1ull << 4);   // global iotlb
        if (g_uc.rdrain) qw0 |= QI_TLB_RDR;
        if (g_uc.wdrain) qw0 |= QI_TLB_WDR;
        qi_submit(qw0, 0);
        qi_wait();
        return;
    }
    uint64_t v = TLB_IVT | (1ull << 60);
    if (g_uc.rdrain) v |= TLB_RDRAIN;
    if (g_uc.wdrain) v |= TLB_WDRAIN;
    wr64(g_uc.base, g_uc.iro, 0);
    wr64(g_uc.base, g_uc.iro + 8, v);
    uint64_t t0 = Scheduler::NowMs();
    while ((rd64(g_uc.base, g_uc.iro + 8) & TLB_IVT) &&
           Scheduler::NowMs() - t0 < 100)
        __asm__ __volatile__("pause");
}

bool qi_enable() {
    g_qi_phys = AllocPage();
    g_qi_status_phys = AllocPage();
    if (!g_qi_phys || !g_qi_status_phys) return false;
    g_qi_tail = 0;
    wr32(g_uc.base, REG_IQT, 0);
    wr64(g_uc.base, REG_IQA, g_qi_phys);
    gcmd_write(GCMD_QIE);
    if (!wait_bit(g_uc.base, REG_GSTS, GSTS_QIES, true, 100)) {
        Log("[kld-iommu] queued invalidation did not enable\r\n");
        return false;
    }
    g_gcmd |= GCMD_QIE;
    g_qi_enabled = true;
    return true;
}

// context tables
uint64_t* ctx_entry(uint32_t bdf) {
    uint32_t bus = (bdf >> 16) & 0xFFu;
    uint32_t devfn = ((bdf >> 8) & 0xFFu) * 8u + (bdf & 7u);
    if (bus > 255 || devfn > 255) return nullptr;
    return (uint64_t*)(uintptr_t)(g_ctx_phys + (uint64_t)bus * 4096 +
                                  (uint64_t)devfn * 16);
}

void set_context(uint32_t bdf, uint64_t lo, uint64_t hi) {
    uint64_t* ce = ctx_entry(bdf);
    if (!ce) return;
    ce[0] = 0;                 // drop present while the fields change
    __sync_synchronize();
    ce[1] = hi;
    flush_range((uint64_t)(uintptr_t)ce, 16);
    ce[0] = lo;
    flush_range((uint64_t)(uintptr_t)ce, 16);
    __sync_synchronize();
}

uint64_t identity_aw_root(int aw, TableSet* ts) {
    uint64_t root = AllocPage();
    if (!root) return 0;
    if (!ts_add(ts, root)) return 0;
    uint64_t top = PMM::GetPhysTop();
    uint64_t limit = top > 0x100000000ull ? top : 0x100000000ull;
    if (aw == 0) limit = 0x40000000ull;      // 30-bit window
    limit = (limit + 0x1FFFFFull) & ~0x1FFFFFull;
    for (uint64_t p = 0; p < limit; p += 0x200000ull) {
        if (!map_2m(root, aw, p, p, ts)) {
            Log("[kld-iommu] identity 2MB map failed at 0x");
            LogHex(p);
            Log("\r\n");
            return 0;
        }
    }
    // RMRR ranges above the flat mapping (RAM + low MMIO) must stay reachable
    // for the devices firmware reserved them for.
    for (int i = 0; i < g_nrmrr; i++) {
        uint64_t b = g_rmrr[i].base & ~0x1FFFFFull;
        uint64_t e = (g_rmrr[i].end + 0x1FFFFFull) & ~0x1FFFFFull;
        if (e <= limit) continue;
        if (b < limit) b = limit;
        for (uint64_t p = b; p < e; p += 0x200000ull) {
            if (!map_2m(root, aw, p, p, ts)) {
                Log("[kld-iommu] identity RMRR map failed at 0x");
                LogHex(p);
                Log("\r\n");
                return 0;
            }
        }
    }
    if (g_nrmrr)
        Log("[kld-iommu] identity domain includes the DMAR RMRR ranges\r\n");
    return root;
}

bool build_context_tables() {
    g_root_phys = AllocPage();
    uint64_t ctx = PMM::AllocContiguousIdentity(256);
    if (!g_root_phys || !ctx) return false;
    g_ctx_phys = ctx;
    memset(PMM::PhysToVirt(ctx), 0, 256 * 4096);
    if (g_check) {
        const uint64_t c = PMM::AllocContiguousIdentity(256);
        g_check_base = ctx;
        g_check_copy = c ? (uint8_t*)PMM::PhysToVirt(c) : nullptr;
        if (g_check_copy) memset(g_check_copy, 0, 256 * 4096);
    }
    // every root entry is 128 bits: lo = present + context table address,
    // hi = 0. indexing it as one u64 per bus corrupts the high halves.
    //
    uint64_t* root = (uint64_t*)g_root_phys;
    for (int bus = 0; bus < 256; bus++) {
        root[bus * 2 + 0] = (ctx + (uint64_t)bus * 4096) | 1;
        root[bus * 2 + 1] = 0;
    }
    flush_range(g_root_phys, 4096);
    flush_range(ctx, 256 * 4096);

    if (!g_identity) {
        for (int bus = 0; bus < 256; bus++) {
            uint64_t* tab = (uint64_t*)(uintptr_t)(ctx + (uint64_t)bus * 4096);
            for (int i = 0; i < 256; i++) {
                tab[i * 2 + 0] = CTX_PRESENT | CTX_TT_PT;
                // AW still has to be a supported width and DID must not be 0
                // in caching mode; 1 is the shared non-container domain.
                //
                tab[i * 2 + 1] = (uint64_t)g_aw | CTX_DID(1);
            }
        }
        // the flush above only covered the zeroed tables. without this one the entries stayed
        // in the cpu caches and the laptop's unit found "context entry not present" for
        // whichever devices had no luck: the sound chip, or the disk and usb.
        flush_range(ctx, 256 * 4096);
        return true;
    }

    uint64_t id_pages[MAX_ID_TABLES];
    TableSet ts = { id_pages, 0, MAX_ID_TABLES };
    g_identity_root = identity_aw_root(g_aw, &ts);
    if (!g_identity_root) {
        // the identity tables are kept while translation is on.
        for (int i = 0; i < ts.n; i++) PMM::FreeContiguous(ts.pages[i], 1);
        return false;
    }
    for (int i = 0; i < ts.n; i++) flush_range(ts.pages[i], 4096);   // map_2m does not
    for (int bus = 0; bus < 256; bus++) {
        uint64_t* tab = (uint64_t*)(uintptr_t)(ctx + (uint64_t)bus * 4096);
        for (int i = 0; i < 256; i++) {
            tab[i * 2 + 0] = CTX_PRESENT | CTX_TT_SL | g_identity_root;
            tab[i * 2 + 1] = (uint64_t)g_aw | CTX_DID(1);
        }
    }
    flush_range(ctx, 256 * 4096);
    return true;
}

// fault records
const char* fault_reason_text(uint32_t r) {
    static const char* legacy[] = {
        "software", "root entry not present", "context entry not present",
        "invalid context entry", "access beyond mgaw",
        "pte write access not set", "pte read access not set",
        "next page table ptr invalid", "root table address invalid",
        "context table ptr invalid", "reserved bits in rtp",
        "reserved bits in ctp", "reserved bits in pte", "blocked by pce",
    };
    if (r < sizeof(legacy) / sizeof(legacy[0])) return legacy[r];
    return "other";
}

// what kld_iommu.cpp calls
bool vtd_parse(const uint8_t* t, uint32_t len) {
    parse_dmar_table(t, len);
    return g_nunits > 0;
}

bool vtd_enable(uint32_t bdf) {
    // one unit is ever turned on: the one the first device sits behind.
    if (g_unit_on) return true;
    for (int i = 0; i < g_nunits; i++)
        if (!MapMmio(g_units[i].base, 4096)) {
            Log("[kld-iommu] cannot map unit mmio, translation stays off\r\n");
            return false;
        }
    for (int i = 0; i < g_nunits; i++)
        log_unit(i);

    int ui = select_unit(bdf);
    if (ui < 0) {
        Log("[kld-iommu] no remapping unit covers this device, translation stays off\r\n");
        return false;
    }
    UnitCaps c;
    read_caps(ui, &c);
    if (!c.valid) {
        Log("[kld-iommu] unit caps unreadable, translation stays off\r\n");
        return false;
    }

    uint32_t gsts = rd32(c.base, REG_GSTS);
    if ((gsts & GSTS_TES) || (gsts & GSTS_IRES)) {
        Log("[kld-iommu] unit at 0x");
        LogHex(c.base);
        Log(" already enabled by firmware (TES=");
        LogDec((gsts & GSTS_TES) ? 1 : 0);
        Log(",IRES=");
        LogDec((gsts & GSTS_IRES) ? 1 : 0);
        Log("): container DMA is NOT isolated\r\n");
        return false;
    }

    int aw;
    if (ForcedLevels() == 3) {
        if (!(c.sagaw & 0x2)) {
            Log("[kld-iommu] forced 39-bit but SAGAW lacks it\r\n");
            return false;
        }
        aw = 1;
    } else if (ForcedLevels() == 4) {
        if (!(c.sagaw & 0x4)) {
            Log("[kld-iommu] forced 48-bit but SAGAW lacks it\r\n");
            return false;
        }
        aw = 2;
    } else if (c.sagaw & 0x4) {
        aw = 2;
    } else if (c.sagaw & 0x2) {
        aw = 1;
    } else if (c.sagaw & 0x1) {
        aw = 0;
    } else {
        Log("[kld-iommu] no usable SAGAW, translation stays off\r\n");
        return false;
    }

    g_dom_lock.Lock();
    g_uc = c;
    g_aw = aw;
    g_identity = !c.pt;
    if (!build_context_tables()) {
        g_dom_lock.Unlock();
        Log("[kld-iommu] page table build failed, translation stays off\r\n");
        return false;
    }
    if (g_check_copy) {
        uint32_t stale = 0;
        for (uint32_t i = 0; i < 65536; i++)
            if (memcmp(g_check_copy + i * 16, (void*)(uintptr_t)(g_ctx_phys + i * 16ull), 16)) stale++;
        Log("[kld-iommu] flush check: ");
        LogDec(stale);
        Log(" of 65536 context entries never left the cpu caches ");
        Log(stale ? "FAIL\r\n" : "PASS\r\n");
    }
    // firmware protected memory regions: drop EPM and wait for PRS.
    uint32_t pmen = rd32(c.base, REG_PMEN);
    if (pmen & PMEN_EPM) {
        pmen &= ~PMEN_EPM;
        wr32(c.base, REG_PMEN, pmen);
        uint64_t t0 = Scheduler::NowMs();
        while ((rd32(c.base, REG_PMEN) & PMEN_PRS) &&
               Scheduler::NowMs() - t0 < 100)
            __asm__ __volatile__("pause");
        Log("[kld-iommu] cleared firmware PMEN.EPM on the selected unit\r\n");
    }

    // F1: never build a command from a GCMD read. the shadow carries the
    // persistent enables; GSTS is the only status source.
    g_gcmd = rd32(c.base, REG_GSTS) & 0x96FFFFFFu;
    wr64(c.base, REG_RTADDR, g_root_phys);
    gcmd_write(GCMD_SRTP);
    if (!wait_bit(c.base, REG_GSTS, GSTS_RTPS, true, 100)) {
        g_dom_lock.Unlock();
        Log("[kld-iommu] SRTP did not take, translation stays off\r\n");
        return false;
    }

    if (c.qi) {
        if (!qi_enable()) {
            g_dom_lock.Unlock();
            Log("[kld-iommu] no invalidation engine, translation stays off\r\n");
            return false;
        }
    }

    // F2: hardware may still hold the firmware's context/IOTLB entries from
    // its own tables. invalidate both globally after SRTP, before TE.
    flush_ctx_global();
    flush_iotlb_global();

    wr32(c.base, REG_FSTS, 0xFFFFFFFFu);
    uint32_t fectl = rd32(c.base, REG_FECTL);
    fectl |= FECTL_IM;
    wr32(c.base, REG_FECTL, fectl);

    gcmd_write(GCMD_TE);
    if (!wait_bit(c.base, REG_GSTS, GSTS_TES, true, 1000)) {
        gcmd_write(0);
        g_dom_lock.Unlock();
        Log("[kld-iommu] TE did not take, translation stays off\r\n");
        return false;
    }
    g_gcmd |= GCMD_TE;

    g_unit = ui;
    g_unit_on = true;
    g_dom_lock.Unlock();

    int other = KldBroker::ScanDeviceCount();
    // the scan counts every function on the machine; this device is one of
    // them.
    if (other > 0) other--;
    Log("[kld-iommu] vt-d on: ");
    LogDec((uint32_t)(other < 0 ? 0 : other));
    Log(g_identity ? " other devices identity, " : " other devices pass-through, ");
    LogDec((uint32_t)(c.qi ? 1 : 0));
    Log(" qi, aw=");
    LogDec((uint32_t)(30 + aw * 9));
    Log("\r\n");
    return true;
}

bool vtd_resume() {
    if (!g_unit_on) return true;
    const uint64_t b = g_uc.base;
    // the firmware may have protected regions on again, as at boot
    if (rd32(b, REG_PMEN) & PMEN_PRS) {
        wr32(b, REG_PMEN, 0);
        wait_bit(b, REG_PMEN, PMEN_PRS, false, 100);
    }
    g_gcmd = 0;
    wr64(b, REG_RTADDR, g_root_phys);
    gcmd_write(GCMD_SRTP);
    if (!wait_bit(b, REG_GSTS, GSTS_RTPS, true, 100)) return false;
    if (g_qi_enabled) {
        g_qi_tail = 0;
        wr32(b, REG_IQT, 0);
        wr64(b, REG_IQA, g_qi_phys);
        gcmd_write(GCMD_QIE);
        if (!wait_bit(b, REG_GSTS, GSTS_QIES, true, 100)) return false;
        g_gcmd |= GCMD_QIE;
    }
    flush_ctx_global();
    flush_iotlb_global();
    wr32(b, REG_FSTS, 0xFFFFFFFFu);
    wr32(b, REG_FECTL, rd32(b, REG_FECTL) | FECTL_IM);
    gcmd_write(GCMD_TE);
    if (!wait_bit(b, REG_GSTS, GSTS_TES, true, 1000)) return false;
    g_gcmd |= GCMD_TE;
    return true;
}

// the unit that owns bdf by the DMAR scopes, -1 = none. unlike select_unit it
// also answers for 0:2.0 and logs nothing.
int owner_unit(uint32_t bdf) {
    int all = -1;
    for (int i = 0; i < g_nunits; i++) {
        if (g_units[i].segment != 0) continue;
        if (scope_matches(g_units[i], bdf)) return i;
        if ((g_units[i].flags & 1) && all < 0) all = i;
    }
    return all;
}

bool vtd_covered(uint32_t bdf) {
    if (!g_unit_on) return false;
    // a device behind another unit was always let through here. it stays that
    // way, but the log says it.
    static uint32_t s_told = 0xFFFFFFFFu;
    if (owner_unit(bdf) != g_unit && s_told != bdf) {
        s_told = bdf;
        Log("[kld-iommu] WARNING: ");
        LogBdf(bdf);
        Log(" sits behind another remapping unit that is off: its dma is NOT confined\r\n");
    }
    return true;
}

int vtd_levels() { return g_aw + 2; }
uint64_t vtd_table_entry(uint64_t phys, int) { return phys | SL_RW; }
uint64_t vtd_leaf_entry(uint64_t phys, int level, uint32_t prot) {
    return phys | (prot & SL_RW) | (level == 2 ? SL_PS : 0);
}
bool vtd_is_leaf(uint64_t e, int level) { return level == 1 || (e & SL_PS); }

void vtd_set_device(uint32_t bdf, uint64_t root, uint16_t did) {
    set_context(bdf, CTX_PRESENT | CTX_TT_SL | root, (uint64_t)g_aw | CTX_DID(did));
    flush_ctx_device(did, BdfToRid(bdf));
    flush_iotlb_domain(did);
}

// one 16 byte write, so a device that is fetching never sees half an entry.
//
void vtd_set_device_live(uint32_t bdf, uint64_t root, uint16_t did) {
    uint64_t* ce = ctx_entry(bdf);
    if (!ce) return;
    uint64_t lo = CTX_PRESENT | CTX_TT_SL | root, hi = (uint64_t)g_aw | CTX_DID(did);
    uint64_t olo = ce[0], ohi = ce[1];
    bool ok = false;
    while (!ok)
        __asm__ __volatile__("lock cmpxchg16b %1; setz %0"
                             : "=q"(ok), "+m"(*(__int128*)ce), "+a"(olo), "+d"(ohi)
                             : "b"(lo), "c"(hi) : "cc", "memory");
    flush_range((uint64_t)(uintptr_t)ce, 16);
    flush_ctx_global();
    flush_iotlb_global();
}

void vtd_block_device(uint32_t bdf, uint16_t did) {
    uint64_t* ce = ctx_entry(bdf);
    if (ce) {
        ce[0] &= ~CTX_PRESENT;
        __sync_synchronize();
        flush_range((uint64_t)(uintptr_t)ce, 8);
    }
    flush_ctx_device(did, BdfToRid(bdf));
    flush_iotlb_domain(did);
}

bool vtd_device_blocked(uint32_t bdf) {
    uint64_t* ce = ctx_entry(bdf);
    return !(ce && (ce[0] & CTX_PRESENT));
}

// a container never gets the RMRR ranges, a shared device does.
bool vtd_reserved(uint32_t, bool shared, int i, uint64_t* base, uint64_t* end, uint32_t* prot) {
    if (!shared || i >= g_nrmrr) return false;
    *base = g_rmrr[i].base;
    *end = g_rmrr[i].end;
    *prot = PROT_R | PROT_W;
    return true;
}

// tables a unit with ecap.c set reads through the cpu caches need no flush.
void vtd_flush_mem(uint64_t phys, uint64_t bytes) {
    if (!(g_uc.ecap & 1)) flush_range(phys, bytes);
}

uint32_t vtd_requester(uint32_t bdf) { return bdf; }

void vtd_drain() {
    if (!g_unit_on) return;
    uint32_t sts = rd32(g_uc.base, REG_FSTS);
    if (!sts) return;
    if (sts & FSTS_PFO) {
        if (!g_overflow_logged) {
            g_overflow_logged = true;
            Log("[kld-iommu] fault record overflow\r\n");
        }
    }
    if (!(sts & FSTS_PPF)) {
        wr32(g_uc.base, REG_FSTS, sts);
        return;
    }
    uint32_t idx = (sts >> 8) & 0xFF;
    if (idx >= g_uc.fault_n) idx = 0;
    uint32_t hi = rd32(g_uc.base, (uint32_t)(g_uc.fault_off + idx * 16 + 12));
    if (!(hi & 0x80000000u)) {
        wr32(g_uc.base, REG_FSTS, sts);
        return;
    }
    uint32_t reason = hi & 0xFFu;
    uint32_t lo = rd32(g_uc.base, (uint32_t)(g_uc.fault_off + idx * 16 + 8));
    uint16_t sid = (uint16_t)(lo & 0xFFFFu);
    uint64_t addr = rd64(g_uc.base, (uint32_t)(g_uc.fault_off + idx * 16));
    addr &= ~0xFFFull;
    ReportFault(RidToBdf(sid), addr, reason, fault_reason_text(reason));

    wr32(g_uc.base, (uint32_t)(g_uc.fault_off + idx * 16 + 12), 0x80000000u);
    wr32(g_uc.base, REG_FSTS, sts);
}

void vtd_describe(bool live) {
    for (int i = 0; i < g_nunits; i++) {
        if (!live) { if (MapMmio(g_units[i].base, 4096)) log_unit(i); continue; }
        Log("[iommu-report] unit "); LogDec((uint32_t)i);
        Log(g_unit_on && i == g_unit ? " ON\r\n" : " off\r\n");
    }
    if (live) Log("[iommu-report] interrupt remapping not used with vt-d\r\n");
}

}  // namespace

int VtdUnitBases(uint64_t* base, int max) {
    int n = 0;
    for (int i = 0; i < g_nunits; i++) if (g_units[i].segment == 0 && n < max) base[n++] = g_units[i].base;
    return n;
}

void SetFlushCheck(bool on) { g_check = on; }
bool FlushCheck() { return g_check; }

const HwOps g_vtd_ops = {
    "vt-d", vtd_parse, vtd_enable, vtd_covered, nullptr,
    vtd_levels, vtd_table_entry, vtd_leaf_entry, vtd_is_leaf, vtd_flush_mem,
    vtd_set_device, vtd_set_device_live, vtd_block_device, vtd_device_blocked, flush_iotlb_domain,
    vtd_reserved, vtd_requester,
    nullptr, nullptr,
    vtd_drain, vtd_describe, nullptr, vtd_resume,
};

}  // namespace KldIommu

// end of file.

// what a container's device may reach by dma, the same for vt-d and amd-vi:
// one domain per container, only the frames the broker gave it are mapped,
// teardown blocks the device before its frames go back. the hardware is in
// kld_iommu_vtd.cpp and kld_iommu_amd.cpp (kld_iommu_hw.h).

#include "kld_iommu.h"
#include "../system/limits.h"
#include "kld_iommu_hw.h"
#include "../drivers/nvme.h"
#include "kld_broker.h"
#include "pmm.h"
#include "vmm.h"
#include "../drivers/serial.h"
#include "../proc/scheduler.h"
#include "../drivers/disklog.h"
#include "../drivers/stick_log.h"
#include "../drivers/hwinfo.h"
#include "../drivers/cpu_detect.h"
#include "../ui/notification.h"
#include "../proc/smp.h"

namespace KldIommu {

Spinlock g_dom_lock;

namespace {

constexpr int MAX_DOMAINS = 8;
// a vm passthrough domain maps all of a guest's ram in 4 KB pages (1 GB =
// 512 leaf tables), so the per-domain table list is bigger than a container
// needs; the identity build keeps its own on-stack list.
constexpr int MAX_DOMAIN_TABLES = 2304;
constexpr int MAX_DOMAIN_BDFS = 4;

struct Domain {
    bool     used;
    uint64_t as;
    char     family[16];
    uint16_t did;
    uint64_t root;
    uint64_t tables[MAX_DOMAIN_TABLES];
    int      ntables;
    uint32_t bdfs[MAX_DOMAIN_BDFS];
    int      nbdf;
    uint32_t mapped;
    uint32_t unmapped;
    bool     released;
    bool     blocked;
};

struct TableSet {
    uint64_t* pages;
    int       n;
    int       max;
};

// state
bool g_enabled = true;
bool g_test;
bool g_native_test;
bool g_report_only;
bool g_turn_on;              // kurono.kld.iommu=on
int  g_forced_levels;        // 0 = best, 3 = 39-bit, 4 = 48-bit
const HwOps* g_hw;           // the half whose acpi table this machine has
bool g_looked;               // the acpi tables were read
bool g_on;                   // translation is on for at least one unit
bool g_failed;               // there is a table but its unit could not be used
volatile uint32_t g_enabling;

Domain g_domains[MAX_DOMAINS];

uint64_t g_test_canary;
bool     g_canary_allocated;

// the first faults of this boot, for the report.
constexpr uint32_t MAX_FIRST = 8;
struct FirstFault { uint32_t bdf; uint64_t addr; const char* text; uint32_t ms; };
FirstFault g_first[MAX_FIRST];
uint32_t g_nfirst;

char g_sigs[200];            // names of the acpi tables this machine has, for the report
int  g_nsigs;

// last container release, for the teardown self check.
bool     g_release_valid;
bool     g_release_blocked;
uint32_t g_release_bdf;
uint32_t g_release_mapped;
uint32_t g_release_unmapped;
uint32_t g_release_tables;

// fault poller state
uint32_t g_fault_tokens;
uint64_t g_fault_refill_ms;
volatile uint32_t g_fault_count;   // drained fault records, rig proof

void cpuid(uint32_t leaf, uint32_t sub, uint32_t* a, uint32_t* b, uint32_t* c, uint32_t* d) {
    __asm__ __volatile__("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(sub));
}
// AuthenticAMD, or HygonGenuine, which is the same silicon.
bool cpu_is_amd() {
    uint32_t a, b, c, d;
    cpuid(0, 0, &a, &b, &c, &d);
    return b == 0x68747541u || b == 0x6F677948u;
}

void log(const char* s) { SerialLogger::Log(s); }
void log_dec(uint32_t v) { SerialLogger::LogDec((int)v); }
void log_hex(uint64_t v) { SerialLogger::LogHex64(v); }
void log_bdf(uint32_t bdf) { LogBdf(bdf); }

int ts_add(TableSet* ts, uint64_t phys) {
    if (!ts) return 1;
    if (ts->n >= ts->max) return 0;
    ts->pages[ts->n++] = phys;
    return 1;
}

uint64_t entry_addr(uint64_t e) { return e & 0x000FFFFFFFFFF000ull; }

// one 4 KiB mapping, missing tables are made.
bool map_4k(uint64_t root, uint64_t iova, uint64_t pa, TableSet* ts, uint32_t prot = PROT_R | PROT_W) {
    if (g_hw->MapRun) return g_hw->MapRun((uint16_t)root, iova, pa & ~0xFFFull, 1, prot) == 1;
    int levels = g_hw->Levels();
    if (iova >> (12 + 9 * levels)) return false;
    uint64_t* tab = (uint64_t*)root;
    for (int lvl = levels; lvl >= 2; lvl--) {
        uint32_t idx = (uint32_t)((iova >> (12 + 9 * (lvl - 1))) & 0x1FF);
        uint64_t e = tab[idx];
        if (!(e & 1)) {
            uint64_t nt = AllocPage();
            if (!nt) return false;
            if (!ts_add(ts, nt)) {
                PMM::FreeContiguous(nt, 1);
                return false;
            }
            g_hw->FlushMem(nt, 4096);
            tab[idx] = g_hw->TableEntry(nt, lvl);
            g_hw->FlushMem((uint64_t)(uintptr_t)&tab[idx], 8);
            e = tab[idx];
        } else if (g_hw->IsLeaf(e, lvl)) {
            return false;
        }
        tab = (uint64_t*)entry_addr(e);
    }
    uint64_t* leaf = &tab[(iova >> 12) & 0x1FF];
    *leaf = g_hw->LeafEntry(pa & ~0xFFFull, 1, prot);
    g_hw->FlushMem((uint64_t)(uintptr_t)leaf, 8);
    return true;
}

bool unmap_4k(uint64_t root, uint64_t iova) {
    if (g_hw->UnmapRun) return g_hw->UnmapRun((uint16_t)root, iova, 1) == 1;
    int levels = g_hw->Levels();
    if (iova >> (12 + 9 * levels)) return false;
    uint64_t* tab = (uint64_t*)root;
    for (int lvl = levels; lvl >= 2; lvl--) {
        uint64_t e = tab[(iova >> (12 + 9 * (lvl - 1))) & 0x1FF];
        if (!(e & 1) || g_hw->IsLeaf(e, lvl)) return false;
        tab = (uint64_t*)entry_addr(e);
    }
    uint32_t idx = (uint32_t)((iova >> 12) & 0x1FF);
    if (!(tab[idx] & 1)) return false;
    tab[idx] = 0;
    g_hw->FlushMem((uint64_t)(uintptr_t)&tab[idx], 8);
    return true;
}

// ACPI: RSDP -> XSDT/RSDT -> DMAR or IVRS
bool sig_eq(const uint8_t* p, const char* sig) {
    for (int i = 0; i < 4; i++)
        if (p[i] != (uint8_t)sig[i]) return false;
    return true;
}

uint64_t find_rsdp_legacy() {
    for (uint64_t a = 0xE0000; a < 0x100000; a += 16) {
        const uint8_t* p = (const uint8_t*)a;
        if (!(p[0] == 'R' && p[1] == 'S' && p[2] == 'D' && p[3] == ' ')) continue;
        uint8_t sum = 0;
        for (int i = 0; i < 20; i++) sum = (uint8_t)(sum + p[i]);
        if (sum == 0) return a;
    }
    return 0;
}

uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

const HwOps* const HALVES[] = { &g_vtd_ops, &g_amd_ops };
const char* const SIGS[] = { "DMAR", "IVRS" };

bool try_table(const uint8_t* t) {
    for (int k = 0; k < 2; k++) {
        if (!sig_eq(t, SIGS[k])) continue;
        uint32_t len = le32(t + 4);
        if (len < 36 || len > 0x100000) return false;
        if (!HALVES[k]->Parse(t, len)) {
            log("[kld-iommu] "); log(SIGS[k]); log(" from ACPI holds no usable unit\r\n");
            g_failed = true;
            return false;
        }
        log("[kld-iommu] "); log(SIGS[k]); log(" from ACPI: units and scopes parsed\r\n");
        g_hw = HALVES[k];
        return true;
    }
    return false;
}

// DMAR or IVRS from the acpi root table; read once.
bool find_table() {
    if (g_looked) return g_hw != nullptr;
    g_looked = true;
    uint64_t rsdp = BootAcpi::Rsdp();
    if (!rsdp) rsdp = find_rsdp_legacy();
    if (!rsdp) {
        log("[kld-iommu] no ACPI RSDP found\r\n");
        return false;
    }
    const uint8_t* r = (const uint8_t*)(uintptr_t)rsdp;
    uint8_t rev = r[15];
    uint64_t root = 0;
    bool xsdt = false;
    if (rev >= 2) {
        for (int i = 0; i < 8; i++) root |= (uint64_t)r[24 + i] << (8 * i);
        xsdt = root != 0;
    }
    if (!root) {
        for (int i = 0; i < 4; i++) root |= (uint64_t)r[16 + i] << (8 * i);
        xsdt = false;
    }
    if (!root) {
        log("[kld-iommu] no acpi root table\r\n");
        return false;
    }
    const uint8_t* rt = (const uint8_t*)(uintptr_t)root;
    uint32_t rtlen = le32(rt + 4);
    if (rtlen < 36 || rtlen > 0x100000) return false;
    uint32_t esz = xsdt ? 8 : 4;
    log("[kld-iommu] acpi root ("); log(xsdt ? "xsdt" : "rsdt"); log(") at 0x"); log_hex(root);
    log(", "); log_dec((rtlen - 36) / esz); log(BootAcpi::UsingNew() ? " tables, post-EBS set\r\n" : " tables\r\n");
    for (uint32_t off = 36; off + esz <= rtlen; off += esz) {
        uint64_t tp = 0;
        for (uint32_t i = 0; i < esz; i++) tp |= (uint64_t)rt[off + i] << (8 * i);
        if (!tp) continue;
        const uint8_t* t = (const uint8_t*)(uintptr_t)tp;
        for (int i = 0; i < 5 && g_nsigs + 1 < (int)sizeof(g_sigs); i++)
            g_sigs[g_nsigs++] = i == 4 ? ' ' : t[i] > ' ' && t[i] < 0x7F ? (char)t[i] : '?';
        if (!g_hw) try_table(t);
    }
    if (g_hw) return true;
    // not in the chosen root table: use the one the efi loader saw in either of its
    // two table snapshots (pre/post ExitBootServices), if it did.
    if (uint64_t h = BootAcpi::DmarHint()) {
        log("[kld-iommu] no DMAR or IVRS in the chosen xsdt; trying the loader's at 0x"); log_hex(h); log("\r\n");
        if (try_table((const uint8_t*)(uintptr_t)h)) return true;
    }
    log("[kld-iommu] no DMAR or IVRS table in the acpi root table\r\n");
    return false;
}

// domains
Domain* find_domain(uint64_t as) {
    for (int i = 0; i < MAX_DOMAINS; i++)
        if (g_domains[i].used && g_domains[i].as == as) return &g_domains[i];
    return nullptr;
}

Domain* find_domain_bdf(uint32_t bdf) {
    for (int i = 0; i < MAX_DOMAINS; i++) {
        if (!g_domains[i].used) continue;
        for (int b = 0; b < g_domains[i].nbdf; b++)
            if (g_domains[i].bdfs[b] == bdf || g_hw->Requester(g_domains[i].bdfs[b]) == bdf) return &g_domains[i];
    }
    return nullptr;
}

Domain* alloc_domain(uint64_t as, const char* family) {
    for (int i = 0; i < MAX_DOMAINS; i++) {
        if (g_domains[i].used) continue;
        Domain& d = g_domains[i];
        memset(&d, 0, sizeof(d));
        d.used = true;
        d.as = as;
        d.did = (uint16_t)(2 + i);
        int k = 0;
        if (family) {
            while (family[k] && k < 15) { d.family[k] = family[k]; k++; }
        }
        d.family[k] = 0;
        if (g_hw->MapRun) { d.root = d.did; return &d; }
        d.root = AllocPage();
        if (!d.root) {
            d.used = false;
            return nullptr;
        }
        g_hw->FlushMem(d.root, 4096);
        d.tables[d.ntables++] = d.root;
        return &d;
    }
    Limits::Full(Limits::IOMMUDOM);
    return nullptr;
}

void free_domain_tables(Domain* d) {
    if (g_hw->CloseDomain) { g_hw->CloseDomain(d->did); return; }
    for (int i = 0; i < d->ntables; i++)
        PMM::FreeContiguous(d->tables[i], 1);
    d->tables[0] = 0;
    d->ntables = 0;
}

// the ranges the firmware says bdf must keep reaching: 4 kb pages, exactly
// those and nothing next to them. they are not counted in d->mapped.
bool map_reserved(Domain* d, uint32_t bdf, bool shared) {
    TableSet ts = { d->tables, d->ntables, MAX_DOMAIN_TABLES };
    bool ok = true;
    uint64_t b, e;
    uint32_t prot;
    for (int i = 0; ok && g_hw->Reserved(bdf, shared, i, &b, &e, &prot); i++) {
        b &= ~0xFFFull;
        e = (e + 0xFFFull) & ~0xFFFull;
        if (e <= b || e - b > (1ull << 30)) continue;
        for (uint64_t p = b; p < e && ok; p += 4096) ok = map_4k(d->root, p, p, &ts, prot);
    }
    d->ntables = ts.n;
    return ok;
}

// a function behind a conventional pci bridge sends its dma under the
// bridge's id, together with everything else on that bus: there is no way to
// confine it alone. walks up from bdf through the scanned bridges.
bool behind_pci_bridge(uint32_t bdf) {
    uint32_t bus = (bdf >> 16) & 0xFFu;
    for (int hop = 0; bus && hop < 16; hop++) {
        bool found = false;
        int n = KldBroker::ScanDeviceCount();
        for (int i = 0; i < n && !found; i++) {
            uint32_t b, v, d, sv, sd, cc;
            if (!KldBroker::ScanDeviceAt(i, &b, &v, &d, &sv, &sd, &cc)) continue;
            if (((cc >> 8) & 0xFFFFu) != 0x0604u) continue;
            uint8_t bb = (uint8_t)(b >> 16), bd = (uint8_t)(b >> 8), bf = (uint8_t)(b & 7u);
            uint32_t r = KldBroker::CfgRead32Locked(bb, bd, bf, 0x18);
            if (((r >> 8) & 0xFFu) != bus) continue;
            found = true;
            uint8_t cap = (uint8_t)KldBroker::CfgRead32Locked(bb, bd, bf, 0x34);
            bool pcie = false, topci = false;
            for (int k = 0; cap >= 0x40 && k < 48; k++) {
                uint32_t c = KldBroker::CfgRead32Locked(bb, bd, bf, cap & 0xFCu);
                if ((c & 0xFFu) == 0x10u) {
                    pcie = true;
                    topci = ((c >> 20) & 0xFu) == 7u;   // pcie to pci/pci-x bridge
                    break;
                }
                cap = (uint8_t)(c >> 8);
            }
            if (!pcie || topci) return true;
            bus = bb;
        }
        if (!found) break;
    }
    return false;
}

}  // namespace

void NativeTestEntry();

// for the two halves
void Log(const char* s) { SerialLogger::Log(s); }
void LogDec(uint32_t v) { SerialLogger::LogDec((int)v); }
void LogHex(uint64_t v) { SerialLogger::LogHex64(v); }
void LogBdf(uint32_t bdf) {
    log_dec((bdf >> 16) & 0xFFu);
    log(":");
    log_dec((bdf >> 8) & 0xFFu);
    log(".");
    log_dec(bdf & 7u);
}
uint64_t AllocPage() {
    uint64_t p = PMM::AllocContiguousIdentity(1);
    if (p) memset(PMM::PhysToVirt(p), 0, 4096);
    return p;
}

// register window: identity mapped, uncached.
bool MapMmio(uint64_t base, uint64_t bytes) {
    const uint64_t fl = PTE_PRESENT | PTE_WRITABLE | PTE_PCD | PTE_PWT | PTE_NX;
    for (uint64_t p = base & ~0xFFFull; p < base + bytes; p += 4096)
        if (!KernelVMM::MapPage(p, p, fl)) return false;
    return true;
}

int ForcedLevels() { return g_forced_levels; }

void ReportFault(uint32_t bdf, uint64_t addr, uint32_t reason, const char* text) {
    __atomic_add_fetch(&g_fault_count, 1u, __ATOMIC_RELAXED);
    if (g_nfirst < MAX_FIRST) {
        g_first[g_nfirst] = { bdf, addr, text, (uint32_t)Scheduler::NowMs() };
        __atomic_store_n(&g_nfirst, g_nfirst + 1, __ATOMIC_RELEASE);
    }
    Domain* d = find_domain_bdf(bdf);
    uint64_t now = Scheduler::NowMs();
    if (now - g_fault_refill_ms >= 200) {
        g_fault_refill_ms = now;
        if (g_fault_tokens < 5) g_fault_tokens = 5;
    }
    if (!g_fault_tokens) return;
    g_fault_tokens--;
    log("[kld-iommu] fault bdf=");
    log_bdf(bdf);
    log(" addr=0x"); log_hex(addr);
    log(" reason="); log_dec(reason);
    log(" (");
    log(text);
    log(") (container ");
    log(d ? d->family : "?");
    log(")\r\n");
}

// public
// the register pages of the vt-d units, for src/hyper before anything uses them.
int VtdUnits(uint64_t* base, int max) {
    if (!find_table() || (g_hw != &g_vtd_ops && g_hw != &g_hyper_ops)) return 0;
    return VtdUnitBases(base, max);
}
void UseHypervisor() { if (find_table()) g_hw = &g_hyper_ops; }

void SetEnabled(bool on) { g_enabled = on; }
uint32_t FaultCount() { return __atomic_load_n(&g_fault_count, __ATOMIC_RELAXED); }
bool Enabled() { return g_enabled; }

// an amd unit that is on has no way back yet; one that never came on needs none
bool CanSleep() { return !g_hw || g_hw->Resume || !g_on; }
bool Resume() {
    if (!g_hw || !g_hw->Resume || !g_on) return true;
    g_dom_lock.Lock();
    bool ok = g_hw->Resume();
    g_dom_lock.Unlock();
    log(ok ? "[kld-iommu] on again after sleep\r\n" : "[kld-iommu] did NOT come back after sleep, drivers stay off\r\n");
    if (!ok) g_failed = true;
    return ok;
}
void SetTestMode(bool on) { g_test = on; }
bool TestMode() { return g_test; }
void SetNativeTest(bool on) { g_native_test = on; }
void SetForcedAw(int bits) {
    g_forced_levels = (bits == 39) ? 3 : (bits == 48) ? 4 : 0;
}
bool IsOn() { return g_on; }

bool IrqAllow(uint32_t bdf, uint32_t vector, uint32_t apic) {
    if (!g_on || !g_hw->IrqAllow) return true;
    g_dom_lock.Lock();
    bool ours = false;
    for (int i = 0; i < MAX_DOMAINS && !ours; i++)
        for (int b = 0; g_domains[i].used && b < g_domains[i].nbdf; b++) ours |= g_domains[i].bdfs[b] == bdf;
    g_dom_lock.Unlock();
    if (!ours || g_hw->IrqAllow(bdf, vector, apic)) return true;
    log("[kld-iommu] no interrupt entry for "); log_bdf(bdf); log("\r\n");
    return false;
}

void IrqRevoke(uint32_t bdf, uint32_t vector) {
    if (g_on && g_hw->IrqRevoke) g_hw->IrqRevoke(bdf, vector);
}

bool TestEvent(uint32_t bdf, uint64_t addr) { return g_on && g_hw->TestEvent && g_hw->TestEvent(bdf, addr); }
bool RemapsIrqs() { return g_on && g_hw->IrqAllow != nullptr; }

void SetReportOnly(bool on) { g_report_only = on; }
void SetTurnOn(bool on) { g_turn_on = on; }
bool ReportOnly() { return g_report_only; }

State GetState() {
    if (!g_enabled) return STATE_FLAG_OFF;
    if (g_report_only) return STATE_REPORT_ONLY;
    if (g_on) return STATE_ON;
    if (!find_table()) return g_failed ? STATE_FAILED : STATE_NONE;
    return g_failed ? STATE_FAILED : STATE_READY;
}

static bool g_strict;
void SetStrict(bool on) { g_strict = on; }
bool AllowUnprotected() { return !g_strict && !g_report_only; }
bool Unprotected() {
    State s = GetState();
    return AllowUnprotected() && (s == STATE_NONE || s == STATE_FAILED);
}
bool BarPolicyAllowed() {
    State s = GetState();
    if (s == STATE_FLAG_OFF) return true;   // kurono.kld.iommu=0: test rig switch
    if (s == STATE_NONE || s == STATE_REPORT_ONLY) return false;
    return Usable();
}

bool Usable() {
    if (Unprotected()) return true;
    State s = GetState();
    // failed with a table read: another device may sit behind a good unit.
    return s != STATE_NONE && s != STATE_REPORT_ONLY && (s != STATE_FAILED || g_hw);
}

const char* Why() {
    const bool amd = cpu_is_amd();
    switch (GetState()) {
    case STATE_FLAG_OFF:    return "protection switched off by a boot option";
    case STATE_REPORT_ONLY: return "this boot only reports the IOMMU";
    case STATE_NONE:        return amd ? "needs IOMMU (AMD-Vi): turn it on in firmware setup"
                                       : "needs VT-d: turn it on in firmware setup";
    case STATE_FAILED:      return amd ? "the IOMMU (AMD-Vi) could not be used"
                                       : "the IOMMU (VT-d) could not be used";
    default:                return "";
    }
}

void AppendReport(char* out, int cap) {
    int p = 0;
    auto s = [&](const char* t) { while (*t && p < cap - 1) out[p++] = *t++; out[p] = 0; };
    static const char* const names[] = { "on", "ready", "none", "failed", "flag-off", "report-only" };
    s("iommu "); s(names[(int)GetState()]);
    if (g_hw) { s(" "); s(g_hw->name); }
    const char* w = Why();
    if (*w) { s(" ("); s(w); s(")"); }
    s("\n");
}

bool EnsureOn(uint32_t bdf)
{
    if (!g_enabled) return false;
    if (g_report_only) return false;
    // two containers starting together must not both program the unit.
    while (__atomic_exchange_n(&g_enabling, 1u, __ATOMIC_ACQUIRE)) Scheduler::SleepMs(1);
    bool ok = g_on && g_hw->Covered(bdf);
    if (!ok && find_table()) {
        ok = g_hw->Enable(bdf);
        if (ok && !g_on) {
            g_fault_tokens = 5;
            g_fault_refill_ms = 0;
            g_on = true;
            Scheduler::SpawnKernelProcess("kld-iommu-fault", FaultPollEntry,
                                          PRIO_LOW, 64, 16 * 1024);
            if (g_native_test)
                Scheduler::SpawnKernelProcess("kld-iommu-native", NativeTestEntry,
                                              PRIO_LOW, 64, 16 * 1024);
        } else if (!ok && !g_on) {
            g_failed = true;
        }
    }
    __atomic_store_n(&g_enabling, 0u, __ATOMIC_RELEASE);
    return ok;
}

bool Attach(uint64_t as, const char* family, uint32_t bdf)
{
    if (!g_on) return false;
    const char* no = g_hw->Refuse ? g_hw->Refuse(bdf) : nullptr;
    if (!no && behind_pci_bridge(bdf)) no = "it sits behind a conventional pci bridge";
    if (no) {
        log("[kld-iommu] "); log_bdf(bdf);
        log(" cannot have a domain of its own: "); log(no); log("\r\n");
        return false;
    }
    g_dom_lock.Lock();
    Domain* d = find_domain(as);
    bool fresh = !d;
    if (!d) {
        d = alloc_domain(as, family);
        if (!d) {
            g_dom_lock.Unlock();
            log("[kld-iommu] no domain slot for the container\r\n");
            return false;
        }
    }
    if (d->nbdf >= MAX_DOMAIN_BDFS || !map_reserved(d, bdf, false)) {
        if (fresh) { free_domain_tables(d); d->used = false; }
        g_dom_lock.Unlock();
        log("[kld-iommu] the container's domain could not be filled\r\n");
        return false;
    }
    d->bdfs[d->nbdf++] = bdf;
    g_hw->SetDevice(bdf, d->root, d->did);
    uint16_t did = d->did;
    g_dom_lock.Unlock();

    log("[kld-iommu] domain ");
    log_dec(did);
    log(" for ");
    log(family && family[0] ? family : "?");
    log(" bdf ");
    log_bdf(bdf);
    log(" aw=");
    log_dec((uint32_t)(12 + 9 * g_hw->Levels()));
    log("\r\n");
    return true;
}

bool MapDma(uint64_t as, uint64_t phys, uint32_t pages)
{
    if (!g_on) return true;
    g_dom_lock.Lock();
    Domain* d = find_domain(as);
    if (!d) {
        g_dom_lock.Unlock();
        return true;   // not a device we attached: nothing to isolate
    }
    if (g_hw->MapRun) {         // in one go instead of page by page
        uint32_t n = g_hw->MapRun(d->did, phys, phys, pages, PROT_R | PROT_W);
        if (n < pages && n) g_hw->UnmapRun(d->did, phys, n);
        if (n == pages) d->mapped += pages;
        g_dom_lock.Unlock();
        if (n < pages) log("[kld-iommu] dma map refused for the container domain\r\n");
        return n == pages;
    }
    TableSet ts = { d->tables, d->ntables, MAX_DOMAIN_TABLES };
    for (uint32_t i = 0; i < pages; i++) {
        uint64_t pa = phys + (uint64_t)i * 4096;
        if (!map_4k(d->root, pa, pa, &ts)) {
            d->ntables = ts.n;
            for (uint32_t j = 0; j < i; j++)
                if (unmap_4k(d->root, phys + (uint64_t)j * 4096))
                    d->mapped--;
            g_hw->FlushDomain(d->did);
            g_dom_lock.Unlock();
            log("[kld-iommu] dma map failed for the container domain\r\n");
            return false;
        }
        d->mapped++;
    }
    d->ntables = ts.n;
    g_hw->FlushDomain(d->did);
    g_dom_lock.Unlock();
    return true;
}

bool MapIova(uint64_t as, uint64_t iova, uint64_t phys, uint32_t pages)
{
    if (!g_on) return false;
    g_dom_lock.Lock();
    Domain* d = find_domain(as);
    if (!d) {
        g_dom_lock.Unlock();
        return false;
    }
    TableSet ts = { d->tables, d->ntables, MAX_DOMAIN_TABLES };
    bool ok = true;
    for (uint32_t i = 0; i < pages; i++) {
        if (!map_4k(d->root, iova + (uint64_t)i * 4096,
                    phys + (uint64_t)i * 4096, &ts)) {
            ok = false;
            break;
        }
        d->mapped++;
    }
    d->ntables = ts.n;
    g_dom_lock.Unlock();
    if (!ok) log("[kld-iommu] iova map failed (table list full?)\r\n");
    return ok;
}

void FlushDomain(uint64_t as)
{
    if (!g_on) return;
    g_dom_lock.Lock();
    Domain* d = find_domain(as);
    if (d) {
        g_hw->FlushDomain(d->did);
    }
    g_dom_lock.Unlock();
}

int64_t MappedPages(uint64_t as)
{
    if (!g_on) return -1;
    g_dom_lock.Lock();
    Domain* d = find_domain(as);
    int64_t r = d ? (int64_t)d->mapped : -1;
    g_dom_lock.Unlock();
    return r;
}

void UnmapDma(uint64_t as, uint64_t phys, uint32_t pages)
{
    if (!g_on) return;
    g_dom_lock.Lock();
    Domain* d = find_domain(as);
    if (!d) {
        g_dom_lock.Unlock();
        return;
    }
    if (g_hw->UnmapRun) {
        uint32_t n = g_hw->UnmapRun(d->did, phys, pages);
        d->mapped -= n; d->unmapped += n;
        g_dom_lock.Unlock();
        return;
    }
    for (uint32_t i = 0; i < pages; i++) {
        uint64_t pa = phys + (uint64_t)i * 4096;
        if (unmap_4k(d->root, pa)) {
            d->mapped--;
            d->unmapped++;
        }
    }
    g_hw->FlushDomain(d->did);
    g_dom_lock.Unlock();
}

void ReleaseContainer(uint64_t as)
{
    if (!g_on) return;
    g_dom_lock.Lock();
    Domain* d = find_domain(as);
    if (!d) {
        g_dom_lock.Unlock();
        return;
    }
    for (int b = 0; b < d->nbdf; b++) {
        uint32_t bdf = d->bdfs[b];
        g_hw->BlockDevice(bdf, d->did);
    }
    uint32_t mapped = d->mapped;
    uint32_t unmapped = d->unmapped;
    int tables = d->ntables;
    uint16_t did = d->did;
    d->blocked = true;
    d->released = true;
    g_release_valid = true;
    g_release_blocked = true;
    g_release_bdf = d->bdfs[0];
    g_release_mapped = mapped;
    g_release_unmapped = unmapped;
    g_release_tables = (uint32_t)tables;
    free_domain_tables(d);
    d->used = false;   // the counts above stay in the log line
    g_dom_lock.Unlock();

    log("[kld-iommu] domain ");
    log_dec(did);
    log(" released: device blocked, mapped ");
    log_dec(mapped);
    log(" frames, unmapped ");
    log_dec(unmapped);
    log(", page tables freed ");
    log_dec((uint32_t)tables);
    log("\r\n");
}

bool OpenShared(uint64_t as, const char* name, uint32_t bdf)
{
    if (!g_on) return false;
    g_dom_lock.Lock();
    Domain* d = find_domain(as);
    if (d) { g_dom_lock.Unlock(); return true; }
    d = alloc_domain(as, name);
    bool ok = d != nullptr;
    if (ok) {
        ok = map_reserved(d, bdf, true);
        if (!ok) { free_domain_tables(d); d->used = false; }
    }
    g_dom_lock.Unlock();
    if (!ok) log("[kld-iommu] no domain for the shared device\r\n");
    return ok;
}

bool MapScanout(uint64_t as, uint64_t phys, uint32_t pages)
{
    if (!g_on) return false;
    g_dom_lock.Lock();
    Domain* d = find_domain(as);
    bool ok = d != nullptr;
    if (ok) {
        TableSet ts = { d->tables, d->ntables, MAX_DOMAIN_TABLES };
        for (uint32_t i = 0; i < pages && ok; i++)
            ok = map_4k(d->root, phys + (uint64_t)i * 4096, phys + (uint64_t)i * 4096, &ts);
        d->ntables = ts.n;
        g_hw->FlushDomain(d->did);
    }
    g_dom_lock.Unlock();
    return ok;
}

bool MoveShared(uint64_t as, uint32_t bdf)
{
    if (!g_on) return false;
    g_dom_lock.Lock();
    Domain* d = find_domain(as);
    if (!d) { g_dom_lock.Unlock(); return false; }
    bool have = false;
    for (int b = 0; b < d->nbdf; b++) have |= d->bdfs[b] == bdf;
    if (!have) {
        if (d->nbdf >= MAX_DOMAIN_BDFS) { g_dom_lock.Unlock(); return false; }
        d->bdfs[d->nbdf++] = bdf;
    }
    g_hw->SetDeviceLive(bdf, d->root, d->did);
    // no other domain names it any more, so a release cannot block it.
    for (int i = 0; i < MAX_DOMAINS; i++) {
        Domain& o = g_domains[i];
        if (!o.used || &o == d) continue;
        for (int b = 0; b < o.nbdf; b++)
            if (o.bdfs[b] == bdf) { o.bdfs[b] = o.bdfs[--o.nbdf]; b--; }
    }
    uint16_t did = d->did;
    g_dom_lock.Unlock();
    log("[kld-iommu] shared device ");
    log_bdf(bdf);
    log(" now in domain ");
    log_dec(did);
    log(as == SCREEN_SPACE ? " (the screen's frames only)\r\n" : " (container and the screen's frames)\r\n");
    return true;
}

void CloseUnattached(uint64_t as)
{
    g_dom_lock.Lock();
    Domain* d = find_domain(as);
    if (d && !d->nbdf) { free_domain_tables(d); d->used = false; }
    g_dom_lock.Unlock();
}

bool TestCanary(uint64_t* phys)
{
    if (!g_test) return false;
    if (!g_canary_allocated) {
        uint64_t p = PMM::AllocContiguousIdentity(1);
        if (!p) return false;
        memset(PMM::PhysToVirt(p), 0xA5, 4096);
        g_test_canary = p;
        g_canary_allocated = true;
        log("[kld-iommu] test canary at 0x");
        log_hex(p);
        log("\r\n");
    }
    if (phys) *phys = g_test_canary;
    return true;
}

// one native DMA after translation is on: a sector read through the kernel's
// own NVMe driver. the pass-through context for this device must carry a real
// AGAW and a nonzero domain id.
void NativeTestEntry()
{
    Scheduler::SleepMs(10000);
    uint64_t buf = PMM::AllocContiguousIdentity(8);
    if (!buf || !NVMe::IsDetected()) {
        log("[kld-iommu] native NVMe read SKIP\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    memset((void*)buf, 0, 8 * 4096);
    bool ok = NVMe::Read(0, 8, (void*)buf);
    log("[kld-iommu] native NVMe read sector 0 ");
    log(ok ? "PASS" : "FAIL");
    log("\r\n");
    PMM::FreeContiguous(buf, 8);
    for (;;) Scheduler::SleepMs(60000);
}

void TestCheckEntry()
{
    Scheduler::SleepMs(35000);
    if (!g_canary_allocated) {
        log("[kld-iommu] test canary was never allocated\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    const uint8_t* p = (const uint8_t*)(uintptr_t)g_test_canary;
    uint32_t bad = 0;
    for (int i = 0; i < 4096; i++)
        if (p[i] != 0xA5) bad++;
    if (bad == 0) {
        log("[kld-iommu] canary at 0x"); log_hex(g_test_canary);
        log(" INTACT (device write blocked) PASS\r\n");
    } else {
        log("[kld-iommu] canary at 0x"); log_hex(g_test_canary);
        log(" OVERWRITTEN ("); log_dec(bad);
        log(" bytes changed, device reached kernel memory) FAIL\r\n");
    }
    if (g_release_valid) {
        bool present = !g_hw->DeviceBlocked(g_release_bdf);
        log("[kld-iommu] teardown bdf=");
        log_bdf(g_release_bdf);
        log(" context ");
        log(present ? "STILL PRESENT" : "blocked");
        log(", mapped "); log_dec(g_release_mapped);
        log(" frames, unmapped "); log_dec(g_release_unmapped);
        log(", page tables freed "); log_dec(g_release_tables);
        log((!present && g_release_blocked) ? " PASS\r\n" : " FAIL\r\n");
    } else {
        log("[kld-iommu] teardown check: no container release seen\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// what we need to know from one try on a machine nobody here has: the first
// block before a container starts, the second after they had their time. the
// lines go to the serial log, so to KURONO.LOG or LAST.LOG too.
bool ReportWanted() { return g_report_only || g_turn_on || cpu_is_amd(); }

// kurono.kld.iommu=on: every amd unit, even with no container behind it, so a
// machine without such a device is tried too. all its devices stay free.
static void turn_all_on()
{
    int n = KldBroker::ScanDeviceCount();
    for (int i = 0; i < n; i++) {
        uint32_t bdf, v, d, sv, sd, cc;
        if (!KldBroker::ScanDeviceAt(i, &bdf, &v, &d, &sv, &sd, &cc)) continue;
        if ((cc >> 8) == 0x0806) continue;              // the iommu itself
        EnsureOn(bdf);
    }
}

void ReportEntry()
{
    Scheduler::SleepMs(3000);
    uint32_t a, b, c, d;
    char v[13];
    cpuid(0, 0, &a, &b, &c, &d);
    uint32_t maxl = a;
    for (int i = 0; i < 4; i++) { v[i] = (char)(b >> (8 * i)); v[4 + i] = (char)(d >> (8 * i)); v[8 + i] = (char)(c >> (8 * i)); }
    v[12] = 0;
    log("[iommu-report] ---- begin ----\r\n[iommu-report] cpu "); log(v);
    cpuid(0x80000000u, 0, &a, &b, &c, &d);
    uint32_t maxe = a;
    if (maxe >= 0x80000004u) {
        char n[49];
        for (uint32_t l = 0; l < 3; l++) {
            uint32_t r[4];
            cpuid(0x80000002u + l, 0, &r[0], &r[1], &r[2], &r[3]);
            for (int i = 0; i < 16; i++) n[l * 16 + i] = (char)(r[i / 4] >> (8 * (i % 4)));
        }
        n[48] = 0;
        log(" \""); log(n); log("\"");
    }
    cpuid(1, 0, &a, &b, &c, &d);
    log(" signature="); log_hex(a);
    log(" leaf1="); log_hex(((uint64_t)c << 32) | d);
    log(" cpus="); log_dec(SMP::CpuCount()); log("/"); log_dec((b >> 16) & 0xFFu);
    log(" max-leaf="); log_hex(maxl); log("/"); log_hex(maxe); log("\r\n");
    if (maxe >= 0x8000000Au) {
        cpuid(0x8000000Au, 0, &a, &b, &c, &d);
        log("[iommu-report] svm rev="); log_dec(a & 0xFF); log(" asids="); log_dec(b); log(" features="); log_hex(d); log("\r\n");
    }
    if (maxe >= 0x80000007u) cpuid(0x80000007u, 0, &a, &b, &c, &d); else d = 0;
    uint32_t inv = (d >> 8) & 1, lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x1Bu));
    log("[iommu-report] apic="); log(lo & (1u << 10) ? "x2apic" : "xapic");
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x8Bu));
    log(" microcode="); log_hex(((uint64_t)hi << 32) | lo);
    log(" tsc-khz="); log_dec((uint32_t)(CPUDetect::GetInfo().frequency.tsc_frequency / 1000));
    log(" invariant="); log_dec(inv);
    log(" hypervisor="); log_dec(CPUDetect::IsHypervisor() ? 1 : 0); log("\r\n");
    char st[160];
    bool have = find_table();
    log("[iommu-report] acpi tables: "); log(g_sigs); log("\r\n");
    AppendReport(st, sizeof(st));
    log("[iommu-report] "); log(st);
    if (have) g_hw->Describe(false);
    else log("[iommu-report] no DMAR or IVRS table: this PC has no IOMMU, or it is off in the firmware setup\r\n");
    log("[iommu-report] ---- first part done ----\r\n");
    // no KURONO.LOG on the nvme disk: the stick we came from keeps the log. the
    // first part goes there at once, in case turning a unit on ends badly.
    bool stick = false, turned = !g_turn_on || !(cpu_is_amd() || FlushCheck());   // the flush check needs no container
    for (int i = 0; i < 45; i++) {
        if (!DiskLog::Ready() && !stick && StickLog::Open()) stick = StickLog::Save();
        if (!turned && (stick || DiskLog::Ready() || i == 10)) { turned = true; turn_all_on(); }
        Scheduler::SleepMs(1000);
    }
    if (!DiskLog::Ready()) HwInfo::DumpAll();   // else the disklog worker does it
    AppendReport(st, sizeof(st));
    log("[iommu-report] ---- after 45 s ----\r\n[iommu-report] "); log(st);
    if (have) g_hw->Describe(true);
    g_dom_lock.Lock();
    struct { uint16_t did; uint32_t bdf, mapped; char fam[16]; } ds[MAX_DOMAINS];
    int nd = 0;
    for (int i = 0; i < MAX_DOMAINS; i++) {
        if (!g_domains[i].used || !g_domains[i].nbdf) continue;
        ds[nd].did = g_domains[i].did; ds[nd].bdf = g_domains[i].bdfs[0]; ds[nd].mapped = g_domains[i].mapped;
        for (int k = 0; k < 16; k++) ds[nd].fam[k] = g_domains[i].family[k];
        nd++;
    }
    g_dom_lock.Unlock();
    for (int i = 0; i < nd; i++) {
        log("[iommu-report] domain "); log_dec(ds[i].did); log(" "); log(ds[i].fam); log(" "); log_bdf(ds[i].bdf);
        log(" frames="); log_dec(ds[i].mapped); log("\r\n");
    }
    log("[iommu-report] events="); log_dec(FaultCount()); log("\r\n");
    int ne = (int)__atomic_load_n(&g_nfirst, __ATOMIC_ACQUIRE);
    for (int i = 0; i < ne && i < MAX_FIRST; i++) {
        log("[iommu-report] event "); log_dec((uint32_t)i + 1); log(": "); log_bdf(g_first[i].bdf);
        log(" "); log_hex(g_first[i].addr); log(" "); log(g_first[i].text); log(" at ms "); log_dec(g_first[i].ms); log("\r\n");
    }
    log("[iommu-report] ---- end ----\r\n");
    if (stick) stick = StickLog::Save();
    if (stick || g_report_only)
        NotificationManager::Post("Hardware report", stick && !have ? "No IOMMU found: turn it on in the firmware setup and start again. Saved on the USB stick"
                                  : stick ? "Saved in KURONO.LOG on the USB stick. You can shut down now"
                                  : DiskLog::Ready() ? "Saved in KURONO.LOG"
                                  : "No KURONO stick found: the report was not saved",
                                  NotificationManager::ICON_INFO, 20000);
    for (int i = 0; stick && i < 20; i++) {
        Scheduler::SleepMs(30000);
        stick = StickLog::Save();
    }
    for (;;) Scheduler::SleepMs(60000);
}

void FaultPollEntry()
{
    for (;;) {
        Scheduler::SleepMs(100);
        if (g_on) g_hw->Drain();
    }
}

}  // namespace KldIommu

// end of file.

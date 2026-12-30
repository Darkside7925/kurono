// the amd half: amd-vi, from the acpi IVRS table. written from the "AMD I/O
// Virtualization Technology (IOMMU) Specification" (48882); section names in
// the comments are its. kld_iommu_hw.h says what belongs here.

#include "../drivers/timer.h"
#include "kld_iommu_hw.h"
#include "kld_broker.h"
#include "pmm.h"
#include "../proc/scheduler.h"

namespace KldIommu {

namespace {

// registers
constexpr uint32_t REG_DEVTAB   = 0x0000;
constexpr uint32_t REG_CMDBUF   = 0x0008;
constexpr uint32_t REG_EVTLOG   = 0x0010;
constexpr uint32_t REG_CONTROL  = 0x0018;
constexpr uint32_t REG_EXCLBASE = 0x0020;
constexpr uint32_t REG_EXCLLIM  = 0x0028;
constexpr uint32_t REG_EFR      = 0x0030;
constexpr uint32_t REG_EFR2     = 0x01A0;
constexpr uint32_t REG_CMDHEAD  = 0x2000;
constexpr uint32_t REG_CMDTAIL  = 0x2008;
constexpr uint32_t REG_EVTHEAD  = 0x2010;
constexpr uint32_t REG_EVTTAIL  = 0x2018;
constexpr uint32_t REG_STATUS   = 0x2020;
constexpr uint64_t MMIO_BYTES   = 0x4000;

constexpr uint64_t CTL_IOMMU_EN  = 1ull << 0;
constexpr uint64_t CTL_HTTUN     = 1ull << 1;
constexpr uint64_t CTL_EVTLOG_EN = 1ull << 2;
constexpr uint64_t CTL_INVTO_1S  = 4ull << 5;
constexpr uint64_t CTL_PASSPW    = 1ull << 8;
constexpr uint64_t CTL_RESPASSPW = 1ull << 9;
constexpr uint64_t CTL_COHERENT  = 1ull << 10;
constexpr uint64_t CTL_ISOC      = 1ull << 11;
constexpr uint64_t CTL_CMDBUF_EN = 1ull << 12;
constexpr uint64_t CTL_GA_EN     = 1ull << 17;
constexpr uint64_t CTL_XT_EN     = 1ull << 50;

constexpr uint64_t EFR_XT  = 1ull << 2;
constexpr uint64_t EFR_IA  = 1ull << 6;
constexpr uint64_t EFR_GA  = 1ull << 7;
constexpr uint64_t EFR_SNP = 1ull << 63;

constexpr uint32_t STS_EVT_OVERFLOW = 1u << 0;
constexpr uint32_t STS_EVT_RUN      = 1u << 3;
constexpr uint32_t STS_CMD_RUN      = 1u << 4;

// device table entry, four qwords
constexpr uint64_t DTE_V    = 1ull << 0;
constexpr uint64_t DTE_TV   = 1ull << 1;
constexpr uint64_t DTE_IR   = 1ull << 61;
constexpr uint64_t DTE_IW   = 1ull << 62;
constexpr uint64_t DTE2_IV      = 1ull << 0;
constexpr uint64_t DTE2_LEN256  = 8ull << 1;
constexpr uint64_t DTE2_REMAP   = 2ull << 60;    // IntCtl: fixed and arbitrated go through the table
constexpr uint64_t ADDR_MASK    = 0x000FFFFFFFFFF000ull;

// page table entries
constexpr uint64_t PTE_PR = 1ull << 0;
constexpr uint64_t PTE_FC = 1ull << 60;          // coherent, whatever the device asks
constexpr uint64_t PTE_IR = 1ull << 61;
constexpr uint64_t PTE_IW = 1ull << 62;

constexpr int MAX_UNITS   = 8;
constexpr int MAX_RANGES  = 256;
constexpr int MAX_IVMD    = 32;
constexpr int MAX_SPECIAL = 16;
constexpr int MAX_IRT     = 16;
constexpr int CMD_ENTRIES = 256;
constexpr int EVT_ENTRIES = 256;
constexpr uint16_t DID_PASS = 1;                 // everything that is in no container

struct Unit {
    uint64_t base;
    uint16_t rid;            // the iommu's own pci function
    uint16_t cap;            // its capability block
    uint32_t cap_base;       // base address low there, bit 0 = registers on
    uint8_t  type;           // IVHD type used
    uint8_t  flags;
    uint64_t efr_acpi;
    bool     mapped;
    bool     on;
    const char* why;         // why it could not be used
    uint64_t efr;
    uint64_t ctl_seen;       // control register as the firmware left it
    uint64_t cmd, evt, sem;  // ring and wait word frames
    uint32_t evt_head;       // next event to read
    uint32_t cmd_tail;
    uint64_t seq;
};

// one IVHD device entry: requester ids lo..hi, the id they appear under when
// they have an alias, and the entry's data byte. later entries win.
struct Range {
    uint16_t lo, hi, alias;
    uint8_t  data;
    uint8_t  unit;
    bool     has_alias;
};

struct Ivmd { uint16_t lo, hi; uint8_t flags; uint64_t base, len; };
struct Special { uint8_t kind, handle; uint16_t rid; uint8_t unit; };

struct Irt { bool used; uint16_t rid; uint64_t phys; };

Unit    g_units[MAX_UNITS];
int     g_nunits;
Range   g_ranges[MAX_RANGES];
Ivmd    g_ivmd[MAX_IVMD];
int     g_nranges, g_nivmd;
Special g_special[MAX_SPECIAL];
int     g_nspecial;
uint32_t g_ivinfo;
int     g_other_segments;    // IVHD blocks of other pci segments, not used
bool    g_table_full;

uint64_t g_devtab;           // 64k entries of 32 bytes, shared by the units
uint64_t g_blank;
bool     g_ga, g_xt;         // 128 bit interrupt entries, 32 bit destinations
Irt      g_irt[MAX_IRT];
bool     g_event_note;
// command rings, interrupt tables. taken with interrupts off: the broker
// frees vectors under its own irq lock.
Spinlock g_cmd_lock;

uint32_t rd32(uint64_t b, uint32_t o) { return *(volatile uint32_t*)(uintptr_t)(b + o); }
void     wr32(uint64_t b, uint32_t o, uint32_t v) { *(volatile uint32_t*)(uintptr_t)(b + o) = v; }
uint64_t rd64(uint64_t b, uint32_t o) { return *(volatile uint64_t*)(uintptr_t)(b + o); }
void     wr64(uint64_t b, uint32_t o, uint64_t v) { *(volatile uint64_t*)(uintptr_t)(b + o) = v; }

// the waits here run with interrupts off, where the scheduler's clock stands
// still on the ticking cpu: the tsc clock does not.
uint64_t now_ms() { return Timer::GetRealMs64(); }

uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint64_t le64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

// IVRS
void add_range(uint16_t lo, uint16_t hi, uint8_t data, int unit, bool has_alias, uint16_t alias) {
    if (g_nranges >= MAX_RANGES) { g_table_full = true; return; }
    Range& r = g_ranges[g_nranges++];
    r.lo = lo; r.hi = hi; r.data = data; r.unit = (uint8_t)unit;
    r.has_alias = has_alias; r.alias = alias;
}

// the device entries of one IVHD block
void parse_devices(const uint8_t* p, const uint8_t* end, int unit) {
    bool open = false, open_alias = false;
    uint16_t start = 0, alias = 0;
    uint8_t data = 0;
    while (p < end) {
        uint8_t t = p[0];
        uint32_t len;
        if (t < 0x40) len = 4;
        else if (t < 0x80) len = 8;
        else if (t == 0xF0) len = p + 22 <= end ? 22u + p[21] : 0;   // acpi hid entry, uid of p[21] bytes
        else len = 0;                                                   // a length nobody defined
        if (!len || p + len > end) break;
        uint16_t rid = le16(p + 1);
        switch (t) {
        case 0x01: add_range(0, 0xFFFF, p[3], unit, false, 0); break;           // all
        case 0x02: add_range(rid, rid, p[3], unit, false, 0); break;            // select
        case 0x46: add_range(rid, rid, p[3], unit, false, 0); break;            // extended select
        case 0x42: add_range(rid, rid, p[3], unit, true, le16(p + 5)); break;   // alias select
        case 0x03: case 0x47: case 0x43:                                        // range start
            open = true; open_alias = t == 0x43;
            start = rid; data = p[3]; alias = open_alias ? le16(p + 5) : 0;
            break;
        case 0x04:                                                              // range end
            if (open && rid >= start) add_range(start, rid, data, unit, open_alias, alias);
            open = false;
            break;
        case 0x48:                                                              // ioapic or hpet
            add_range(le16(p + 5), le16(p + 5), p[3], unit, false, 0);
            if (g_nspecial < MAX_SPECIAL) {
                Special& s = g_special[g_nspecial++];
                s.kind = p[7]; s.handle = p[4]; s.rid = le16(p + 5); s.unit = (uint8_t)unit;
            }
            break;
        case 0xF0: add_range(rid, rid, p[3], unit, false, 0); break;            // acpi device
        default: break;
        }
        p += len;
    }
}

bool amd_parse(const uint8_t* t, uint32_t len) {
    if (len < 48) return false;
    uint8_t sum = 0;
    for (uint32_t i = 0; i < len; i++) sum = (uint8_t)(sum + t[i]);
    if (sum) {
        Log("[kld-iommu] IVRS checksum is wrong, table not used\r\n");
        return false;
    }
    g_ivinfo = (uint32_t)(le16(t + 36) | ((uint32_t)le16(t + 38) << 16));

    // the same iommu can appear as type 10h, 11h and 40h: the highest one a
    // reader knows is the one to use.
    for (uint32_t p = 48; p + 24 <= len;) {
        const uint8_t* e = t + p;
        uint32_t el = le16(e + 2);
        if (el < 4 || p + el > len) break;
        uint8_t ty = e[0];
        uint32_t hdr = ty == 0x10 ? 24 : 40;
        if ((ty == 0x10 || ty == 0x11 || ty == 0x40) && el >= hdr) {
            if (le16(e + 16) != 0) {
                if (ty == 0x10) g_other_segments++;
            } else {
                uint16_t rid = le16(e + 4);
                int u = 0;
                while (u < g_nunits && g_units[u].rid != rid) u++;
                if (u < MAX_UNITS && le64(e + 8)) {
                    if (u == g_nunits) g_nunits++;
                    if (ty > g_units[u].type) {
                        Unit& n = g_units[u];
                        n.type = ty; n.flags = e[1]; n.rid = rid; n.cap = le16(e + 6);
                        n.base = le64(e + 8);
                        n.efr_acpi = ty == 0x10 ? 0 : le64(e + 24);
                    }
                }
            }
        }
        p += el;
    }
    for (uint32_t p = 48; p + 24 <= len;) {
        const uint8_t* e = t + p;
        uint32_t el = le16(e + 2);
        if (el < 4 || p + el > len) break;
        uint8_t ty = e[0];
        if ((ty == 0x10 || ty == 0x11 || ty == 0x40) && el >= (ty == 0x10 ? 24u : 40u) && le16(e + 16) == 0) {
            uint16_t rid = le16(e + 4);
            for (int u = 0; u < g_nunits; u++)
                if (g_units[u].rid == rid && g_units[u].type == ty)
                    parse_devices(e + (ty == 0x10 ? 24 : 40), e + el, u);
        }
        // memory a device must keep reaching (unity) or that bypasses the
        // iommu (exclusion). an exclusion range is mapped as a unity range of
        // its devices instead, so nothing ever bypasses.
        if (ty >= 0x20 && ty <= 0x22 && el >= 32 && le16(e + 8) == 0) {
            if (g_nivmd < MAX_IVMD) {
                Ivmd& m = g_ivmd[g_nivmd++];
                m.flags = e[1];
                m.lo = ty == 0x20 ? 0 : le16(e + 4);
                m.hi = ty == 0x20 ? 0xFFFF : ty == 0x21 ? m.lo : le16(e + 6);
                m.base = le64(e + 16);
                m.len = le64(e + 24);
            } else {
                g_table_full = true;
            }
        }
        p += el;
    }
    return g_nunits > 0;
}

const Range* range_of(uint16_t rid) {
    for (int i = g_nranges - 1; i >= 0; i--)
        if (rid >= g_ranges[i].lo && rid <= g_ranges[i].hi) return &g_ranges[i];
    return nullptr;
}
int unit_of(uint16_t rid) { const Range* r = range_of(rid); return r ? r->unit : -1; }
uint16_t alias_of(uint16_t rid) {
    // the alias of the last entry that names one: a plain entry after it only
    // changes the data byte.
    for (int i = g_nranges - 1; i >= 0; i--)
        if (g_ranges[i].has_alias && rid >= g_ranges[i].lo && rid <= g_ranges[i].hi) return g_ranges[i].alias;
    return rid;
}

// commands
bool wait_ms(uint64_t base, uint32_t reg, uint32_t bits, bool set, int ms) {
    uint64_t t0 = now_ms();
    do {
        uint32_t v = rd32(base, reg);
        if (((v & bits) != 0) == set) return true;
        __asm__ __volatile__("pause");
    } while (now_ms() - t0 < (uint64_t)ms);
    return false;
}

void cmd_put(Unit& u, uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3) {
    uint32_t next = (u.cmd_tail + 1) % CMD_ENTRIES;
    uint64_t t0 = now_ms();
    while ((rd32(u.base, REG_CMDHEAD) >> 4) == next && now_ms() - t0 < 100)
        __asm__ __volatile__("pause");
    volatile uint32_t* c = (volatile uint32_t*)(uintptr_t)(u.cmd + (uint64_t)u.cmd_tail * 16);
    c[0] = d0; c[1] = d1; c[2] = d2; c[3] = d3;
    __sync_synchronize();
    u.cmd_tail = next;
    wr32(u.base, REG_CMDTAIL, next * 16);
}

void put_all(Unit& u);

// COMPLETION_WAIT: the unit writes a fresh number once everything before it
// is done.
bool cmd_wait_once(Unit& u) {
    uint64_t want = ++u.seq;
    volatile uint64_t* sem = (volatile uint64_t*)(uintptr_t)u.sem;
    cmd_put(u, (uint32_t)(u.sem & 0xFFFFFFF8u) | 1u, (1u << 28) | (uint32_t)((u.sem >> 32) & 0xFFFFFu),
            (uint32_t)want, (uint32_t)(want >> 32));
    uint64_t t0 = now_ms();
    while (*sem != want) {
        if (now_ms() - t0 > 100) return *sem == want;
        __asm__ __volatile__("pause");
    }
    return true;
}

void cmd_wait(Unit& u) {
    if (cmd_wait_once(u)) return;
    // an illegal command or a device that answered no iotlb request stops the
    // ring: restart it and drop everything the unit cached.
    Log("[kld-iommu] amd-vi command wait timeout, status "); LogHex(rd32(u.base, REG_STATUS));
    Log(", restarting the ring\r\n");
    uint64_t ctl = rd64(u.base, REG_CONTROL);
    wr64(u.base, REG_CONTROL, ctl & ~CTL_CMDBUF_EN);
    wait_ms(u.base, REG_STATUS, STS_CMD_RUN, false, 10);
    wr64(u.base, REG_CMDHEAD, 0);
    wr64(u.base, REG_CMDTAIL, 0);
    u.cmd_tail = 0;
    u.evt_head = 0;
    wr64(u.base, REG_CONTROL, ctl | CTL_CMDBUF_EN);
    put_all(u);
    if (!cmd_wait_once(u)) Log("[kld-iommu] amd-vi command ring stays stuck\r\n");
}

void put_dte(Unit& u, uint16_t rid)   { cmd_put(u, rid, 2u << 28, 0, 0); }
void put_irt(Unit& u, uint16_t rid)   { cmd_put(u, rid, 5u << 28, 0, 0); }
// every page of one domain, page directory entries too
void put_pages(Unit& u, uint16_t did) { cmd_put(u, 0, (3u << 28) | did, 0xFFFFF003u, 0x7FFFFFFFu); }
void put_all(Unit& u) {
    if (u.efr & EFR_IA) { cmd_put(u, 0, 8u << 28, 0, 0); return; }
    // no INVALIDATE_IOMMU_ALL: every device, every domain in use here.
    for (uint32_t r = 0; r < 0x10000; r++) {
        put_dte(u, (uint16_t)r);
        if ((r & 63) == 63) cmd_wait_once(u);
    }
    for (uint16_t d = 0; d < 32; d++) put_pages(u, d);
    for (uint32_t r = 0; r < 0x10000; r++) {
        put_irt(u, (uint16_t)r);
        if ((r & 63) == 63) cmd_wait_once(u);
    }
}

template <typename F> void on_units(F f) {
    for (int i = 0; i < g_nunits; i++)
        if (g_units[i].on) { f(g_units[i]); cmd_wait(g_units[i]); }
}

void amd_flush_domain(uint16_t did) {
    SpinLockGuard g(g_cmd_lock);
    on_units([&](Unit& u) { put_pages(u, did); });
}

// device table
uint64_t* dte(uint16_t rid) { return (uint64_t*)(uintptr_t)(g_devtab + (uint64_t)rid * 32); }

// the unit reads an entry as two 16 byte halves, each written in one go.
void write16(uint64_t* p, uint64_t lo, uint64_t hi) {
    uint64_t olo = p[0], ohi = p[1];
    bool ok = false;
    while (!ok)
        __asm__ __volatile__("lock cmpxchg16b %1; setz %0"
                             : "=q"(ok), "+m"(*(__int128*)p), "+a"(olo), "+d"(ohi)
                             : "b"(lo), "c"(hi) : "cc", "memory");
}

// SysMgt from the IVHD data byte (bits 5:4 -> entry bits 105:104)
uint64_t sysmgt(uint8_t data) { return ((uint64_t)(data >> 4) & 3) << 40; }

void fill_devtab() {
    for (uint32_t r = 0; r < 0x10000; r++) {
        uint64_t* e = dte((uint16_t)r);
        const Range* g = range_of((uint16_t)r);
        uint8_t data = g ? g->data : 0;
        e[0] = DTE_V | DTE_TV | DTE_IR | DTE_IW;        // mode 0: addresses pass unchanged
        e[1] = DID_PASS | sysmgt(data);
        // IV = 0: interrupts pass unchanged too. Init, EInt, NMI, Lint0, Lint1
        // pass as the firmware lists them for this device.
        e[2] = ((uint64_t)(data & 1) << 56) | ((uint64_t)((data >> 1) & 1) << 57) |
               ((uint64_t)((data >> 2) & 1) << 58) | ((uint64_t)((data >> 6) & 1) << 62) |
               ((uint64_t)((data >> 7) & 1) << 63);
        e[3] = 0;
    }
}

Irt* irt_of(uint16_t rid) {
    for (int i = 0; i < MAX_IRT; i++) if (g_irt[i].used && g_irt[i].rid == rid) return &g_irt[i];
    return nullptr;
}

int bus_levels() { int f = ForcedLevels(); return f ? f : 4; }

void write_dte(uint16_t rid, uint16_t irt_rid, uint64_t root, uint16_t did, bool live) {
    uint64_t* e = dte(rid);
    const Range* g = range_of(rid);
    uint64_t lo0 = DTE_V | DTE_TV | DTE_IR | DTE_IW | ((uint64_t)bus_levels() << 9) | (root & ADDR_MASK);
    // no iotlb bit: a device in a container may not use translated requests.
    uint64_t lo1 = did | sysmgt(g ? g->data : 0);
    Irt* t = irt_of(irt_rid);
    // no table = every interrupt of this device is refused, never let through
    uint64_t hi0 = DTE2_IV | (t ? (t->phys & ADDR_MASK) | DTE2_LEN256 | DTE2_REMAP : 0);
    SpinLockGuard l(g_cmd_lock);
    uint16_t before = (uint16_t)e[1];                    // what it could reach until now goes too
    if (!live) {
        write16(e, DTE_V | DTE_TV, lo1);                 // no read, no write
        on_units([&](Unit& u) { put_dte(u, rid); });
    }
    write16(e + 2, hi0, 0);
    write16(e, lo0, lo1);
    on_units([&](Unit& u) { put_dte(u, rid); put_irt(u, rid); put_pages(u, did); if (before != did) put_pages(u, before); });
}

Irt* make_irt(uint16_t rid) {
    if (Irt* t = irt_of(rid)) return t;
    uint64_t p = AllocPage();
    if (!p) return nullptr;
    SpinLockGuard l(g_cmd_lock);
    for (int i = 0; i < MAX_IRT; i++) {
        if (g_irt[i].used) continue;
        g_irt[i].rid = rid;
        g_irt[i].phys = p;
        g_irt[i].used = true;
        return &g_irt[i];
    }
    PMM::FreeContiguous(p, 1);
    return nullptr;
}

void set_device(uint32_t bdf, uint64_t root, uint16_t did, bool live) {
    uint16_t rid = BdfToRid(bdf), al = alias_of(rid);
    if (!make_irt(rid)) {
        Log("[kld-iommu] no interrupt table for "); LogBdf(bdf);
        Log(": its message interrupts stay off\r\n");
    }
    write_dte(rid, rid, root, did, live);
    if (al != rid) write_dte(al, rid, root, did, live);
}
void amd_set_device(uint32_t bdf, uint64_t root, uint16_t did) { set_device(bdf, root, did, false); }
void amd_set_device_live(uint32_t bdf, uint64_t root, uint16_t did) { set_device(bdf, root, did, true); }

void amd_block_device(uint32_t bdf, uint16_t did) {
    uint16_t rid = BdfToRid(bdf), al = alias_of(rid);
    uint64_t gone = 0;
    {
        SpinLockGuard l(g_cmd_lock);
        for (int k = 0; k < (al != rid ? 2 : 1); k++) {
            uint16_t r = k ? al : rid;
            uint64_t* e = dte(r);
            write16(e, DTE_V | DTE_TV, e[1]);
            write16(e + 2, DTE2_IV, 0);
            on_units([&](Unit& u) { put_dte(u, r); put_irt(u, r); put_pages(u, did); });
        }
        if (Irt* t = irt_of(rid)) { gone = t->phys; t->used = false; }
    }
    if (gone) PMM::FreeContiguous(gone, 1);
}

bool amd_device_blocked(uint32_t bdf) {
    if (!g_devtab) return false;
    uint16_t rid = BdfToRid(bdf);
    uint64_t a = dte(rid)[0], b = dte(alias_of(rid))[0];
    return (a & DTE_V) && !((a | b) & (DTE_IR | DTE_IW));
}

// a requester id used by more than one function cannot be given away
const char* amd_refuse(uint32_t bdf) {
    uint16_t rid = BdfToRid(bdf), al = alias_of(rid);
    int n = KldBroker::ScanDeviceCount();
    for (int i = 0; i < n; i++) {
        uint32_t b, v, d, sv, sd, cc;
        if (!KldBroker::ScanDeviceAt(i, &b, &v, &d, &sv, &sd, &cc) || b == bdf) continue;
        uint16_t o = BdfToRid(b);
        if (alias_of(o) == al || alias_of(o) == rid || (o == al && ((cc >> 8) & 0xFFFFu) != 0x0604u))
            return "another device uses the same requester id";
    }
    return nullptr;
}

// interrupts: the index the unit takes from the message is its data, which the
// broker sets to the vector. so entry N lets exactly vector N through, to one
// cpu; every entry nobody asked for refuses.
bool amd_irq_allow(uint32_t bdf, uint32_t vector, uint32_t apic) {
    uint16_t rid = BdfToRid(bdf);
    SpinLockGuard l(g_cmd_lock);
    Irt* t = irt_of(rid);
    if (!t) return false;
    if (vector > 255) return false;
    if (g_ga) {
        uint64_t* e = (uint64_t*)(uintptr_t)(t->phys + vector * 16);
        write16(e, 1ull | ((uint64_t)(apic & 0xFFFFFFu) << 8), vector | ((uint64_t)(apic >> 24) << 56));
    } else {
        *(volatile uint32_t*)(uintptr_t)(t->phys + vector * 4) = 1u | ((apic & 0xFFu) << 8) | (vector << 16);
    }
    uint16_t al = alias_of(rid);
    on_units([&](Unit& u) { put_irt(u, rid); if (al != rid) put_irt(u, al); });
    return true;
}

void amd_irq_revoke(uint32_t bdf, uint32_t vector) {
    uint16_t rid = BdfToRid(bdf);
    SpinLockGuard l(g_cmd_lock);
    Irt* t = irt_of(rid);
    if (!t || vector > 255) return;
    if (g_ga) write16((uint64_t*)(uintptr_t)(t->phys + vector * 16), 0, 0);
    else *(volatile uint32_t*)(uintptr_t)(t->phys + vector * 4) = 0;
    uint16_t al = alias_of(rid);
    on_units([&](Unit& u) { put_irt(u, rid); if (al != rid) put_irt(u, al); });
}

// page tables: next level in bits 11:9, 0 = this maps a page. an entry with
// no rights set cannot be a table on the way to a page.
uint64_t amd_table_entry(uint64_t phys, int level) {
    return PTE_PR | PTE_IR | PTE_IW | ((uint64_t)(level - 1) << 9) | (phys & ADDR_MASK);
}
uint64_t amd_leaf_entry(uint64_t phys, int, uint32_t prot) {
    return PTE_PR | PTE_FC | ((prot & PROT_R) ? PTE_IR : 0) | ((prot & PROT_W) ? PTE_IW : 0) | (phys & ADDR_MASK);
}
bool amd_is_leaf(uint64_t e, int level) { return level == 1 || ((e >> 9) & 7) == 0; }
void amd_flush_mem(uint64_t, uint64_t) { __sync_synchronize(); }   // the unit reads its tables coherently

bool amd_reserved(uint32_t bdf, bool, int i, uint64_t* base, uint64_t* end, uint32_t* prot) {
    uint16_t rid = BdfToRid(bdf), al = alias_of(rid);
    for (int k = 0; k < g_nivmd; k++) {
        const Ivmd& m = g_ivmd[k];
        if (!((rid >= m.lo && rid <= m.hi) || (al >= m.lo && al <= m.hi))) continue;
        if (i--) continue;
        *base = m.base;
        *end = m.base + m.len;
        *prot = (m.flags & 8) ? (PROT_R | PROT_W)       // exclusion range
                              : ((m.flags >> 1) & 3);   // IR, IW
        return true;
    }
    return false;
}

uint32_t amd_requester(uint32_t bdf) { return RidToBdf(alias_of(BdfToRid(bdf))); }

// bring-up
void cpu_family_model(uint32_t* fam, uint32_t* model) {
    uint32_t a = 1, b, c, d;
    __asm__ __volatile__("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
    *fam = (a >> 8) & 0xF; *model = (a >> 4) & 0xF;
    if (*fam == 0xF) { *fam += (a >> 20) & 0xFF; *model |= ((a >> 16) & 0xF) << 4; }
}

// two chipset errata of family 15h the firmware may have left open, as linux
// closes them: 746 (models 10h-1fh, clock gating) and the ats write check
// (30h-3fh). both sit in the iommu function's indirect config space.
void errata(const Unit& u) {
    uint32_t fam, model;
    cpu_family_model(&fam, &model);
    if (fam != 0x15) return;
    uint32_t reg = model >= 0x10 && model <= 0x1F ? 0x90 : model >= 0x30 && model <= 0x3F ? 0x47 : 0;
    uint32_t bit = reg == 0x90 ? 4u : 1u;
    if (!reg) return;
    uint32_t bdf = RidToBdf(u.rid);
    uint8_t bus = (uint8_t)(bdf >> 16), dev = (uint8_t)(bdf >> 8), fn = (uint8_t)(bdf & 7);
    KldBroker::CfgWrite32Locked(bus, dev, fn, 0xF0, reg);
    uint32_t v = KldBroker::CfgRead32Locked(bus, dev, fn, 0xF4);
    if (v & bit) return;
    KldBroker::CfgWrite32Locked(bus, dev, fn, 0xF0, reg | 0x100u);
    KldBroker::CfgWrite32Locked(bus, dev, fn, 0xF4, v | bit);
    KldBroker::CfgWrite32Locked(bus, dev, fn, 0xF0, reg);
    Log("[kld-iommu] amd-vi family 15h erratum bit set, index "); LogHex(reg); Log("\r\n");
}

bool cpu_in_x2apic() {
    uint32_t lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x1Bu));
    return (lo & (1u << 10)) != 0;
}

// maps the registers and reads what is there. changes nothing.
bool look(Unit& u) {
    if (u.mapped) return true;
    if (u.base & 0x3FFF) { u.why = "register address is not aligned"; return false; }
    uint32_t bdf = RidToBdf(u.rid);
    u.cap_base = u.cap ? KldBroker::CfgRead32Locked((uint8_t)(bdf >> 16), (uint8_t)(bdf >> 8), (uint8_t)(bdf & 7),
                                                    (uint8_t)(u.cap + 4)) : 1;
    if (!MapMmio(u.base, MMIO_BYTES)) { u.why = "registers could not be mapped"; return false; }
    u.mapped = true;
    u.efr = rd64(u.base, REG_EFR);
    u.ctl_seen = rd64(u.base, REG_CONTROL);
    if (u.efr == ~0ull && u.ctl_seen == ~0ull) {
        u.mapped = false;
        u.why = (u.cap_base & 1) ? "registers do not answer" : "the firmware left its registers off";
        return false;
    }
    return true;
}

bool enable_unit(Unit& u) {
    if (u.on) return true;
    if (!look(u)) return false;
    // the host tables of an snp machine follow other rules.
    if (u.efr & EFR_SNP) {
        uint64_t syscfg = 0;
        uint32_t fam, model, lo, hi;
        cpu_family_model(&fam, &model);
        if (fam >= 0x17) {
            __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0010010u));
            syscfg = lo;
        }
        if (syscfg & (1u << 24)) { u.why = "SEV-SNP is on in the firmware"; return false; }
    }
    if (((u.efr >> 10) & 3) == 3) { u.why = "it offers no host page tables"; return false; }
    if (!g_devtab) {
        uint64_t p = PMM::AllocContiguousIdentity(512);
        if (!p) { u.why = "no memory for the device table"; return false; }
        g_devtab = p;
        fill_devtab();
    }
    if (!u.cmd) u.cmd = AllocPage();
    if (!u.evt) u.evt = AllocPage();
    if (!u.sem) u.sem = AllocPage();
    if (!u.cmd || !u.evt || !u.sem) { u.why = "no memory for its rings"; return false; }
    errata(u);

    // one interrupt entry format for every unit: 128 bit only if all have it.
    bool first = true;
    for (int i = 0; i < g_nunits; i++) if (g_units[i].on) first = false;
    if (first) {
        g_ga = true; g_xt = cpu_in_x2apic();
        for (int i = 0; i < g_nunits; i++) {
            if (!look(g_units[i])) continue;
            if (!(g_units[i].efr & EFR_GA)) g_ga = false;
            if (!(g_units[i].efr & EFR_XT)) g_xt = false;
        }
        if (!g_ga) g_xt = false;
    }

    SpinLockGuard l(g_cmd_lock);
    // the firmware may have left it on (pre-boot dma protection): stop it
    // before its tables are swapped.
    uint64_t ctl = rd64(u.base, REG_CONTROL);
    if (ctl & CTL_IOMMU_EN) {
        wr64(u.base, REG_CONTROL, ctl & ~(CTL_CMDBUF_EN | CTL_EVTLOG_EN));
        wait_ms(u.base, REG_STATUS, STS_CMD_RUN | STS_EVT_RUN, false, 10);
        wr64(u.base, REG_CONTROL, 0);
    }
    wr64(u.base, REG_EXCLBASE, 0);                       // no range bypasses the unit
    wr64(u.base, REG_EXCLLIM, 0);
    wr64(u.base, REG_DEVTAB, g_devtab | 0x1FF);          // 512 pages
    wr64(u.base, REG_CMDBUF, u.cmd | (8ull << 56));      // 256 entries
    wr64(u.base, REG_CMDHEAD, 0);
    wr64(u.base, REG_CMDTAIL, 0);
    wr64(u.base, REG_EVTLOG, u.evt | (8ull << 56));
    wr64(u.base, REG_EVTHEAD, 0);
    wr64(u.base, REG_EVTTAIL, 0);
    u.cmd_tail = 0;
    u.evt_head = 0;

    ctl = CTL_COHERENT | CTL_INVTO_1S;
    if (u.flags & 1) ctl |= CTL_HTTUN;
    if (u.flags & 2) ctl |= CTL_PASSPW;
    if (u.flags & 4) ctl |= CTL_RESPASSPW;
    if (u.flags & 8) ctl |= CTL_ISOC;
    if (g_ga) ctl |= CTL_GA_EN;
    if (g_xt) ctl |= CTL_XT_EN;
    wr64(u.base, REG_CONTROL, ctl);
    wr64(u.base, REG_CONTROL, ctl | CTL_CMDBUF_EN | CTL_EVTLOG_EN);
    wr64(u.base, REG_CONTROL, ctl | CTL_CMDBUF_EN | CTL_EVTLOG_EN | CTL_IOMMU_EN);
    if (!wait_ms(u.base, REG_STATUS, STS_CMD_RUN, true, 100)) {
        wr64(u.base, REG_CONTROL, 0);
        u.why = "its command ring did not start";
        return false;
    }
    // forget what the unit cached from the firmware's tables.
    put_all(u);
    if (!cmd_wait_once(u)) {
        wr64(u.base, REG_CONTROL, 0);
        u.why = "it answers no commands";
        return false;
    }
    u.on = true;
    u.why = "";
    return true;
}

bool amd_covered(uint32_t bdf) {
    int i = unit_of(BdfToRid(bdf));
    return i >= 0 && g_units[i].on;
}

bool amd_enable(uint32_t bdf) {
    int i = unit_of(BdfToRid(bdf));
    if (i < 0) {
        Log("[kld-iommu] no amd-vi unit covers "); LogBdf(bdf); Log(", translation stays off\r\n");
        return false;
    }
    Unit& u = g_units[i];
    bool ok = enable_unit(u);
    Log("[kld-iommu] amd-vi unit "); LogDec((uint32_t)i);
    if (!ok) {
        Log(" stays off: "); Log(u.why ? u.why : "?"); Log("\r\n");
        return false;
    }
    Log(" on: other devices pass-through, aw="); LogDec((uint32_t)(12 + 9 * bus_levels()));
    Log(", interrupt remapping "); Log(g_xt ? "128-bit x2apic" : g_ga ? "128-bit" : "32-bit");
    Log("\r\n");
    return true;
}

// events
const char* event_text(uint32_t code) {
    static const char* const t[] = {
        "reserved", "illegal device table entry", "page not mapped for the device", "device table hardware error",
        "page table hardware error", "illegal command", "command hardware error", "iotlb timeout",
        "invalid device request", "invalid ppr request",
    };
    return code < sizeof(t) / sizeof(t[0]) ? t[code] : "other";
}

void drain_unit(Unit& u) {
    uint32_t tail = rd32(u.base, REG_EVTTAIL) & 0xFF0u;
    for (int n = 0; u.evt_head != tail && n < EVT_ENTRIES; n++) {
        volatile uint32_t* e = (volatile uint32_t*)(uintptr_t)(u.evt + u.evt_head);
        // the pointer can be ahead of the entry for a moment.
        for (int k = 0; !(e[1] >> 28) && k < 100000; k++) __asm__ __volatile__("pause");
        uint32_t code = e[1] >> 28, flags = (e[1] >> 16) & 0xFFFu;
        uint64_t addr = ((uint64_t)e[3] << 32) | e[2];
        uint16_t rid = (uint16_t)e[0];
        const char* text = event_text(code);
        if (code == 2 && (flags & 0x008u)) text = "interrupt not allowed for the device";
        else if (code == 2 && (flags & 0x020u)) text = "write not mapped for the device";
        else if (code == 2) text = "read not mapped for the device";
        ReportFault(RidToBdf(rid), code == 2 ? addr & ~0xFFFull : addr, code, text);
        e[0] = e[1] = e[2] = e[3] = 0;
        u.evt_head = (u.evt_head + 16) % (EVT_ENTRIES * 16);
        wr32(u.base, REG_EVTHEAD, u.evt_head);
    }
    if (rd32(u.base, REG_STATUS) & STS_EVT_OVERFLOW) {
        if (!g_event_note) {
            g_event_note = true;
            Log("[kld-iommu] fault record overflow\r\n");
        }
        SpinLockGuard l(g_cmd_lock);
        uint64_t ctl = rd64(u.base, REG_CONTROL);
        wr64(u.base, REG_CONTROL, ctl & ~CTL_EVTLOG_EN);
        wait_ms(u.base, REG_STATUS, STS_EVT_RUN, false, 10);
        wr32(u.base, REG_STATUS, STS_EVT_OVERFLOW);      // write 1 to clear
        wr64(u.base, REG_EVTHEAD, 0);
        wr64(u.base, REG_EVTTAIL, 0);
        u.evt_head = 0;
        wr64(u.base, REG_CONTROL, ctl | CTL_EVTLOG_EN);
    }
}

// qemu 10 blocks a bad dma but never writes an event (its overflow check is
// always true), so the test writes the entry the hardware would.
bool amd_test_event(uint32_t bdf, uint64_t addr) {
    int i = unit_of(BdfToRid(bdf));
    if (i < 0 || !g_units[i].on) return false;
    Unit& u = g_units[i];
    uint32_t tail = rd32(u.base, REG_EVTTAIL) & 0xFF0u;
    volatile uint32_t* e = (volatile uint32_t*)(uintptr_t)(u.evt + tail);
    e[0] = BdfToRid(bdf);
    e[2] = (uint32_t)addr; e[3] = (uint32_t)(addr >> 32);
    e[1] = (2u << 28) | (0x020u << 16);                  // a write to a page that is not there
    wr64(u.base, REG_EVTTAIL, (tail + 16) % (EVT_ENTRIES * 16));
    return true;
}

void amd_drain() {
    for (int i = 0; i < g_nunits; i++) if (g_units[i].on) drain_unit(g_units[i]);
}

// the short report for a machine nobody here has seen. reads only.
void amd_describe(bool live) {
    if (!live) {
        Log("[iommu-report] IVRS ivinfo="); LogHex(g_ivinfo);
        Log(" units="); LogDec((uint32_t)g_nunits);
        Log(" other-segments="); LogDec((uint32_t)g_other_segments);
        Log(" device-ranges="); LogDec((uint32_t)g_nranges);
        Log(" memory-ranges="); LogDec((uint32_t)g_nivmd);
        Log(g_table_full ? " (more than fits, cut)\r\n" : "\r\n");
        for (int i = 0, n = 0; i < g_nranges; i++) {
            const Range& r = g_ranges[i];
            if (!r.has_alias && !r.data) continue;
            if (++n > 12) break;
            Log("[iommu-report]   unit "); LogDec(r.unit); Log(" ids "); LogBdf(RidToBdf(r.lo));
            Log("-"); LogBdf(RidToBdf(r.hi));
            if (r.has_alias) { Log(" alias "); LogBdf(RidToBdf(r.alias)); }
            Log(" data="); LogHex(r.data); Log("\r\n");
        }
        for (int i = 0; i < g_nivmd; i++) {
            Log("[iommu-report]   memory "); LogHex(g_ivmd[i].base); Log("+"); LogHex(g_ivmd[i].len);
            Log(" flags="); LogHex(g_ivmd[i].flags); Log(" ids "); LogBdf(RidToBdf(g_ivmd[i].lo));
            Log("-"); LogBdf(RidToBdf(g_ivmd[i].hi)); Log("\r\n");
        }
        for (int i = 0; i < g_nspecial; i++) {
            Log(g_special[i].kind == 1 ? "[iommu-report]   ioapic " : g_special[i].kind == 2 ? "[iommu-report]   hpet "
                                                                                              : "[iommu-report]   special ");
            LogDec(g_special[i].handle); Log(" as "); LogBdf(RidToBdf(g_special[i].rid));
            Log(" unit "); LogDec(g_special[i].unit); Log("\r\n");
        }
    }
    for (int i = 0; i < g_nunits; i++) {
        Unit& u = g_units[i];
        bool seen = look(u);
        Log("[iommu-report] unit "); LogDec((uint32_t)i); Log(" at "); LogBdf(RidToBdf(u.rid));
        Log(" regs="); LogHex(u.base); Log(" ivhd="); LogHex(u.type); Log(" flags="); LogHex(u.flags); Log(" cap-base="); LogHex(u.cap_base);
        if (!seen) { Log(" CANNOT BE USED: "); Log(u.why); Log("\r\n"); continue; }
        if (!live) {
            Log(" efr="); LogHex(u.efr); Log(" efr-acpi="); LogHex(u.efr_acpi);
            Log(" efr2="); LogHex(rd64(u.base, REG_EFR2));
            Log(" xt="); LogDec((u.efr & EFR_XT) ? 1 : 0); Log(" ga="); LogDec((u.efr & EFR_GA) ? 1 : 0);
            Log(" inv-all="); LogDec((u.efr & EFR_IA) ? 1 : 0); Log(" snp="); LogDec((u.efr & EFR_SNP) ? 1 : 0);
            Log(" levels="); LogDec((uint32_t)(4 + ((u.efr >> 10) & 3)));
            Log(" firmware-control="); LogHex(u.ctl_seen);
            Log((u.ctl_seen & CTL_IOMMU_EN) ? " (firmware left it ON)" : " (off)");
        } else {
            Log(u.on ? " ON" : " off"); if (!u.on) { Log(" ("); Log(u.why ? u.why : "no container device behind it"); Log(")"); }
            Log(" control="); LogHex(rd64(u.base, REG_CONTROL));
        }
        Log(" status="); LogHex(rd32(u.base, REG_STATUS)); Log("\r\n");
    }
    if (live) {
        bool on = false;
        for (int i = 0; i < g_nunits; i++) on |= g_units[i].on;
        Log("[iommu-report] interrupt remapping ");
        Log(!on ? "not started" : g_xt ? "on, 128-bit entries, x2apic ids" : g_ga ? "on, 128-bit entries" : "on, 32-bit entries");
        int n = 0;
        for (int i = 0; i < MAX_IRT; i++) if (g_irt[i].used) n++;
        Log(", device tables="); LogDec((uint32_t)n); Log("\r\n");
    }
}

}  // namespace

const HwOps g_amd_ops = {
    "amd-vi", amd_parse, amd_enable, amd_covered, amd_refuse,
    bus_levels, amd_table_entry, amd_leaf_entry, amd_is_leaf, amd_flush_mem,
    amd_set_device, amd_set_device_live, amd_block_device, amd_device_blocked, amd_flush_domain,
    amd_reserved, amd_requester,
    amd_irq_allow, amd_irq_revoke,
    amd_drain, amd_describe, amd_test_event, nullptr,
};

}  // namespace KldIommu

// end of file.

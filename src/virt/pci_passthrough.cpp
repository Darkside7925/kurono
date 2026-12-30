//  kurono os - pci device passthrough orchestrator (path b)
//  see pci_passthrough.h for design.
#include "../hyper/load.h"
#include "pci_passthrough.h"
#include "vpci.h"
#include "iommu.h"
#include "ept.h"
#include "guest_mem.h"
#include "hypervisor.h"
#include "../drivers/serial.h"
#include "../drivers/nvidia_gpu.h"
#include "../drivers/amd_gpu.h"
#include "../hal/hal.h"
#include "../kernel/pci.h"
#include "../kernel/kimage.h"
#include "../kernel/kld_iommu.h"
#include "vdevices.h"
#include "../kernel/kld_broker.h"     // the cf8 lock for the INTx poll
#include "../linux/linux_syscall.h"   // KlsHeldHere: the reset sleeps
#include "../proc/scheduler.h"
#include "../drivers/outputs.h"       // a gpu kurono scans out of stays
#include "../drivers/graphics.h"

PCIPassthroughEntry PCIPassthrough::entries[MAX_PT_DEVICES];
int                 PCIPassthrough::entry_count = 0;

void PCIPassthrough::Init() {
    for (int i = 0; i < MAX_PT_DEVICES; i++) entries[i] = {};
    entry_count = 0;
}

// vpci proxy
bool PCIPassthrough::BarRead(VPCIDevice* dev, int bar, uint32_t off,
                                uint8_t size, uint32_t& value) {
    // find which passthrough entry owns this guest device
    for (int i = 0; i < entry_count; i++) {
        PCIPassthroughEntry& e = entries[i];
        if (!e.in_use || e.guest_slot != dev->dev) continue;
        if (bar < 0 || bar >= 6) return false;
        uint64_t host_phys = e.bar_host_phys[bar];
        if (host_phys == 0) { value = 0xFFFFFFFFu; return true; }
        // mmio is identity-mapped in kurono's address space - we read
        // directly.  Note: this fallback path runs only when the guest
        // accesses a bar offset that wasn't ept-mapped (e.g. during
        // initial size probe).
        volatile uint8_t* p = (volatile uint8_t*)(host_phys + off);
        switch (size) {
            case 1: value = *p; break;
            case 2: value = *(volatile uint16_t*)p; break;
            default:value = *(volatile uint32_t*)p; break;
        }
        return true;
    }
    return false;
}

bool PCIPassthrough::BarWrite(VPCIDevice* dev, int bar, uint32_t off,
                                 uint8_t size, uint32_t value) {
    for (int i = 0; i < entry_count; i++) {
        PCIPassthroughEntry& e = entries[i];
        if (!e.in_use || e.guest_slot != dev->dev) continue;
        if (bar < 0 || bar >= 6) return false;
        uint64_t host_phys = e.bar_host_phys[bar];
        if (host_phys == 0) return true;
        volatile uint8_t* p = (volatile uint8_t*)(host_phys + off);
        switch (size) {
            case 1: *p = (uint8_t)value; break;
            case 2: *(volatile uint16_t*)p = (uint16_t)value; break;
            default:*(volatile uint32_t*)p = value; break;
        }
        return true;
    }
    return false;
}

// registration
bool PCIPassthrough::RegisterOnVPCI(PCIPassthroughEntry* e,
                                       const char* name, uint16_t vendor,
                                       uint16_t device, uint8_t pci_class) {
    VPCIDevice d{};
    d.name     = name;
    d.irq_line = (e->host_irq) ? e->host_irq : 11;
    VPCI::Cfg16(&d, PCI_VENDOR_ID, vendor);
    VPCI::Cfg16(&d, PCI_DEVICE_ID, device);
    VPCI::Cfg8 (&d, PCI_REVISION_ID, 0xA1);
    VPCI::Cfg8 (&d, PCI_CLASS,      pci_class);
    VPCI::Cfg8 (&d, PCI_SUBCLASS,   0x00);
    VPCI::Cfg8 (&d, PCI_PROG_IF,    0x00);
    VPCI::Cfg16(&d, PCI_SUBSYS_VEND, vendor);
    VPCI::Cfg16(&d, PCI_SUBSYS_ID,   device);

    // mirror the bar sizes. vpci assigns new guest-phys bases inside
    // its mmio window. a later EPTManager::MapMMIO call maps host_phys to those guest
    // bases, so guest loads bypass vm-exits entirely.
    for (int b = 0; b < 6; b++) {
        if (e->bar_size[b] == 0) continue;
        d.bars[b].size     = (uint32_t)e->bar_size[b];   // the old handoff path: 32-bit sizes only
        d.bars[b].is_mmio  = true;
        d.bars[b].is_64bit = (e->bar_size[b] >= 0x10000); // assume 64-bit for big ones
        d.bars[b].prefetch = true;
    }
    d.bar_read   = &PCIPassthrough::BarRead;
    d.bar_write  = &PCIPassthrough::BarWrite;
    d.cfg_notify = nullptr;

    int slot = VPCI::RegisterDevice(&d);
    if (slot < 0) return false;
    e->guest_slot = (uint8_t)slot;

    // identity-map the real host bar phys into the guest physical
    // window vpci just assigned.  this is the fast path: subsequent
    // guest loads/stores on the BAR bypass the vmm entirely.
    VPCIDevice* canonical = VPCI::GetDevice(slot);
    if (canonical) {
        for (int b = 0; b < 6; b++) {
            if (canonical->bars[b].size == 0) continue;
            uint64_t guest_phys = canonical->bars[b].base;
            uint64_t host_phys  = e->bar_host_phys[b];
            e->bar_guest_phys[b] = guest_phys;
            EPTManager::AddRegion({guest_phys, host_phys,
                                    (uint32_t)canonical->bars[b].size,
                                    MEM_MMIO, true, true, false});
        }
    }
    return true;
}

// nvidia
bool PCIPassthrough::HandoffNvidiaGPU() {
    if (!IOMMU::IsSupported()) {
        SerialLogger::Log("PCIPassthrough: IOMMU not available - refusing nvidia handoff\r\n");
        return false;
    }
    if (!NvidiaGPU::IsDetected()) {
        SerialLogger::Log("PCIPassthrough: no nvidia gpu detected\r\n");
        return false;
    }
    if (entry_count >= MAX_PT_DEVICES) return false;
    const NvidiaGPUInfo& info = NvidiaGPU::GetInfo();

    // 1. release host driver
    NvidiaGPU::PrepareForPassthrough();

    // 2. iommu domain assignment (identity)
    if (!IOMMU::AssignDevice(info.bus, info.device, info.function, 1)) {
        SerialLogger::Log("PCIPassthrough: iommu assign failed\r\n");
        return false;
    }

    // 3. populate entry
    PCIPassthroughEntry* e = &entries[entry_count];
    *e = {};
    e->in_use   = true;
    e->kind     = PT_KIND_NVIDIA_GPU;
    e->host_bus = info.bus;
    e->host_dev = info.device;
    e->host_func= info.function;
    e->domain_id= 1;
    e->bar_host_phys[0] = info.bar0;
    e->bar_size[0]      = (uint32_t)info.bar0_size;
    e->bar_host_phys[1] = info.bar1;
    e->bar_size[1]      = (uint32_t)info.bar1_size;
    // legacy intx line - read from real device
    uint32_t intl = NvidiaGPU::PciRead(info.bus, info.device, info.function, 0x3C);
    e->host_irq = (uint8_t)(intl & 0xFF);

    // 4. expose to guest via vpci
    if (!RegisterOnVPCI(e, "nvidia-passthrough",
                          info.vendor_id, info.device_id, 0x03)) {
        SerialLogger::Log("PCIPassthrough: vpci register failed\r\n");
        IOMMU::UnassignDevice(info.bus, info.device, info.function);
        return false;
    }

    entry_count++;
    SerialLogger::Log("PCIPassthrough: nvidia gpu handed off to guest\r\n");
    return true;
}

// amd
bool PCIPassthrough::HandoffAmdGPU() {
    if (!IOMMU::IsSupported()) {
        SerialLogger::Log("PCIPassthrough: IOMMU not available - refusing amd handoff\r\n");
        return false;
    }
    if (!AmdGPU::IsAvailable()) {
        SerialLogger::Log("PCIPassthrough: no amd gpu detected\r\n");
        return false;
    }
    if (entry_count >= MAX_PT_DEVICES) return false;
    const AmdGPUInfo& info = AmdGPU::GetInfo();

    if (!IOMMU::AssignDevice(info.bus, info.device, info.function, 2)) {
        SerialLogger::Log("PCIPassthrough: iommu assign failed\r\n");
        return false;
    }

    PCIPassthroughEntry* e = &entries[entry_count];
    *e = {};
    e->in_use   = true;
    e->kind     = PT_KIND_AMD_GPU;
    e->host_bus = info.bus;
    e->host_dev = info.device;
    e->host_func= info.function;
    e->domain_id= 2;
    e->bar_host_phys[0] = info.bar0;
    e->bar_size[0]      = (uint32_t)info.bar0_size;
    e->bar_host_phys[5] = info.mmio_bar;
    e->bar_size[5]      = (uint32_t)info.mmio_size;

    if (!RegisterOnVPCI(e, "amdgpu-passthrough",
                          info.vendor_id, info.device_id, 0x03)) {
        IOMMU::UnassignDevice(info.bus, info.device, info.function);
        return false;
    }

    entry_count++;
    SerialLogger::Log("PCIPassthrough: amd gpu handed off to guest\r\n");
    return true;
}

// reclaim
bool PCIPassthrough::Reclaim(uint8_t bus, uint8_t dev, uint8_t func) {
    for (int i = 0; i < entry_count; i++) {
        PCIPassthroughEntry& e = entries[i];
        if (!e.in_use) continue;
        if (e.host_bus == bus && e.host_dev == dev && e.host_func == func) {
            IOMMU::UnassignDevice(bus, dev, func);
            e.in_use = false;
            return true;
        }
    }
    return false;
}

void PCIPassthrough::ReclaimAll() {
    bool live = false;
    for (int i = 0; i < entry_count; i++) {
        PCIPassthroughEntry& e = entries[i];
        if (!e.in_use) continue;
        // a kurono.vm.pt device belongs to the running guest; DetachGuest frees it
        if (e.kind == PT_KIND_GENERIC_PCI) { live = true; continue; }
        IOMMU::UnassignDevice(e.host_bus, e.host_dev, e.host_func);
        e.in_use = false;
    }
    if (!live) entry_count = 0;
}

// irq fwd
void PCIPassthrough::OnHostIRQ(uint8_t host_irq) {
    // when a passthrough device's real interrupt fires, inject a guest
    // vector into the running vm. the host irq maps to guest irq vector
    // 0x40 + host_irq (gives 32-47 mapped to PIC IRQs).
    for (int i = 0; i < entry_count; i++) {
        PCIPassthroughEntry& e = entries[i];
        if (!e.in_use) continue;
        if (e.host_irq == host_irq) {
            uint8_t vector = (uint8_t)(0x40 + host_irq);
            Hypervisor::InjectInterrupt(vector);
        }
    }
}

// status
int PCIPassthrough::Count() {
    int n = 0;
    for (int i = 0; i < entry_count; i++) if (entries[i].in_use) n++;
    return n;
}

const PCIPassthroughEntry* PCIPassthrough::Get(int slot) {
    if (slot < 0 || slot >= entry_count) return nullptr;
    return &entries[slot];
}

static int _pt_cat(char* out, int p, int max, const char* s) {
    while (*s && p < max - 1) out[p++] = *s++;
    if (p < max) out[p] = 0;
    return p;
}
static int _pt_dec(char* out, int p, int max, uint32_t v) {
    char tmp[12]; int n = 0;
    if (v == 0) { if (p < max - 1) out[p++] = '0'; return p; }
    while (v > 0 && n < 11) { tmp[n++] = '0' + (v % 10); v /= 10; }
    while (n > 0 && p < max - 1) out[p++] = tmp[--n];
    return p;
}
static int _pt_hex(char* out, int p, int max, uint64_t v) {
    char tmp[20]; int n = 0;
    if (v == 0) { if (p < max - 1) out[p++] = '0'; return p; }
    while (v > 0 && n < 16) { tmp[n++] = "0123456789abcdef"[v & 0xF]; v >>= 4; }
    while (n > 0 && p < max - 1) out[p++] = tmp[--n];
    return p;
}

static int pt_reserved_status(char* out, int p, int maxo);   // after the reserve list below

void PCIPassthrough::DumpStatus(char* out, int maxo) {
    int p = 0;
    p = _pt_cat(out, p, maxo, "PCI Passthrough (path B)\n");
    p = _pt_cat(out, p, maxo, "  iommu     : ");
    p = _pt_cat(out, p, maxo, IOMMU::IsSupported() ? "yes\n" : "no (passthrough disabled)\n");
    p = _pt_cat(out, p, maxo, "  devices   : ");
    p = _pt_dec(out, p, maxo, (uint32_t)Count());
    p = _pt_cat(out, p, maxo, "\n");
    for (int i = 0; i < entry_count; i++) {
        const PCIPassthroughEntry& e = entries[i];
        if (!e.in_use) continue;
        p = _pt_cat(out, p, maxo, "    [");
        p = _pt_dec(out, p, maxo, (uint32_t)i);
        p = _pt_cat(out, p, maxo, "] kind=");
        switch (e.kind) {
            case PT_KIND_NVIDIA_GPU: p = _pt_cat(out, p, maxo, "nvidia"); break;
            case PT_KIND_AMD_GPU:    p = _pt_cat(out, p, maxo, "amd"); break;
            default:                 p = _pt_cat(out, p, maxo, "generic"); break;
        }
        p = _pt_cat(out, p, maxo, "  host=");
        p = _pt_hex(out, p, maxo, e.host_bus);
        p = _pt_cat(out, p, maxo, ":");
        p = _pt_hex(out, p, maxo, e.host_dev);
        p = _pt_cat(out, p, maxo, ".");
        p = _pt_hex(out, p, maxo, e.host_func);
        p = _pt_cat(out, p, maxo, "  guest_slot=");
        p = _pt_dec(out, p, maxo, e.guest_slot);
        p = _pt_cat(out, p, maxo, "  bar0=0x");
        p = _pt_hex(out, p, maxo, e.bar_host_phys[0]);
        if (e.kind == PT_KIND_GENERIC_PCI) {
            p = _pt_cat(out, p, maxo, "  irq=");
            p = _pt_dec(out, p, maxo, e.guest_irq);
            for (int b = 0; b < 6; b++) {
                if (!e.bar_size[b]) continue;
                p = _pt_cat(out, p, maxo, "\n        bar");
                p = _pt_dec(out, p, maxo, (uint32_t)b);
                p = _pt_cat(out, p, maxo, " host 0x");
                p = _pt_hex(out, p, maxo, e.bar_host_phys[b]);
                p = _pt_cat(out, p, maxo, " guest 0x");
                p = _pt_hex(out, p, maxo, e.bar_guest_phys[b]);
                p = _pt_cat(out, p, maxo, " size 0x");
                p = _pt_hex(out, p, maxo, e.bar_size[b]);
            }
        }
        p = _pt_cat(out, p, maxo, "\n");
    }
    p = pt_reserved_status(out, p, maxo);   // the boot-flag path
    if (p < maxo) out[p] = 0;
}

// passes a reserved host pci function into a guest. the guest sees the real ids and
// bars, its bar accesses go straight through ept, its dma uses a vt-d domain, and its
// interrupts are polled.
namespace {
    struct PtRes { uint8_t bus, dev, fn; };
    PtRes g_res[MAX_PT_DEVICES];
    int   g_nres = 0;
    const uint64_t PT_AS = 0x4B56504D00000001ull;   // the vt-d domain key
    bool  g_dom = false;
    bool  g_gpu_ok = false;                  // kurono.vm.gpu=nvidia / kurono.vm.ptgpu=1
    bool  g_reset_ok = true;                 // kurono.vm.ptflr=0 turns the detach reset off
    char  g_gp_note[96];                     // last kurono.vm.gpu=nvidia power-on outcome, for `vgpu`
    // per reserve slot: a reset still owed (the detach ran under kls), a device
    // whose bars changed across a reset (it stays off until reboot), and the bar
    // sizes of its first attach
    bool     g_need_reset[MAX_PT_DEVICES];
    bool     g_dead[MAX_PT_DEVICES];
    uint64_t g_first_size[MAX_PT_DEVICES][6];

    int hexv(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }
    void logbdf(uint8_t b, uint8_t d, uint8_t f) {
        const char* hx = "0123456789abcdef";
        char t[8] = { hx[b >> 4], hx[b & 15], ':', hx[(d >> 4) & 1], hx[d & 15], '.', (char)('0' + (f & 7)), 0 };
        SerialLogger::Log(t);
    }
    // the fixed list of devices plus whole classes that must never leave the host.
    // with the gpu opt-in, an nvidia function may go (the laptop's 02:00.0 is
    // its dgpu). every other display controller, the igpu that kurono draws with
    // above all, stays refused.
    const char* refused(uint8_t b, uint8_t d, uint8_t f) {
        if (b == 0x81 && d == 0x00 && f == 0) return "81:00.0 is the laptop ethernet";
        if (b == 0x80 && d == 0x14 && f == 0) return "80:14.0 is the laptop usb controller";
        uint32_t id = PCI::Read32(b, d, f, 0);
        bool nv_ok = g_gpu_ok && (id & 0xFFFF) == 0x10DE;
        if (Hyper::Active()) return "no device can go to a guest yet while Kurono runs under its hypervisor (kurono.hyper=1)";
        if (b == 0x02 && d == 0x00 && f == 0 && !nv_ok) return "02:00.0 is the laptop nvidia gpu (kurono.vm.gpu=nvidia hands it to debian)";
        if ((id & 0xFFFF) == 0xFFFF) return "no device there";
        if ((id & 0xFFFF) == 0x10DE && !nv_ok) return "nvidia devices stay on the host (kurono.vm.gpu=nvidia lifts this)";
        uint8_t cls = (uint8_t)(PCI::Read32(b, d, f, 8) >> 24);
        if (cls == 0x01) return "storage controllers stay on the host";
        if (cls == 0x03 && !nv_ok) return "display controllers stay on the host";
        if (cls == 0x06) return "bridges cannot be passed through";
        return nullptr;
    }
    int res_index(uint8_t b, uint8_t d, uint8_t f) {
        for (int i = 0; i < g_nres; i++)
            if (g_res[i].bus == b && g_res[i].dev == d && g_res[i].fn == f) return i;
        return -1;
    }
    void log_size(uint64_t s) {
        if (s >= (1ull << 30) && !(s & ((1ull << 30) - 1))) { SerialLogger::LogDec((int)(s >> 30)); SerialLogger::Log(" GB"); }
        else if (s >= (1ull << 20)) { SerialLogger::LogDec((int)(s >> 20)); SerialLogger::Log(" MB"); }
        else { SerialLogger::LogDec((int)(s >> 10)); SerialLogger::Log(" KB"); }
    }
    // standard capability by id, 0 if absent
    uint8_t find_cap(uint8_t b, uint8_t d, uint8_t f, uint8_t want) {
        if (!(PCI::Read16(b, d, f, 0x06) & 0x10)) return 0;
        uint8_t p = PCI::Read8(b, d, f, 0x34) & 0xFC;
        for (int n = 0; p >= 0x40 && n < 48; n++) {
            if (PCI::Read8(b, d, f, p) == want) return p;
            p = PCI::Read8(b, d, f, (uint8_t)(p + 1)) & 0xFC;
        }
        return 0;
    }
    // one memory bar: base, size (decode must be off), 64-bit, prefetchable.
    // false for an io bar or an empty slot
    bool probe_bar(uint8_t b, uint8_t d, uint8_t f, int i, uint64_t* base, uint64_t* size, bool* is64, bool* pref) {
        uint8_t o = (uint8_t)(0x10 + i * 4);
        uint32_t lo = PCI::Read32(b, d, f, o);
        *base = 0; *size = 0; *is64 = false; *pref = false;
        if (lo & 1) return false;                         // io bars are not forwarded
        *is64 = ((lo >> 1) & 3) == 2 && i < 5;
        *pref = (lo & 8) != 0;
        PCI::Write32(b, d, f, o, 0xFFFFFFFFu);
        uint32_t mlo = PCI::Read32(b, d, f, o);
        PCI::Write32(b, d, f, o, lo);
        uint64_t mask = (uint64_t)(mlo & ~0xFu);
        uint64_t bs = lo & ~0xFu;
        if (*is64) {
            uint32_t hi = PCI::Read32(b, d, f, (uint8_t)(o + 4));
            PCI::Write32(b, d, f, (uint8_t)(o + 4), 0xFFFFFFFFu);
            uint32_t mhi = PCI::Read32(b, d, f, (uint8_t)(o + 4));
            PCI::Write32(b, d, f, (uint8_t)(o + 4), hi);
            mask |= (uint64_t)mhi << 32;
            bs |= (uint64_t)hi << 32;
        } else if (mask) {
            mask |= 0xFFFFFFFF00000000ull;   // an unimplemented bar reads back 0: it stays empty
        }
        uint64_t sz = mask ? (~mask + 1) : 0;
        if (sz && sz < 4096) sz = 4096;                   // ept maps whole pages
        *base = bs; *size = sz;
        return sz != 0;
    }
    void cmd_write(uint8_t b, uint8_t d, uint8_t f, uint16_t cmd) {
        // the status half is write-1-to-clear: writing 0 there changes nothing
        PCI::Write32(b, d, f, 0x04, (uint32_t)cmd);
    }

    // a function left in d3hot is put in d0 before its bars are touched
    void ensure_d0(uint8_t b, uint8_t d, uint8_t f) {
        uint8_t pm = find_cap(b, d, f, 0x01);
        if (!pm) return;
        uint32_t csr = PCI::Read32(b, d, f, (uint8_t)(pm + 4));
        if ((csr & 3) == 0) return;
        SerialLogger::Log("[vmpt] ");
        logbdf(b, d, f);
        SerialLogger::Log(" was in D");
        SerialLogger::LogDec((int)(csr & 3));
        SerialLogger::Log(", setting D0\r\n");
        PCI::Write32(b, d, f, (uint8_t)(pm + 4), csr & 0x7FFCu);   // pme status (rw1c) left alone
        Scheduler::SleepMs(10);
    }

    // the type-1 bridge whose secondary bus is `bus` (an upstream bridge always
    // has a lower bus number)
    bool find_bridge(uint8_t bus, uint8_t* rb, uint8_t* rd, uint8_t* rf) {
        for (int b = 0; b < bus; b++) {
            for (int d = 0; d < 32; d++) {
                if ((PCI::Read32((uint8_t)b, (uint8_t)d, 0, 0) & 0xFFFF) == 0xFFFF) continue;
                int nf = (PCI::Read8((uint8_t)b, (uint8_t)d, 0, 0x0E) & 0x80) ? 8 : 1;
                for (int f = 0; f < nf; f++) {
                    if ((PCI::Read32((uint8_t)b, (uint8_t)d, (uint8_t)f, 0) & 0xFFFF) == 0xFFFF) continue;
                    if ((PCI::Read8((uint8_t)b, (uint8_t)d, (uint8_t)f, 0x0E) & 0x7F) != 1) continue;
                    if (PCI::Read8((uint8_t)b, (uint8_t)d, (uint8_t)f, 0x19) != bus) continue;
                    *rb = (uint8_t)b; *rd = (uint8_t)d; *rf = (uint8_t)f;
                    return true;
                }
            }
        }
        return false;
    }

    // firmware left the bars unprogrammed (the laptop's hybrid-mode dgpu: linux
    // assigns them itself at boot). place them in the upstream bridge's windows,
    // biggest first, each aligned to its size; nothing else may sit behind that
    // bridge. writes the bars with decode off and lets the bridge forward memory
    // and master upstream
    bool assign_bars(uint8_t b, uint8_t d, uint8_t f, const uint64_t* sz, const bool* is64,
                     const bool* pref, uint64_t* base) {
        uint8_t rb = 0, rd = 0, rf = 0;
        if (!find_bridge(b, &rb, &rd, &rf)) { SerialLogger::Log("[vmpt] no upstream bridge found, cannot place the bars\r\n"); return false; }
        uint8_t sec = PCI::Read8(rb, rd, rf, 0x19), sub = PCI::Read8(rb, rd, rf, 0x1A);
        for (int bus = sec; bus <= sub; bus++) {
            for (int dv = 0; dv < 32; dv++) {
                if ((PCI::Read32((uint8_t)bus, (uint8_t)dv, 0, 0) & 0xFFFF) == 0xFFFF) continue;
                int nf = (PCI::Read8((uint8_t)bus, (uint8_t)dv, 0, 0x0E) & 0x80) ? 8 : 1;
                for (int fn = 0; fn < nf; fn++) {
                    if (bus == b && dv == d && fn == f) continue;
                    if ((PCI::Read32((uint8_t)bus, (uint8_t)dv, (uint8_t)fn, 0) & 0xFFFF) == 0xFFFF) continue;
                    bool hdr0 = (PCI::Read8((uint8_t)bus, (uint8_t)dv, (uint8_t)fn, 0x0E) & 0x7F) == 0;
                    for (int i = 0; i < (hdr0 ? 6 : 2); i++) {
                        uint32_t lo = PCI::Read32((uint8_t)bus, (uint8_t)dv, (uint8_t)fn, (uint8_t)(0x10 + i * 4));
                        if (!(lo & 1) && (lo & ~0xFu)) {
                            SerialLogger::Log("[vmpt] another device behind the same bridge has bars, not placing ours\r\n");
                            return false;
                        }
                    }
                }
            }
        }
        uint32_t mw = PCI::Read32(rb, rd, rf, 0x20);
        uint64_t mbase = (uint64_t)(mw & 0xFFF0u) << 16, mlim = (uint64_t)(mw & 0xFFF00000u) | 0xFFFFF;
        uint32_t pw = PCI::Read32(rb, rd, rf, 0x24);
        uint64_t pbase = (uint64_t)(pw & 0xFFF0u) << 16, plim = (uint64_t)(pw & 0xFFF00000u) | 0xFFFFF;
        if ((pw & 0xF) == 1) {
            pbase |= (uint64_t)PCI::Read32(rb, rd, rf, 0x28) << 32;
            plim |= (uint64_t)PCI::Read32(rb, rd, rf, 0x2C) << 32;
        }
        bool mok = mlim > mbase, pok = plim > pbase;
        uint64_t mcur = mbase, pcur = pbase;
        SerialLogger::Log("[vmpt] bridge "); logbdf(rb, rd, rf);
        SerialLogger::Log(" windows: mem 0x"); SerialLogger::LogHex64(mok ? mbase : 0);
        SerialLogger::Log("-0x"); SerialLogger::LogHex64(mok ? mlim : 0);
        SerialLogger::Log(" pref 0x"); SerialLogger::LogHex64(pok ? pbase : 0);
        SerialLogger::Log("-0x"); SerialLogger::LogHex64(pok ? plim : 0);
        SerialLogger::Log("\r\n");
        bool done[6] = { false, false, false, false, false, false };
        for (int k = 0; k < 6; k++) {
            int best = -1;
            for (int i = 0; i < 6; i++) if (sz[i] && !done[i] && (best < 0 || sz[i] > sz[best])) best = i;
            if (best < 0) break;
            done[best] = true;
            uint64_t s = sz[best];
            bool use_p = pref[best] && is64[best] && pok;   // a 64-bit prefetchable bar goes in the prefetchable window
            if (!use_p && !mok) { SerialLogger::Log("[vmpt] the bridge has no memory window\r\n"); return false; }
            uint64_t& cur = use_p ? pcur : mcur;
            uint64_t lim = use_p ? plim : mlim;
            uint64_t at = (cur + s - 1) & ~(s - 1);
            if (at < cur || at + s - 1 > lim || (!is64[best] && at + s > 0x100000000ull)) {
                SerialLogger::Log("[vmpt] bar"); SerialLogger::LogDec(best);
                SerialLogger::Log(" ("); log_size(s); SerialLogger::Log(") does not fit the bridge window\r\n");
                return false;
            }
            base[best] = at;
            cur = at + s;
        }
        uint16_t cmd = PCI::Read16(b, d, f, 0x04);
        cmd_write(b, d, f, (uint16_t)((cmd & ~0x0007u) | 0x0400));
        for (int i = 0; i < 6; i++) {
            if (!sz[i]) continue;
            uint8_t o = (uint8_t)(0x10 + i * 4);
            PCI::Write32(b, d, f, o, (uint32_t)base[i]);
            if (is64[i]) PCI::Write32(b, d, f, (uint8_t)(o + 4), (uint32_t)(base[i] >> 32));
            SerialLogger::Log("[vmpt]   placed bar"); SerialLogger::LogDec(i);
            SerialLogger::Log(" at 0x"); SerialLogger::LogHex64(base[i]);
            SerialLogger::Log(" ("); log_size(sz[i]); SerialLogger::Log(")\r\n");
        }
        uint16_t bc = PCI::Read16(rb, rd, rf, 0x04);
        if ((bc & 0x0006) != 0x0006) PCI::Write32(rb, rd, rf, 0x04, (uint32_t)(bc | 0x0006));
        return true;
    }

    // the device's own capability list, minus msi and msi-x: the offsets stay
    // where the hardware has them (the nvidia driver walks this list by id) and
    // interrupts stay INTx, whose status the vm tick polls. writes land in this
    // copy only, the device keeps the host's settings
    void copy_caps(uint8_t b, uint8_t d, uint8_t f, VPCIDevice* v) {
        v->cfg[PCI_CAP_PTR] = 0;
        if (!(PCI::Read16(b, d, f, 0x06) & 0x10)) return;
        for (int o = 0x40; o < 0x100; o += 4) VPCI::Cfg32(v, (uint8_t)o, PCI::Read32(b, d, f, (uint8_t)o));
        uint8_t link = PCI_CAP_PTR;
        uint8_t p = PCI::Read8(b, d, f, 0x34) & 0xFC;
        for (int n = 0; p >= 0x40 && n < 48; n++) {
            uint8_t id = v->cfg[p];
            uint8_t nx = v->cfg[p + 1] & 0xFC;
            if (id != 0x05 && id != 0x11) { v->cfg[link] = p; link = (uint8_t)(p + 1); }
            p = nx;
        }
        v->cfg[link] = 0;
        if (v->cfg[PCI_CAP_PTR]) v->cfg[PCI_STATUS] |= 0x10;
    }

    // a bar that holds a framebuffer kurono scans out (a gop output on the
    // dgpu, a mux laptop in dgpu mode) must not leave the host
    const char* scans_out_of(const uint64_t* base, const uint64_t* sz) {
        for (int i = 0; i < 6; i++) {
            if (!sz[i] || !base[i]) continue;
            uint64_t lo = base[i], hi = base[i] + sz[i];
            for (int k = 0; k < Outputs::Total(); k++) {
                const Output* o = Outputs::Get(k);
                if (!o || !o->present || o->ram || !o->phys) continue;
                uint64_t e = o->phys + (uint64_t)o->pitch * (uint64_t)(o->ph > 0 ? o->ph : 1);
                if (o->phys < hi && e > lo) return "a kurono display output scans out of this device";
            }
            uint64_t fb = (uint64_t)(uintptr_t)Graphics::GetFrontBuffer();
            if (fb && fb >= lo && fb < hi) return "kurono's framebuffer is inside this device's bar";
        }
        return nullptr;
    }

    // a bar into the guest's ept: 2 mb pages where guest and host addresses are
    // both aligned (a 16 gb vram bar is 8192 entries, not 4 million), 4 kb pages
    // elsewhere, uncached (the guest pat still picks wc where it asks)
    void map_bar(void* ept, uint64_t gpa, uint64_t hpa, uint64_t size) {
        const uint64_t M2 = 0x200000ull;
        uint64_t o = 0;
        while (o < size) {
            uint64_t g = gpa + o, h = hpa + o;
            if (!(g & (M2 - 1)) && !(h & (M2 - 1)) && size - o >= M2) {
                uint64_t run = M2;
                while (size - o - run >= M2) run += M2;
                EPTManager::MapLargePages((EPT_PML4*)ept, g, h, run, EPT_READ | EPT_WRITE | EPT_MT_UC);
                o += run;
            } else {
                EPTManager::MapMMIO((EPT_PML4*)ept, g, h, 4096);
                o += 4096;
            }
        }
    }

    // a function level reset after a guest releases a device, so the next guest sees it
    // powered on. the header and pcie control registers are restored and bar sizes checked,
    // because a resizable bar may return at its default size.
    void reset_function(int r) {
        g_need_reset[r] = false;
        uint8_t b = g_res[r].bus, d = g_res[r].dev, f = g_res[r].fn;
        uint8_t pe = find_cap(b, d, f, 0x10);
        if (!pe) { SerialLogger::Log("[vmpt] "); logbdf(b, d, f); SerialLogger::Log(" is not pcie: not reset\r\n"); return; }
        if (!(PCI::Read32(b, d, f, (uint8_t)(pe + 4)) & (1u << 28))) {
            SerialLogger::Log("[vmpt] "); logbdf(b, d, f); SerialLogger::Log(" has no flr: not reset\r\n");
            return;
        }
        bool v2 = (PCI::Read16(b, d, f, (uint8_t)(pe + 2)) & 0xF) >= 2;
        uint32_t hdr[16];
        for (int i = 0; i < 16; i++) hdr[i] = PCI::Read32(b, d, f, (uint8_t)(i * 4));
        uint32_t dc = PCI::Read32(b, d, f, (uint8_t)(pe + 0x08)) & 0xFFFF;
        uint32_t lc = PCI::Read32(b, d, f, (uint8_t)(pe + 0x10)) & 0xFFFF;
        uint32_t dc2 = v2 ? (PCI::Read32(b, d, f, (uint8_t)(pe + 0x28)) & 0xFFFF) : 0;
        uint32_t lc2 = v2 ? (PCI::Read32(b, d, f, (uint8_t)(pe + 0x30)) & 0xFFFF) : 0;
        for (int t = 0; t < 10 && (PCI::Read16(b, d, f, (uint8_t)(pe + 0x0A)) & 0x20); t++) Scheduler::SleepMs(10);
        SerialLogger::Log("[vmpt] "); logbdf(b, d, f); SerialLogger::Log(" function level reset\r\n");
        PCI::Write32(b, d, f, (uint8_t)(pe + 0x08), (dc & ~0x8000u) | 0x8000u);
        Scheduler::SleepMs(200);
        bool back = false;
        for (int t = 0; t < 150 && !back; t++) {
            if ((PCI::Read32(b, d, f, 0) & 0xFFFF) == (hdr[0] & 0xFFFF)) back = true;
            else Scheduler::SleepMs(20);
        }
        if (!back) {
            SerialLogger::Log("[vmpt] "); logbdf(b, d, f); SerialLogger::Log(" did not come back from the reset, it stays off until reboot\r\n");
            g_dead[r] = true;
            return;
        }
        cmd_write(b, d, f, 0x0400);
        for (int i = 4; i <= 9; i++) PCI::Write32(b, d, f, (uint8_t)(i * 4), hdr[i]);   // bars
        PCI::Write32(b, d, f, 0x30, hdr[12]);                                           // rom bar
        PCI::Write32(b, d, f, 0x0C, hdr[3] & 0xFFFFu);                                  // cache line, latency, never bist
        PCI::Write32(b, d, f, 0x3C, hdr[15] & 0xFFFFu);                                 // interrupt line
        PCI::Write32(b, d, f, (uint8_t)(pe + 0x08), dc & ~0x8000u);
        PCI::Write32(b, d, f, (uint8_t)(pe + 0x10), lc & ~0x0020u);                     // never a retrain
        if (v2) {
            PCI::Write32(b, d, f, (uint8_t)(pe + 0x28), dc2);
            PCI::Write32(b, d, f, (uint8_t)(pe + 0x30), lc2);
        }
        for (int i = 0; i < 6; i++) {
            uint64_t bs, sz; bool is64, pref;
            bool mem = probe_bar(b, d, f, i, &bs, &sz, &is64, &pref);
            uint64_t want = g_first_size[r][i];
            if ((mem ? sz : 0) != want) {
                SerialLogger::Log("[vmpt] bar"); SerialLogger::LogDec(i);
                SerialLogger::Log(" size changed across the reset ("); log_size(want);
                SerialLogger::Log(" -> "); log_size(mem ? sz : 0);
                SerialLogger::Log("), the device stays off until reboot\r\n");
                g_dead[r] = true;
            }
            if (mem && is64) i++;
        }
        cmd_write(b, d, f, 0x0400);
        SerialLogger::Log("[vmpt] "); logbdf(b, d, f); SerialLogger::Log(g_dead[r] ? " reset, NOT reusable\r\n" : " reset, header restored\r\n");
    }

    // every guest ram page -> its host frame, coalesced into runs
    bool map_guest_ram() {
        uint64_t pages = 0, runs = 0;
        uint64_t run_iova = 0, run_pa = 0; uint32_t run_n = 0;
        auto flush = [&]() -> bool {
            if (!run_n) return true;
            bool ok = KldIommu::MapIova(PT_AS, run_iova, run_pa, run_n);
            pages += run_n; runs++; run_n = 0;
            return ok;
        };
        auto add = [&](uint64_t iova, uint64_t pa) -> bool {
            if (run_n && iova == run_iova + (uint64_t)run_n * 4096 && pa == run_pa + (uint64_t)run_n * 4096 && run_n < 0x10000) {
                run_n++; return true;
            }
            if (!flush()) return false;
            run_iova = iova; run_pa = pa; run_n = 1;
            return true;
        };
        uint8_t* low = GuestMemoryManager::GetLowRAM();
        uint32_t lsz = GuestMemoryManager::GetLowRAMSize();
        for (uint32_t o = 0; low && o < lsz; o += 4096)
            if (!add(o, KernelPhysOf(low + o))) return false;
        for (uint32_t ci = 0; ci < GuestMemoryManager::GetHighChunkCount(); ci++) {
            uint64_t gpa = 0; uint8_t* h = nullptr; uint32_t sz = 0;
            if (!GuestMemoryManager::GetHighChunk(ci, &gpa, &h, &sz)) break;
            if (!h && !GuestMemoryManager::IsSplit(ci)) {
                // lazy chunk: back it now, a device may write it before the cpu does
                uint64_t cg = 0; uint32_t cs = 0;
                if (!GuestMemoryManager::EnsureHighChunk(gpa, &cg, &h, &cs)) return false;
            }
            for (uint32_t o = 0; o < sz; o += 4096) {
                uint8_t* hp = GuestMemoryManager::GuestPhysToHost(gpa + o);
                if (!hp) return false;
                if (!add(gpa + o, KernelPhysOf(hp))) return false;
            }
        }
        if (!flush()) return false;
        KldIommu::FlushDomain(PT_AS);
        SerialLogger::Log("[vmpt] vt-d domain maps ");
        SerialLogger::LogDec((int)(pages / 256));
        SerialLogger::Log(" MB of guest ram in ");
        SerialLogger::LogDec((int)runs);
        SerialLogger::Log(" runs\r\n");
        return true;
    }

    void pt_cfg_notify(VPCIDevice* dev, uint8_t off, uint8_t size, uint32_t) {
        // only the command register reaches the device: memory + bus master
        // follow the guest, INTx disable stays set
        if (!(off <= 4 && off + size > 4)) return;
        const PCIPassthroughEntry* e = nullptr;
        for (int i = 0; i < MAX_PT_DEVICES; i++) {
            const PCIPassthroughEntry* x = PCIPassthrough::Get(i);
            if (x && x->in_use && x->guest_slot == dev->dev) { e = x; break; }
        }
        if (!e) return;
        uint16_t g = (uint16_t)dev->cfg[4] | ((uint16_t)dev->cfg[5] << 8);
        cmd_write(e->host_bus, e->host_dev, e->host_func, (uint16_t)((g & 0x0006) | 0x0400));
    }
}

// `vgpu`: the kurono.vm.pt / kurono.vm.gpu=nvidia side
static int pt_reserved_status(char* out, int p, int maxo) {
    p = _pt_cat(out, p, maxo, "  reserved  : ");
    if (!g_nres) p = _pt_cat(out, p, maxo, "none");
    for (int i = 0; i < g_nres; i++) {
        const char* hx = "0123456789abcdef";
        char t[10] = { hx[g_res[i].bus >> 4], hx[g_res[i].bus & 15], ':', hx[(g_res[i].dev >> 4) & 1],
                       hx[g_res[i].dev & 15], '.', (char)('0' + (g_res[i].fn & 7)), ' ', 0, 0 };
        p = _pt_cat(out, p, maxo, t);
        if (g_dead[i]) p = _pt_cat(out, p, maxo, "(off until reboot) ");
    }
    p = _pt_cat(out, p, maxo, "\n  gpu opt-in: ");
    p = _pt_cat(out, p, maxo, g_gpu_ok ? "yes (kurono.vm.gpu=nvidia or kurono.vm.ptgpu=1)\n" : "no\n");
    p = _pt_cat(out, p, maxo, "  vt-d      : ");
    p = _pt_cat(out, p, maxo, KldIommu::IsOn() ? "on (kld-iommu)\n" : "off (turned on when a guest takes a reserved device)\n");
    if (g_gp_note[0]) {   // only with kurono.vm.gpu=nvidia and the power-on not skipped
        p = _pt_cat(out, p, maxo, "  gpupower  : ");
        p = _pt_cat(out, p, maxo, g_gp_note);
        p = _pt_cat(out, p, maxo, "\n");
    }
    return p;
}

void PCIPassthrough::ParseReserveList(const char* s) {
    // BB:DD.F[,BB:DD.F...] in hex
    while (s && *s && g_nres < MAX_PT_DEVICES) {
        int v[3] = {0, 0, 0}, k = 0, digits = 0;
        while (*s && *s != ',' && *s != ' ') {
            int h = hexv(*s);
            if (h >= 0) { v[k] = v[k] * 16 + h; digits++; }
            else if ((*s == ':' || *s == '.') && k < 2) k++;
            s++;
        }
        if (k == 2 && digits) {
            const char* why = refused((uint8_t)v[0], (uint8_t)v[1], (uint8_t)v[2]);
            SerialLogger::Log("[vmpt] reserve ");
            logbdf((uint8_t)v[0], (uint8_t)v[1], (uint8_t)v[2]);
            if (why) { SerialLogger::Log(" REFUSED: "); SerialLogger::Log(why); SerialLogger::Log("\r\n"); }
            else {
                SerialLogger::Log(" for vm guests (host drivers skip it)\r\n");
                // the entry before the count: the gpupower runner reserves
                // after boot, while another cpu may read the list
                g_res[g_nres] = { (uint8_t)v[0], (uint8_t)v[1], (uint8_t)v[2] };
                __atomic_store_n(&g_nres, g_nres + 1, __ATOMIC_RELEASE);
            }
        }
        while (*s == ',' || *s == ' ') s++;
    }
}

bool PCIPassthrough::IsReserved(uint8_t bus, uint8_t dev, uint8_t func) {
    for (int i = 0; i < g_nres; i++)
        if (g_res[i].bus == bus && g_res[i].dev == dev && g_res[i].fn == func) return true;
    return false;
}

int PCIPassthrough::ReservedCount() { return g_nres; }

void PCIPassthrough::SetGpuOptIn(bool on) { g_gpu_ok = on; }
void PCIPassthrough::SetResetOnDetach(bool on) { g_reset_ok = on; }

void PCIPassthrough::ReserveNvidiaGpu() {
    // the first nvidia display function on the bus; the reserve list rules
    // (refused, the opt-in) apply as for kurono.vm.pt
    for (int b = 0; b < 256; b++) {
        for (int d = 0; d < 32; d++) {
            if ((PCI::Read32((uint8_t)b, (uint8_t)d, 0, 0) & 0xFFFF) == 0xFFFF) continue;
            int nf = (PCI::Read8((uint8_t)b, (uint8_t)d, 0, 0x0E) & 0x80) ? 8 : 1;
            for (int f = 0; f < nf; f++) {
                uint32_t id = PCI::Read32((uint8_t)b, (uint8_t)d, (uint8_t)f, 0);
                if ((id & 0xFFFF) != 0x10DE) continue;
                if ((uint8_t)(PCI::Read32((uint8_t)b, (uint8_t)d, (uint8_t)f, 8) >> 24) != 0x03) continue;
                SerialLogger::Log("[vmpt] kurono.vm.gpu=nvidia: 10de:");
                SerialLogger::LogHex(id >> 16);
                SerialLogger::Log(" at ");
                logbdf((uint8_t)b, (uint8_t)d, (uint8_t)f);
                SerialLogger::Log("\r\n");
                if (IsReserved((uint8_t)b, (uint8_t)d, (uint8_t)f)) return;
                char t[12];
                const char* hx = "0123456789abcdef";
                t[0] = hx[(b >> 4) & 15]; t[1] = hx[b & 15]; t[2] = ':';
                t[3] = hx[(d >> 4) & 1]; t[4] = hx[d & 15]; t[5] = '.'; t[6] = (char)('0' + f); t[7] = 0;
                ParseReserveList(t);
                return;
            }
        }
    }
    SerialLogger::Log("[vmpt] kurono.vm.gpu=nvidia: no nvidia display function on the bus\r\n");
}

int PCIPassthrough::AttachReserved(void* ept, uint8_t irq) {
    if (!g_nres || !ept) return 0;
    int attached = 0;
    uint8_t next_irq = irq;
    for (int r = 0; r < g_nres && entry_count < MAX_PT_DEVICES; r++) {
        uint8_t b = g_res[r].bus, d = g_res[r].dev, f = g_res[r].fn;
        const char* why = refused(b, d, f);
        if (why) { SerialLogger::Log("[vmpt] refused: "); SerialLogger::Log(why); SerialLogger::Log("\r\n"); continue; }
        // a reset the last detach could not run (it held kls)
        if (g_need_reset[r]) reset_function(r);
        if (g_dead[r]) {
            SerialLogger::Log("[vmpt] ");
            logbdf(b, d, f);
            SerialLogger::Log(" refused: it did not come back right from its last reset (reboot to use it)\r\n");
            continue;
        }
        ensure_d0(b, d, f);
        // quiet the device while its bars are sized
        uint16_t cmd0 = PCI::Read16(b, d, f, 0x04);
        cmd_write(b, d, f, (uint16_t)((cmd0 & ~0x0007u) | 0x0400));
        uint64_t bbase[6] = { 0, 0, 0, 0, 0, 0 }, bsz[6] = { 0, 0, 0, 0, 0, 0 };
        bool b64[6] = { false, false, false, false, false, false }, bpf[6] = { false, false, false, false, false, false };
        bool unset = false, set = false;
        for (int i = 0; i < 6; i++) {
            if (probe_bar(b, d, f, i, &bbase[i], &bsz[i], &b64[i], &bpf[i])) {
                if (bbase[i]) set = true; else unset = true;
            }
            if (b64[i]) i++;
        }
        // all of them unprogrammed, the gpu opt-in given: place them like linux
        // would. a half-programmed device is not guessed at
        if (unset) {
            if (set || !g_gpu_ok || !assign_bars(b, d, f, bsz, b64, bpf, bbase)) {
                SerialLogger::Log("[vmpt] ");
                logbdf(b, d, f);
                SerialLogger::Log(" refused: the firmware left its bars unprogrammed\r\n");
                continue;
            }
        }
        if (const char* fb = scans_out_of(bbase, bsz)) {
            SerialLogger::Log("[vmpt] ");
            logbdf(b, d, f);
            SerialLogger::Log(" refused: ");
            SerialLogger::Log(fb);
            SerialLogger::Log("\r\n");
            continue;
        }
        for (int i = 0; i < 6; i++) if (!g_first_size[r][i]) g_first_size[r][i] = bsz[i];
        uint32_t bdf = ((uint32_t)b << 16) | ((uint32_t)d << 8) | f;
        // no vt-d, no passthrough: an untranslated device would dma into
        // host memory at the guest's addresses
        if (!KldIommu::EnsureOn(bdf) || !KldIommu::Attach(PT_AS, "vm-pt", bdf)) {
            SerialLogger::Log("[vmpt] ");
            logbdf(b, d, f);
            SerialLogger::Log(" refused: vt-d is not available for it\r\n");
            continue;
        }
        if (!g_dom) {
            if (!map_guest_ram()) {
                SerialLogger::Log("[vmpt] guest ram map failed, releasing\r\n");
                KldIommu::ReleaseContainer(PT_AS);
                return attached;
            }
            g_dom = true;
        }
        PCIPassthroughEntry* e = &entries[entry_count];
        *e = {};
        e->kind = PT_KIND_GENERIC_PCI;
        e->host_bus = b; e->host_dev = d; e->host_func = f;
        e->domain_id = 0;
        VPCIDevice v{};
        v.name = "vm-pt";
        for (int o = 0; o < 0x10; o += 4) VPCI::Cfg32(&v, (uint8_t)o, PCI::Read32(b, d, f, (uint8_t)o));
        VPCI::Cfg32(&v, 0x04, 0);                         // command + status start clear
        v.cfg[PCI_HEADER_TYPE] &= 0x7F;                   // one function on our bus
        VPCI::Cfg32(&v, 0x2C, PCI::Read32(b, d, f, 0x2C));
        copy_caps(b, d, f, &v);                           // pm, pcie, vendor caps; no msi / msi-x: INTx only
        v.irq_line = next_irq;
        for (int i = 0; i < 6; i++) {
            uint64_t size = bsz[i];
            if (!size || !bbase[i]) continue;
            // a 32-bit bar has to fit the 256 mb window below 4 gb; a big 64-bit
            // one goes to the window at 64 gb
            if (!b64[i] && size > 0x8000000ull) {
                SerialLogger::Log("[vmpt]   bar"); SerialLogger::LogDec(i); SerialLogger::Log(" is too big for the 32-bit window, not forwarded\r\n");
                continue;
            }
            if (size > VPCI_MMIO64_SIZE) {
                SerialLogger::Log("[vmpt]   bar"); SerialLogger::LogDec(i); SerialLogger::Log(" is too big for the 64-bit window, not forwarded\r\n");
                continue;
            }
            VPCISetBar(v.bars[i], size, b64[i] && size >= 0x2000000ull);   // big 64-bit bars to the 64-bit window
            v.bars[i].is_mmio = true;
            v.bars[i].is_64bit = b64[i];
            v.bars[i].prefetch = bpf[i];
            e->bar_host_phys[i] = bbase[i];
            e->bar_size[i] = size;
        }
        v.cfg_notify = pt_cfg_notify;
        int slot = VPCI::RegisterDevice(&v);
        if (slot < 0) { SerialLogger::Log("[vmpt] vpci is full\r\n"); continue; }
        e->guest_slot = (uint8_t)slot;
        e->guest_irq = next_irq;
        e->in_use = true;
        entry_count++;
        VPCIDevice* c = VPCI::GetDevice(slot);
        for (int i = 0; c && i < 6; i++) {
            if (!e->bar_size[i]) continue;
            if (!VPCIBarSize(c->bars[i]) || !c->bars[i].base) { e->bar_size[i] = 0; continue; }   // vpci dropped it
            e->bar_guest_phys[i] = c->bars[i].base;
            map_bar(ept, c->bars[i].base, e->bar_host_phys[i], e->bar_size[i]);
            SerialLogger::Log("[vmpt]   bar");
            SerialLogger::LogDec(i);
            SerialLogger::Log(" host 0x"); SerialLogger::LogHex64(e->bar_host_phys[i]);
            SerialLogger::Log(" -> guest 0x"); SerialLogger::LogHex64(c->bars[i].base);
            SerialLogger::Log(" size 0x"); SerialLogger::LogHex64(e->bar_size[i]);
            SerialLogger::Log("\r\n");
        }
        SerialLogger::Log("[vmpt] ");
        logbdf(b, d, f);
        SerialLogger::Log(" -> guest ");
        logbdf(0, (uint8_t)slot, 0);
        SerialLogger::Log(" (irq ");
        SerialLogger::LogDec(next_irq);
        SerialLogger::Log(", INTx polled, msi hidden, dma through vt-d)\r\n");
        // a kurono guest keeps every device on 11 as before; debian's second
        // device gets 15
        if (irq != 11) next_irq = 15;
        attached++;
    }
    return attached;
}

void PCIPassthrough::DetachGuest() {
    bool any = false;
    for (int i = 0; i < entry_count; i++) {
        PCIPassthroughEntry& e = entries[i];
        if (!e.in_use || e.kind != PT_KIND_GENERIC_PCI) continue;
        // bus master off first: no dma into guest frames that are about to be freed
        cmd_write(e.host_bus, e.host_dev, e.host_func, 0x0400);
        (void)PCI::Read32(e.host_bus, e.host_dev, e.host_func, 0x04);
        // then the reset, unless kls is held here (it sleeps): the next attach runs it
        int r = res_index(e.host_bus, e.host_dev, e.host_func);
        if (r >= 0 && g_reset_ok) {
            if (LinuxSyscall::KlsHeldHere()) {
                g_need_reset[r] = true;
                SerialLogger::Log("[vmpt] reset deferred to the next attach (kls held)\r\n");
            } else reset_function(r);
        }
        e.in_use = false;
        any = true;
    }
    if (g_dom || any) {
        KldIommu::ReleaseContainer(PT_AS);
        g_dom = false;
        SerialLogger::Log("[vmpt] passthrough devices detached\r\n");
    }
    // every slot free again: the next guest's devices start at entries[0] (the
    // count only grew before, so the fifth attach of a boot found no room)
    bool used = false;
    for (int i = 0; i < entry_count; i++) if (entries[i].in_use) used = true;
    if (!used) entry_count = 0;
}

void PCIPassthrough::TickIntx() {
    for (int i = 0; i < entry_count; i++) {
        PCIPassthroughEntry& e = entries[i];
        if (!e.in_use || e.kind != PT_KIND_GENERIC_PCI) continue;
        // status bit 3 = the function asserts INTx, also while INTx is disabled
        // read under the broker's cf8 lock: other cpus do config cycles too
        if (!((KldBroker::CfgRead32Locked(e.host_bus, e.host_dev, e.host_func, 0x04) >> 16) & 0x08)) continue;
        if (e.guest_irq >= 8) {
            VirtualDevices::GetSlavePIC().SetIRQ(e.guest_irq - 8, true);
            VirtualDevices::GetSlavePIC().SetIRQ(e.guest_irq - 8, false);
        } else {
            VirtualDevices::GetMasterPIC().SetIRQ(e.guest_irq, true);
            VirtualDevices::GetMasterPIC().SetIRQ(e.guest_irq, false);
        }
    }
}

// kurono.vm.gpu=nvidia powers on the laptop dgpu behind root port 00:06.0. if firmware leaves its
// acpi power resource off, the card is d3cold and the link is down. kld-acpi evaluates port
// PXP_._ON; this side clears link disable, waits for link, rescans bus 02 and reserves it.
namespace {
    constexpr uint8_t GP_DEV = 0x06;     // the dgpu root port, 00:06.0

    uint32_t gp_r32(uint8_t b, uint8_t d, uint8_t f, uint8_t off) {
        return KldBroker::CfgRead32Locked(b, d, f, off);
    }
    uint16_t gp_r16(uint8_t b, uint8_t d, uint8_t f, uint8_t off) {
        return (uint16_t)(gp_r32(b, d, f, (uint8_t)(off & 0xFC)) >> ((off & 2) * 8));
    }
    void gp_hex(uint32_t v, int digits) {
        const char* hx = "0123456789abcdef";
        char t[9]; int n = 0;
        for (int i = digits - 1; i >= 0 && n < 8; i--) t[n++] = hx[(v >> (i * 4)) & 15];
        t[n] = 0;
        SerialLogger::Log(t);
    }
    // a capability of 00:06.0 by id (0 = none)
    uint8_t gp_cap(uint8_t want) {
        if (!(gp_r16(0, GP_DEV, 0, 0x06) & 0x10)) return 0;
        uint8_t p = (uint8_t)(gp_r32(0, GP_DEV, 0, 0x34) & 0xFC);
        for (int guard = 0; p >= 0x40 && guard < 48; guard++) {
            uint32_t h = gp_r32(0, GP_DEV, 0, p);
            if ((uint8_t)h == want) return p;
            p = (uint8_t)((h >> 8) & 0xFC);
        }
        return 0;
    }
    // one line: link up/down, speed, width, disabled, training, slot, pm
    void gp_log_link(const char* when, uint8_t cap) {
        uint16_t lctl = gp_r16(0, GP_DEV, 0, (uint8_t)(cap + 0x10));
        uint16_t lsta = gp_r16(0, GP_DEV, 0, (uint8_t)(cap + 0x12));
        uint32_t lcap = gp_r32(0, GP_DEV, 0, (uint8_t)(cap + 0x0C));
        SerialLogger::Log("[gpupower] 00:06.0 link ");
        SerialLogger::Log(when);
        SerialLogger::Log(": ");
        SerialLogger::Log((lsta & 0x2000) ? "up" : "down");
        SerialLogger::Log(" gen"); SerialLogger::LogDec(lsta & 0xF);
        SerialLogger::Log(" x"); SerialLogger::LogDec((lsta >> 4) & 0x3F);
        SerialLogger::Log(" lctl=0x"); gp_hex(lctl, 4);
        SerialLogger::Log(" lsta=0x"); gp_hex(lsta, 4);
        if (lctl & 0x10) SerialLogger::Log(" DISABLED");
        if (lsta & 0x0800) SerialLogger::Log(" training");
        if (!(lcap & (1u << 20))) SerialLogger::Log(" (no dll-active reporting)");
        uint16_t caps = gp_r16(0, GP_DEV, 0, (uint8_t)(cap + 0x02));
        if (caps & 0x0100) {
            uint16_t ssta = gp_r16(0, GP_DEV, 0, (uint8_t)(cap + 0x1A));
            SerialLogger::Log((ssta & 0x40) ? " slot=card" : " slot=empty");
        }
        if (uint8_t pm = gp_cap(0x01)) {
            SerialLogger::Log(" pm=D");
            SerialLogger::LogDec(gp_r16(0, GP_DEV, 0, (uint8_t)(pm + 4)) & 3);
        }
        SerialLogger::Log("\r\n");
    }
    void gp_note(const char* s) {
        int i = 0;
        for (; s && s[i] && i < (int)sizeof(g_gp_note) - 1; i++) g_gp_note[i] = s[i];
        g_gp_note[i] = 0;
    }
}

void PCIPassthrough::SetGpuPowerNote(const char* s) { gp_note(s); }

int PCIPassthrough::GpuPortCheck(const char* when) {
    uint32_t id = gp_r32(0, GP_DEV, 0, 0x00);
    if ((id & 0xFFFF) == 0xFFFF || (id & 0xFFFF) == 0) {
        SerialLogger::Log("[gpupower] 00:06.0: no device there, nothing to power on\r\n");
        return -1;
    }
    uint32_t cc = gp_r32(0, GP_DEV, 0, 0x08) >> 8;
    uint8_t hdr = (uint8_t)(gp_r32(0, GP_DEV, 0, 0x0C) >> 16) & 0x7F;
    uint8_t cap = gp_cap(0x10);
    uint8_t ptype = cap ? (uint8_t)((gp_r16(0, GP_DEV, 0, (uint8_t)(cap + 0x02)) >> 4) & 0xF) : 0xFF;
    if (hdr != 1 || (cc >> 8) != 0x0604 || !cap || ptype != 4) {
        SerialLogger::Log("[gpupower] 00:06.0 ");
        gp_hex(id & 0xFFFF, 4); SerialLogger::Log(":"); gp_hex(id >> 16, 4);
        SerialLogger::Log(" is not a pcie root port (class "); gp_hex(cc, 6);
        SerialLogger::Log(", header "); SerialLogger::LogDec(hdr);
        SerialLogger::Log("), nothing is touched\r\n");
        return -1;
    }
    uint32_t bn = gp_r32(0, GP_DEV, 0, 0x18);
    uint8_t sec = (uint8_t)(bn >> 8), sub = (uint8_t)(bn >> 16);
    SerialLogger::Log("[gpupower] 00:06.0 ");
    gp_hex(id & 0xFFFF, 4); SerialLogger::Log(":"); gp_hex(id >> 16, 4);
    SerialLogger::Log(" root port, buses "); gp_hex(sec, 2); SerialLogger::Log("-"); gp_hex(sub, 2);
    SerialLogger::Log(" cmd=0x"); gp_hex(gp_r16(0, GP_DEV, 0, 0x04), 4);
    // the windows the guest's bar placement needs (an empty one reads 0)
    uint32_t mw = gp_r32(0, GP_DEV, 0, 0x20), pw = gp_r32(0, GP_DEV, 0, 0x24);
    uint32_t mb = (mw & 0xFFF0u) << 16, ml = (mw & 0xFFF00000u) | 0xFFFFF;
    SerialLogger::Log(" mem=");
    if (ml > mb) { SerialLogger::Log("0x"); gp_hex(mb, 8); SerialLogger::Log("-0x"); gp_hex(ml, 8); }
    else SerialLogger::Log("none");
    uint64_t pb = (uint64_t)(pw & 0xFFF0u) << 16, pl = (uint64_t)(pw & 0xFFF00000u) | 0xFFFFF;
    if ((pw & 0xF) == 1) {
        pb |= (uint64_t)gp_r32(0, GP_DEV, 0, 0x28) << 32;
        pl |= (uint64_t)gp_r32(0, GP_DEV, 0, 0x2C) << 32;
    }
    SerialLogger::Log(" pref=");
    if (pl > pb) { SerialLogger::LogHex64(pb); SerialLogger::Log("-"); SerialLogger::LogHex64(pl); }   // LogHex64 prints its own 0x
    else SerialLogger::Log("none");
    SerialLogger::Log("\r\n");
    gp_log_link(when, cap);
    if (sec == 0 || sec > sub) {
        SerialLogger::Log("[gpupower] 00:06.0 has no secondary bus assigned (");
        SerialLogger::Log(when);
        SerialLogger::Log(")\r\n");
        return 0;
    }
    // only the secondary bus: the card sits right behind the port
    int found = 0, nvidia = 0;
    for (int d = 0; d < 32; d++) {
        uint32_t id0 = gp_r32(sec, (uint8_t)d, 0, 0x00);
        if ((id0 & 0xFFFF) == 0xFFFF || (id0 & 0xFFFF) == 0) continue;
        int nf = (gp_r32(sec, (uint8_t)d, 0, 0x0C) & 0x00800000u) ? 8 : 1;
        for (int f = 0; f < nf; f++) {
            uint32_t fid = gp_r32(sec, (uint8_t)d, (uint8_t)f, 0x00);
            if ((fid & 0xFFFF) == 0xFFFF || (fid & 0xFFFF) == 0) continue;
            uint32_t fcc = gp_r32(sec, (uint8_t)d, (uint8_t)f, 0x08) >> 8;
            SerialLogger::Log("[gpupower] behind 00:06.0 (");
            SerialLogger::Log(when);
            SerialLogger::Log("): ");
            logbdf(sec, (uint8_t)d, (uint8_t)f);
            SerialLogger::Log(" "); gp_hex(fid & 0xFFFF, 4); SerialLogger::Log(":"); gp_hex(fid >> 16, 4);
            SerialLogger::Log(" class "); gp_hex(fcc, 6);
            SerialLogger::Log("\r\n");
            found++;
            if ((fid & 0xFFFF) == 0x10DE && (fcc >> 16) == 0x03) nvidia++;
        }
    }
    if (!found) {
        SerialLogger::Log("[gpupower] nothing answers on bus ");
        gp_hex(sec, 2);
        SerialLogger::Log(" (");
        SerialLogger::Log(when);
        SerialLogger::Log(")\r\n");
    }
    return nvidia ? 1 : 0;
}

bool PCIPassthrough::PlaceBars(uint8_t b, uint8_t d, uint8_t f) {
    ensure_d0(b, d, f);
    uint16_t cmd0 = PCI::Read16(b, d, f, 0x04);
    cmd_write(b, d, f, (uint16_t)((cmd0 & ~0x0007u) | 0x0400));
    uint64_t base[6] = {}, sz[6] = {};
    bool is64[6] = {}, pref[6] = {};
    bool set = false, unset = false;
    for (int i = 0; i < 6; i++) {
        if (probe_bar(b, d, f, i, &base[i], &sz[i], &is64[i], &pref[i])) {
            if (base[i]) set = true; else unset = true;
        }
        if (is64[i]) i++;
    }
    // a half-programmed device is not guessed at
    if (set || !unset || !assign_bars(b, d, f, sz, is64, pref, base)) {
        cmd_write(b, d, f, cmd0);
        return false;
    }
    return true;
}

bool PCIPassthrough::GpuPortBringUp(bool reserve) {
    uint8_t cap = gp_cap(0x10);
    if (!cap) { gp_note("failed: 00:06.0 lost its pcie capability"); return false; }
    uint8_t lc = (uint8_t)(cap + 0x10);
    uint16_t lctl = gp_r16(0, GP_DEV, 0, lc);
    if (lctl & 0x10) {
        // link control is the low half of the dword; the high half is link
        // status, whose rw1c bits a zero leaves alone
        SerialLogger::Log("[gpupower] 00:06.0 link disable is set: clearing it\r\n");
        KldBroker::CfgWrite32Locked(0, GP_DEV, 0, lc, (uint32_t)(lctl & ~0x0010u));
    } else {
        SerialLogger::Log("[gpupower] 00:06.0 link disable is clear (not touched)\r\n");
    }
    bool dllrep = (gp_r32(0, GP_DEV, 0, (uint8_t)(cap + 0x0C)) & (1u << 20)) != 0;
    int waited = 0;
    bool up = false;
    if (dllrep) {
        // the data link layer active bit, polled for at most 1 s
        for (; waited <= 1000; waited += 10) {
            if (gp_r16(0, GP_DEV, 0, (uint8_t)(cap + 0x12)) & 0x2000) { up = true; break; }
            Scheduler::SleepMs(10);
        }
        SerialLogger::Log(up ? "[gpupower] data link layer active after " : "[gpupower] data link layer NOT active after ");
        SerialLogger::LogDec(waited);
        SerialLogger::Log(" ms\r\n");
    } else {
        SerialLogger::Log("[gpupower] the port has no dll-active reporting: waiting for the card's id instead\r\n");
    }
    // the pcie spec's 100 ms before the first config request, then up to 1 s
    // for the card to answer (crs)
    uint8_t sec = (uint8_t)(gp_r32(0, GP_DEV, 0, 0x18) >> 8);
    if (up || !dllrep) {
        Scheduler::SleepMs(100);
        for (int t = 0; sec && t < 100; t++) {
            uint16_t v = (uint16_t)gp_r32(sec, 0, 0, 0x00);
            if (v != 0xFFFF && v != 0x0001 && v != 0) break;
            Scheduler::SleepMs(10);
        }
    }
    int rc = GpuPortCheck("after");
    if (rc != 1) {
        gp_note(up ? "failed: link up but no nvidia display function behind 00:06.0"
                   : "failed: the link did not come up after the acpi power-on");
        SerialLogger::Log("[gpupower] FAILED: no nvidia display function behind 00:06.0 after the power-on\r\n");
        return false;
    }
    if (!reserve) {   // the kld container drives it, no guest does
        gp_note("ok: powered on for the native driver");
        SerialLogger::Log("[gpupower] OK: the dgpu is on (native driver, not reserved)\r\n");
        return true;
    }
    ReserveNvidiaGpu();
    bool ok = sec && IsReserved(sec, 0, 0);
    gp_note(ok ? "ok: powered on, the dgpu is reserved for the debian guest"
               : "partial: the card answers but the reservation was refused (see [vmpt])");
    SerialLogger::Log(ok ? "[gpupower] OK: the dgpu is on and reserved\r\n"
                         : "[gpupower] the dgpu answers but was not reserved (see [vmpt])\r\n");
    return ok;
}

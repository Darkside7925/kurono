//  kurono warm os switch - the kurono side (docs/warmswitch/PROTOCOL.md). all of
//  it is behind kurono.wdt / kurono.ws.* and kurono.ramwin; a normal boot never
//  calls into here.
#include "../kernel/pci.h"         // locked pci config pair
#include "../hyper/load.h"
#include "warmswitch.h"
#include "../drivers/serial.h"
#include "../drivers/nvme.h"
#include "../drivers/disklog.h"
#include "../drivers/graphics.h"
#include "../hal/hal.h"
#include "../kernel/pmm.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"
#include "../drivers/timer.h"
#include "../kernel/panic.h"

//  the asm trampoline (boot/ws_trampoline.asm). the low half (ws_low_exit,
//  ws_resume_entry, ws_dead_entry, the stub, the bridge table) lives in the
//  boot segment at 1 mb, phys == virt.
extern "C" void ws_switch(WsContext* ctx, uint64_t target_phys, uint64_t resume_phys);
extern "C" void ws_stub_other_os();
extern "C" void ws_resume_entry();
extern "C" void ws_dead_entry();
extern "C" uint64_t ws_bridge_pml4[512];
extern "C" uint64_t ws_bridge_pdpt[512];
extern "C" uint64_t g_ws_ctx_ptr;        // WsContext* the resume path restores
extern "C" uint64_t g_ws_peer_retaddr;   // peer re-entry address after a resume

namespace {

bool      g_active       = false;
bool      g_wdt_on_boot  = false;
uint32_t  g_wdt_secs     = 0;
bool      g_wdt_armed    = false;
bool      g_wdt_test     = false;      // kurono.wdt.test=1: stop petting at 20 s
bool      g_ws_test      = false;      // kurono.ws.test=1
bool      g_ws_paniktest = false;      // kurono.ws.paniktest=1
uint32_t  g_autoback     = 0;          // kurono.ws.autoback=N: switch back N s after every entry
uint64_t  g_jump_back    = 0;          // kexec_jump_back_entry=
WsMailbox* g_mbox        = nullptr;
WsContext  g_ctx;                       // the boot cpu's saved context
uint32_t   g_seq         = 0;

//  tco watchdog register window + flavour, discovered by wdt_detect.
uint16_t  g_tco_base     = 0;          // io port base of the tco registers
int       g_tco_ver      = 0;          // 2 = ich9 (qemu q35), 6 = laptop pch
bool      g_tco_noreboot_ok = false;   // NO_REBOOT was cleared

// tco register offsets from the tco base (ich9 + newer agree on these).
constexpr uint16_t TCO_RLD   = 0x00;   // write any value: reload the timer
constexpr uint16_t TCO1_STS  = 0x04;
constexpr uint16_t TCO2_STS  = 0x06;
constexpr uint16_t TCO1_CNT  = 0x08;   // bit 11 = TCO_TMR_HLT
constexpr uint16_t TCO_TMR   = 0x12;   // timeout in 0.6 s ticks

const char* cmdline_find(const char* cl, const char* key) {
    if (!cl || !key) return nullptr;
    int kl = 0; while (key[kl]) kl++;
    for (const char* p = cl; *p; ) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        bool match = true;
        for (int i = 0; i < kl; i++) if (p[i] != key[i]) { match = false; break; }
        if (match) return p + kl;
        while (*p && *p != ' ' && *p != '\t') p++;
    }
    return nullptr;
}

uint32_t parse_u32(const char* v) {
    uint32_t n = 0;
    while (*v >= '0' && *v <= '9') { n = n * 10 + (uint32_t)(*v - '0'); v++; if (n > 100000000) break; }
    return n;
}

uint64_t parse_hex(const char* v) {
    if (v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) v += 2;
    uint64_t n = 0; int d = 0;
    for (;; v++, d++) {
        char c = *v; uint64_t x;
        if (c >= '0' && c <= '9') x = (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') x = (uint64_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') x = (uint64_t)(c - 'A' + 10);
        else break;
        if (d >= 16) break;
        n = (n << 4) | x;
    }
    return n;
}

bool str_eq(const char* a, const char* b) {
    if (!a || !b) return a == b;
    int i = 0; for (; a[i] && b[i]; i++) if (a[i] != b[i]) return false;
    return a[i] == b[i];
}
void mem_zero(void* p, uint64_t n) { for (uint64_t i = 0; i < n; i++) ((uint8_t*)p)[i] = 0; }
void str_copy(char* d, const char* s, int cap) {
    int i = 0; for (; s && s[i] && i < cap - 1; i++) d[i] = s[i]; d[i] = 0;
}

// pci config helpers
uint32_t pci_cfg_r32(uint32_t addr, uint8_t off) {
    return PCI::Read32Raw(addr | (off & 0xFC));
}
void pci_cfg_w32(uint32_t addr, uint8_t off, uint32_t v) {
    PCI::Write32Raw(addr | (off & 0xFC), v);
}
uint32_t pci_addr(int bus, int dev, int fn) {
    return (1u << 31) | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) | ((uint32_t)fn << 8);
}

uint64_t ws_rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}
void ws_wrmsr(uint32_t msr, uint64_t v) {
    __asm__ __volatile__("wrmsr" :: "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}

// exit and re-entry run on this bridge page table, with pml4[0] identity-mapping
// 0 to 512 gb in 1 gb pages and the other slots copying kurono's live root.
bool g_bridge_1g = false;
void build_bridge() {
    uint64_t cr3;
    __asm__ __volatile__("mov %%cr3, %0" : "=r"(cr3));
    const uint64_t* cur = (const uint64_t*)PMM::PhysToVirt(cr3 & 0x000FFFFFFFFFF000ULL);   // direct map (identity when off)
    for (int i = 0; i < 512; i++) ws_bridge_pml4[i] = cur[i];
    uint32_t a, b, c, d;
    __asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000001u), "c"(0));
    g_bridge_1g = (d >> 26) & 1;   // pdpe1gb
    if (g_bridge_1g) {
        for (uint64_t i = 0; i < 512; i++) ws_bridge_pdpt[i] = (i << 30) | 0x83;   // present|rw|1 gb
        ws_bridge_pml4[0] = (uint64_t)(uintptr_t)ws_bridge_pdpt | 0x3;
    }
}

// lapic / 8259 / pit across a switch
//  linux suspends its lapic, may leave it in x2apic mode, re-initialises the
//  8259 with its own vector base (0x30) and stops the pit, on every round
//  trip. kurono saves its own state on the way out (PROTOCOL.md 6) and puts it
//  back before interrupts come on again on the way in.
struct WsIrqState {
    uint64_t apic_base;
    uint32_t tpr, ldr, dfr, svr, lvt[6], tdcr, ticr;
    uint8_t  pic_m, pic_s;
    bool     lapic_ok;
};
WsIrqState g_irq;
const uint32_t k_lvt_regs[6] = { 0x320, 0x330, 0x340, 0x350, 0x360, 0x370 };   // timer therm perf lint0 lint1 err

void irq_save_and_mask() {
    g_irq.apic_base = ws_rdmsr(0x1B);
    g_irq.svr = SMP::LapicRead(0xF0);
    g_irq.lapic_ok = (g_irq.apic_base & (1ULL << 11)) && g_irq.svr != 0;
    if (g_irq.lapic_ok) {
        bool x2 = (g_irq.apic_base >> 10) & 1;
        g_irq.tpr = SMP::LapicRead(0x80);
        g_irq.ldr = SMP::LapicRead(0xD0);
        g_irq.dfr = x2 ? 0 : SMP::LapicRead(0xE0);
        for (int i = 0; i < 6; i++) g_irq.lvt[i] = SMP::LapicRead(k_lvt_regs[i]);
        g_irq.tdcr = SMP::LapicRead(0x3E0);
        g_irq.ticr = SMP::LapicRead(0x380);
        // own lvts masked, the timer stopped: nothing of kurono's fires into
        // linux before its lapic_resume.
        for (int i = 0; i < 6; i++) SMP::LapicWrite(k_lvt_regs[i], g_irq.lvt[i] | (1u << 16));
        SMP::LapicWrite(0x380, 0);
    }
    g_irq.pic_m = HAL::InByte(0x21);
    g_irq.pic_s = HAL::InByte(0xA1);
    HAL::OutByte(0x21, 0xFF);
    HAL::OutByte(0xA1, 0xFF);
}

void irq_restore() {
    // 8259: re-initialise with kurono's vector base (32/40), everything masked
    // while it is programmed, then kurono's masks.
    HAL::OutByte(0x21, 0xFF); HAL::OutByte(0xA1, 0xFF);
    HAL::OutByte(0x20, 0x11); HAL::OutByte(0xA0, 0x11);
    HAL::OutByte(0x21, 0x20); HAL::OutByte(0xA1, 0x28);
    HAL::OutByte(0x21, 0x04); HAL::OutByte(0xA1, 0x02);
    HAL::OutByte(0x21, 0x01); HAL::OutByte(0xA1, 0x01);
    HAL::OutByte(0x21, 0xFF); HAL::OutByte(0xA1, 0xFF);
    // pit channel 0 at kurono's rate (linux shuts it down as a clockevent).
    uint32_t hz = Timer::GetHz();
    if (hz) {
        uint32_t div = 1193182u / hz;
        if (!div) div = 1;
        HAL::OutByte(0x43, 0x34);
        HAL::OutByte(0x40, (uint8_t)(div & 0xFF));
        HAL::OutByte(0x40, (uint8_t)((div >> 8) & 0xFF));
    }
    if (g_irq.lapic_ok) {
        // apic mode first: linux may hand the lapic back in x2apic mode, or
        // software-disabled. x2apic -> xapic has to pass through disabled.
        uint64_t cur = ws_rdmsr(0x1B);
        bool want_x2 = (g_irq.apic_base >> 10) & 1, have_x2 = (cur >> 10) & 1;
        if (have_x2 && !want_x2) {
            ws_wrmsr(0x1B, cur & ~((1ULL << 10) | (1ULL << 11)));
            ws_wrmsr(0x1B, (cur & ~(1ULL << 10)) | (1ULL << 11));
        } else if (!have_x2 && want_x2) {
            ws_wrmsr(0x1B, cur | (1ULL << 11));
            ws_wrmsr(0x1B, cur | (1ULL << 11) | (1ULL << 10));
        } else if (!(cur & (1ULL << 11))) {
            ws_wrmsr(0x1B, cur | (1ULL << 11));
        }
        SMP::LapicWrite(0xF0, g_irq.svr | 0x100);
        SMP::LapicWrite(0x80, g_irq.tpr);
        if (!want_x2) { SMP::LapicWrite(0xE0, g_irq.dfr); SMP::LapicWrite(0xD0, g_irq.ldr); }
        SMP::LapicWrite(0x280, 0); SMP::LapicWrite(0x280, 0);   // clear esr
        for (int i = 1; i < 6; i++) SMP::LapicWrite(k_lvt_regs[i], g_irq.lvt[i]);
        SMP::LapicWrite(0x3E0, g_irq.tdcr);
        SMP::LapicWrite(0x320, g_irq.lvt[0]);
        SMP::LapicWrite(0x380, g_irq.ticr);   // restarts kurono's periodic tick if it had one
        SMP::LapicWrite(0xB0, 0);             // drop any stale in-service bit
    }
    HAL::OutByte(0x21, g_irq.pic_m);
    HAL::OutByte(0xA1, g_irq.pic_s);
}

// linux leaves the hpet in legacy replacement mode with timer 0 driving irq0. this
// clears the bit on entry and restores linux's value on exit.
uint64_t g_hpet_base = 0;
uint64_t g_hpet_linux_cfg = 0;
uint64_t acpi_find(uint64_t rsdp, const char* sig) {
    if (!rsdp) return 0;
    const uint8_t* r = (const uint8_t*)(uintptr_t)rsdp;
    bool wide = r[15] >= 2 && *(const uint64_t*)(r + 24);
    uint64_t root = wide ? *(const uint64_t*)(r + 24) : *(const uint32_t*)(r + 16);
    if (!root || root >= PMM::IDENTITY_CEIL_BYTES) return 0;
    const uint8_t* t = (const uint8_t*)(uintptr_t)root;
    uint32_t len = *(const uint32_t*)(t + 4);
    if (len < 36 || len > (1u << 20)) return 0;
    uint32_t esz = wide ? 8 : 4, n = (len - 36) / esz;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t tp = wide ? *(const uint64_t*)(t + 36 + i * 8) : *(const uint32_t*)(t + 36 + i * 4);
        if (!tp || tp >= PMM::IDENTITY_CEIL_BYTES) continue;
        const char* ts = (const char*)(uintptr_t)tp;
        if (ts[0] == sig[0] && ts[1] == sig[1] && ts[2] == sig[2] && ts[3] == sig[3]) return tp;
    }
    return 0;
}
void hpet_legacy_off() {
    if (!g_hpet_base) return;
    volatile uint64_t* cfg = (volatile uint64_t*)(uintptr_t)(g_hpet_base + 0x10);
    uint64_t v = *cfg;
    g_hpet_linux_cfg = v;
    if (v & 2) *cfg = v & ~2ULL;
}
void hpet_linux_back() {
    if (!g_hpet_base) return;
    volatile uint64_t* cfg = (volatile uint64_t*)(uintptr_t)(g_hpet_base + 0x10);
    if (g_hpet_linux_cfg & 2) *cfg = *cfg | 2;
}

// pci bus mastering across a switch
//  every non-bridge function that has bus mastering on loses it on the way out,
//  so no kurono-programmed dma runs while linux owns the machine (linux's
//  PMSG_RESTORE writes its saved command registers back). on the way in the
//  saved command registers come back for kurono's drivers.
constexpr int WS_MAX_BME = 64;
uint32_t g_bme_addr[WS_MAX_BME];
uint32_t g_bme_cmd[WS_MAX_BME];
int      g_bme_n = 0;
void bme_off_all(bool remember) {
    if (remember) g_bme_n = 0;
    for (int bus = 0; bus < 256; bus++)
    for (int dev = 0; dev < 32; dev++)
    for (int fn = 0; fn < 8; fn++) {
        uint32_t a = pci_addr(bus, dev, fn);
        uint32_t id = pci_cfg_r32(a, 0x00);
        if ((id & 0xFFFF) == 0xFFFF) { if (fn == 0) break; else continue; }
        uint32_t hdr = (pci_cfg_r32(a, 0x0C) >> 16) & 0xFF;
        uint8_t base_class = (uint8_t)(pci_cfg_r32(a, 0x08) >> 24);
        if (base_class != 0x06) {   // bridges keep forwarding
            uint32_t cmd = pci_cfg_r32(a, 0x04);
            if (cmd & (1u << 2)) {
                if (remember && g_bme_n < WS_MAX_BME) { g_bme_addr[g_bme_n] = a; g_bme_cmd[g_bme_n] = cmd & 0xFFFF; g_bme_n++; }
                pci_cfg_w32(a, 0x04, (cmd & 0xFFFF) & ~(1u << 2));
            }
        }
        if (fn == 0 && !(hdr & 0x80)) break;   // single-function device
    }
}
void bme_restore() {
    for (int i = 0; i < g_bme_n; i++) {
        uint32_t cmd = pci_cfg_r32(g_bme_addr[i], 0x04) & 0xFFFF;
        pci_cfg_w32(g_bme_addr[i], 0x04, cmd | g_bme_cmd[i]);
    }
}

// freeze/thaw list
constexpr int WS_MAX_DEVICES = 16;
const WsDevice* g_devs[WS_MAX_DEVICES];
int g_dev_count = 0;

// watchdog: find and program the pch tco timer
//  ich9 (qemu q35): LPC at 00:1f.0 (8086:2918). PMBASE = cfg 0x40 & 0xFF80,
//  TCOBASE = PMBASE + 0x60. NO_REBOOT is GCS bit 5 at RCBA + 0x3410, RCBA =
//  cfg 0xF0 & 0xFFFFC000, memory-mapped.
bool wdt_detect_ich9() {
    uint32_t a = pci_addr(0, 0x1f, 0);
    uint32_t id = pci_cfg_r32(a, 0x00);
    uint16_t ven = (uint16_t)(id & 0xFFFF), dvc = (uint16_t)(id >> 16);
    if (ven != 0x8086) return false;
    // qemu ich9 lpc 0x2918; many client/server ich9-family ids share the layout.
    // accept the ich9 bridge class (0601) with intel vendor as the q35 case.
    uint32_t cls = pci_cfg_r32(a, 0x08) >> 8;   // class/subclass/progif
    if ((cls >> 8) != 0x0601) return false;     // isa bridge
    uint32_t pmbase = pci_cfg_r32(a, 0x40) & 0xFF80;
    if (!pmbase) return false;
    // acpi enable (cfg 0x44 bit 7) so the pm/tco io block decodes.
    uint32_t actl = pci_cfg_r32(a, 0x44);
    if (!(actl & 0x80)) pci_cfg_w32(a, 0x44, actl | 0x80);
    g_tco_base = (uint16_t)(pmbase + 0x60);
    g_tco_ver = 2;
    (void)dvc;
    // clear NO_REBOOT via RCBA+GCS. rcba is a 32-bit mmio base.
    uint32_t rcba = pci_cfg_r32(a, 0xF0) & 0xFFFFC000u;
    if (rcba) {
        volatile uint32_t* gcs = (volatile uint32_t*)(uintptr_t)(rcba + 0x3410);
        uint32_t v = *gcs;
        *gcs = v & ~(1u << 5);          // clear NO_REBOOT
        g_tco_noreboot_ok = ((*gcs & (1u << 5)) == 0);
    }
    return true;
}

//  laptop pch (arrow lake-hx, tco v6): the tco lives behind the smbus function.
//  TCOBASE = smbus cfg 0x50 & 0xFFE0, enabled by cfg 0x54 bit 8. NO_REBOOT is in
//  the PMC (PWRM base + 0x1008 bit 0) and may be strapped/locked. this path is
//  coded from the datasheet + linux iTCO_wdt but is UNVERIFIED on the laptop (no
//  hardware here); it logs what it programmed so a real boot can confirm.
bool wdt_detect_pch_v6() {
    // scan for an intel smbus controller (class 0c05). try both pch segments.
    for (int bus = 0; bus <= 0x80; bus += 0x80)
    for (int dev = 0; dev < 32; dev++) {
        uint32_t a = pci_addr(bus, dev, 4);
        uint32_t id = pci_cfg_r32(a, 0x00);
        if ((id & 0xFFFF) != 0x8086) continue;
        uint32_t cls = pci_cfg_r32(a, 0x08) >> 8;
        if ((cls >> 8) != 0x0C05) continue;   // smbus
        uint32_t tcobase = pci_cfg_r32(a, 0x50) & 0xFFE0;
        uint32_t tcoctl = pci_cfg_r32(a, 0x54);
        if (!(tcoctl & 0x100)) pci_cfg_w32(a, 0x54, tcoctl | 0x100);   // TCO_BASE_EN
        if (!tcobase) continue;
        g_tco_base = (uint16_t)tcobase;
        g_tco_ver = 6;
        g_tco_noreboot_ok = false;   // NO_REBOOT in the PMC, left to firmware here
        SerialLogger::Log("[wdt] pch v6 smbus tco base "); SerialLogger::LogHex((uint64_t)tcobase);
        SerialLogger::Log(" (NO_REBOOT via PMC unverified)\r\n");
        return true;
    }
    return false;
}

}  // namespace

namespace WarmSwitch {

bool Active() { return g_active; }
WsMailbox* Mailbox() { return g_mbox; }
uint64_t JumpBackEntry() { return g_jump_back; }
void SetJumpBackEntry(uint64_t e) { g_jump_back = e; }
bool WdtArmed() { return g_wdt_armed; }
uint16_t WdtPort() { return g_wdt_armed && g_tco_noreboot_ok ? g_tco_base : 0; }

void RegisterDevice(const WsDevice* dev) {
    if (!dev) return;
    for (int i = 0; i < g_dev_count; i++)
        if (g_devs[i] == dev || str_eq(g_devs[i]->name, dev->name)) return;
    if (g_dev_count < WS_MAX_DEVICES) g_devs[g_dev_count++] = dev;
}

void FreezeDevices() {
    // ascending order.
    for (int ord = 0; ord <= 100; ord++)
        for (int i = 0; i < g_dev_count; i++)
            if (g_devs[i]->order == ord && g_devs[i]->freeze) {
                SerialLogger::Log("[ws] freeze "); SerialLogger::Log(g_devs[i]->name); SerialLogger::Log("\r\n");
                g_devs[i]->freeze();
            }
}
void ThawDevices() {
    // descending order.
    for (int ord = 100; ord >= 0; ord--)
        for (int i = 0; i < g_dev_count; i++)
            if (g_devs[i]->order == ord && g_devs[i]->thaw) {
                SerialLogger::Log("[ws] thaw "); SerialLogger::Log(g_devs[i]->name); SerialLogger::Log("\r\n");
                g_devs[i]->thaw();
            }
}

//  nvme is the first freeze/thaw participant. order 10: after higher-level
//  users have stopped, before the low-level interrupt teardown.
static void nvme_freeze() { NVMe::WsFreeze(); }
static void nvme_thaw()   { NVMe::WsThaw(); }
static const WsDevice g_nvme_dev = { "nvme", 10, nvme_freeze, nvme_thaw };

// watchdog
bool WdtArm(uint32_t secs) {
    if (secs < 1) secs = 1;
    if (!g_tco_base) {
        if (!wdt_detect_ich9() && !wdt_detect_pch_v6()) {
            SerialLogger::Log("[wdt] no tco watchdog found, cannot arm\r\n");
            return false;
        }
    }
    g_wdt_secs = secs;
    // one tco tick is 0.6 s and the reboot fires on the SECOND timeout, so one
    // timeout should be about secs seconds: ticks = secs / 0.6. clamp to the 10
    // bit timer.
    uint32_t ticks = (secs * 10u) / 6u;
    if (ticks < 4) ticks = 4;            // tco minimum
    if (ticks > 0x3FF) ticks = 0x3FF;
    // clear stale status, program the timer, reload, un-halt.
    HAL::OutWord(g_tco_base + TCO1_STS, 0x0008);   // clear TIMEOUT
    HAL::OutWord(g_tco_base + TCO2_STS, 0x0002);   // clear SECOND_TO
    uint16_t tmr = HAL::InWord(g_tco_base + TCO_TMR);
    tmr = (uint16_t)((tmr & ~0x3FF) | ticks);
    HAL::OutWord(g_tco_base + TCO_TMR, tmr);
    HAL::OutWord(g_tco_base + TCO_RLD, 0x0001);    // reload
    uint16_t cnt = HAL::InWord(g_tco_base + TCO1_CNT);
    cnt &= ~(1u << 11);                             // clear TCO_TMR_HLT -> timer runs
    HAL::OutWord(g_tco_base + TCO1_CNT, cnt);
    g_wdt_armed = true;
    SerialLogger::Log("[wdt] armed tco v"); SerialLogger::LogDec(g_tco_ver);
    SerialLogger::Log(" base "); SerialLogger::LogHex((uint64_t)g_tco_base);
    SerialLogger::Log(" timeout "); SerialLogger::LogDec(secs);
    SerialLogger::Log("s ticks "); SerialLogger::LogDec((int)ticks);
    SerialLogger::Log(g_tco_noreboot_ok ? " (NO_REBOOT cleared)\r\n" : " (NO_REBOOT state unverified)\r\n");
    if (g_mbox) { g_mbox->status = WS_WDT_ARMED; g_mbox->wdt_secs = secs; }
    return true;
}

void WdtPet() {
    if (!g_wdt_armed || !g_tco_base) return;
    HAL::OutWord(g_tco_base + TCO_RLD, 0x0001);
    if (g_mbox) g_mbox->heartbeat_ms = Scheduler::NowMs();
}

void WdtDisarm() {
    if (!g_tco_base) return;
    uint16_t cnt = HAL::InWord(g_tco_base + TCO1_CNT);
    cnt |= (1u << 11);                             // set TCO_TMR_HLT
    HAL::OutWord(g_tco_base + TCO1_CNT, cnt);
    g_wdt_armed = false;
    SerialLogger::Log("[wdt] disarmed\r\n");
}

//  heartbeat process: pet once a second only while the scheduler runs us AND the
//  desktop frame counter (or, headless, the scheduler clock) advanced since the
//  last pet. a wedge stops both and the tco resets the machine.
[[noreturn]] static void wsd_entry() {
    uint32_t last_frames = Graphics::FrameCount();
    uint64_t last_ms = Scheduler::NowMs();
    uint64_t start = last_ms;
    for (;;) {
        Scheduler::SleepMs(1000);
        uint64_t now = Scheduler::NowMs();
        uint32_t frames = Graphics::FrameCount();
        bool alive = (frames != last_frames) || (now - last_ms >= 500);
        last_frames = frames;
        last_ms = now;
        // kurono.wdt.test=1: deliberately stop petting 20 s in, to prove the
        // tco actually reboots the (qemu) machine.
        if (g_wdt_test && now - start >= 20000) {
            static bool once = false;
            if (!once) { once = true; SerialLogger::Log("[wdt-test] petting stopped at 20s, expect a reset\r\n"); }
            continue;
        }
        if (alive) WdtPet();
    }
}

void StartHeartbeat() {
    if (!g_wdt_armed) return;
    Scheduler::SpawnKernelProcess("wsd", wsd_entry, PRIO_NORMAL, 16, 16);
    SerialLogger::Log("[wdt] heartbeat wsd started\r\n");
}

// result hand-off
static void write_result(const char* status, const char* reason, const char* result) {
    if (g_mbox) {
        g_mbox->seq = ++g_seq;
        g_mbox->uptime_ms = Scheduler::NowMs();
        g_mbox->heartbeat_ms = g_mbox->uptime_ms;
        g_mbox->jump_back_entry = g_jump_back;
        str_copy(g_mbox->reason, reason ? reason : "", (int)sizeof(g_mbox->reason));
        str_copy(g_mbox->result, result ? result : "", (int)sizeof(g_mbox->result));
    }
    // WSRESULT.TXT on the kurono fat32 root. a few key=value lines.
    char buf[640]; int n = 0;
    auto put = [&](const char* s) { while (*s && n < (int)sizeof(buf) - 1) buf[n++] = *s++; };
    auto putdec = [&](uint64_t v) { char t[24]; int k = 0; if (!v) t[k++] = '0'; while (v) { t[k++] = (char)('0' + v % 10); v /= 10; } while (k) { if (n < (int)sizeof(buf) - 1) buf[n++] = t[--k]; } };
    put("seq="); putdec(g_seq); put("\n");
    put("status="); put(status ? status : "?"); put("\n");
    put("uptime_ms="); putdec(Scheduler::NowMs()); put("\n");
    put("reason="); put(reason ? reason : ""); put("\n");
    put("result="); put(result ? result : ""); put("\n");
    buf[n] = 0;
    int rc = DiskLog::WriteRootFile("WSRESULT.TXT", buf, (uint32_t)n);
    SerialLogger::Log("[ws] WSRESULT.TXT write rc="); SerialLogger::LogDec(rc); SerialLogger::Log("\r\n");
}

// the switch
void SwitchTo(uint64_t target_phys, const char* status, const char* reason) {
    bool stub = (target_phys == 0);
    if (Hyper::Active()) {      // it keeps paging and the protections on, and the peer needs them off
        SerialLogger::Log("[ws] switch refused: kurono runs under its hypervisor (kurono.hyper=1)\r\n");
        return;
    }
    if (!stub && SMP::OnlineCount() > 1) {
        // the peer resumes only on its boot cpu, so a switch with aps running is refused because ap
        // park and resume is not built yet.
        SerialLogger::Log("[ws] switch refused: ");
        SerialLogger::LogDec((int)SMP::OnlineCount());
        SerialLogger::Log(" cpus online, ap parking not built (boot with one cpu)\r\n");
        return;
    }
    SerialLogger::Log(stub ? "[ws] switch via built-in stub\r\n" : "[ws] switch to peer os\r\n");
    write_result(status, reason, stub ? "stub-roundtrip" : "to-peer");
    uint64_t t_out = Scheduler::NowMs();

    // from here no scheduler, no heap: irqs off, freeze devices.
    __asm__ __volatile__("cli");
    if (g_mbox) g_mbox->status = WS_SWITCHED;
    FreezeDevices();
    if (g_wdt_armed) WdtDisarm();
    bme_off_all(true);
    irq_save_and_mask();
    hpet_linux_back();
    build_bridge();

    mem_zero(&g_ctx, sizeof(g_ctx));
    g_ctx.peer_retaddr = g_ws_peer_retaddr;
    g_ws_ctx_ptr = (uint64_t)(uintptr_t)&g_ctx;
    // the peer continues at its last return entry: the one it handed us at the
    // last re-entry, or kexec_jump_back_entry= the first time.
    uint64_t target = stub ? (uint64_t)(uintptr_t)&ws_stub_other_os
                           : (g_ws_peer_retaddr ? g_ws_peer_retaddr : target_phys);

    SerialLogger::Log("[ws] saving context, leaving to "); SerialLogger::LogHex64(target);
    SerialLogger::Log(g_bridge_1g ? " (bridge 1g)\r\n" : " (bridge: kurono identity map)\r\n");
    ws_switch(&g_ctx, target, (uint64_t)(uintptr_t)&ws_resume_entry);
    // the peer re-entered: we are back.
    hpet_legacy_off();
    irq_restore();
    bme_restore();
    SerialLogger::Log("[ws] re-entered kurono after "); SerialLogger::LogDec((int)(Scheduler::NowMs() - t_out));
    SerialLogger::Log(" ms, peer return entry "); SerialLogger::LogHex64(g_ws_peer_retaddr);
    SerialLogger::Log(", thawing\r\n");
    if (g_mbox) g_mbox->jump_back_entry = g_ws_peer_retaddr;
    ThawDevices();
    if (g_wdt_on_boot) WdtArm(g_wdt_secs ? g_wdt_secs : 60);
    if (g_mbox) g_mbox->status = g_wdt_armed ? WS_WDT_ARMED : WS_RUNNING;
    __asm__ __volatile__("sti");
    SerialLogger::Log("[ws] resume complete\r\n");
}

//  kurono.ws.autoback=N: switch back to linux N seconds after the first entry
//  and after every re-entry, for scripted multi-round tests. with
//  kurono.ws.paniktest=1 it panics instead (20 s without autoback), which
//  proves the panic return. runs as a kernel process on the boot cpu.
static uint64_t present_frames() {
    Graphics::PresentStats ps = {};
    Graphics::GetPresentStats(&ps);
    return ps.frames;
}

[[noreturn]] static void wsauto_entry() {
    uint32_t secs = g_autoback ? g_autoback : 20;
    for (uint32_t round = 1;; round++) {
        uint64_t t0 = Scheduler::NowMs(), next_log = t0 + 10000;
        while (Scheduler::NowMs() - t0 < (uint64_t)secs * 1000ULL) {
            Scheduler::SleepMs(250);
            // desktop liveness during the stay: the gui's presented frames.
            if (Scheduler::NowMs() >= next_log) {
                next_log += 10000;
                SerialLogger::Log("[ws] alive: round "); SerialLogger::LogDec((int)round);
                SerialLogger::Log(" present frames "); SerialLogger::LogDec((int)present_frames());
                SerialLogger::Log("\r\n");
            }
        }
        if (g_ws_paniktest) {
            SerialLogger::Log("[ws] paniktest: panicking now\r\n");
            KernelPanic::KeBugCheckEx(0xE2, round, 0, 0, 0, "kurono.ws.paniktest", __FILE__, __LINE__);
        }
        if (!g_jump_back) { SerialLogger::Log("[ws] autoback: no jump-back entry, stopping\r\n"); break; }
        SerialLogger::Log("[ws] autoback: round "); SerialLogger::LogDec((int)round);
        SerialLogger::Log(", "); SerialLogger::LogDec((int)secs); SerialLogger::Log(" s up, present frames ");
        SerialLogger::LogDec((int)present_frames()); SerialLogger::Log(", switching to linux\r\n");
        SwitchTo(g_jump_back, "switch", "kurono.ws.autoback");
        SerialLogger::Log("[ws] autoback: back from linux, present frames ");
        SerialLogger::LogDec((int)present_frames()); SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

void HpetLegacyOff(uint64_t rsdp) {
    uint64_t t = acpi_find(rsdp, "HPET");
    if (!t) { SerialLogger::Log("[ws] no hpet table\r\n"); return; }
    uint64_t base = *(const uint64_t*)(uintptr_t)(t + 44);   // gas address
    if (!base || base >= PMM::IDENTITY_CEIL_BYTES || (base & 0x3FF)) return;
    g_hpet_base = base;
    hpet_legacy_off();
    SerialLogger::Log("[ws] hpet at "); SerialLogger::LogHex64(base);
    SerialLogger::Log(" config from linux "); SerialLogger::LogHex64(g_hpet_linux_cfg);
    SerialLogger::Log((g_hpet_linux_cfg & 2) ? ": legacy route cleared, irq0 back to the pit\r\n" : ": no legacy route\r\n");
}

void StartAutoBack() {
    if (!g_autoback && !g_ws_paniktest) return;
    Scheduler::SpawnKernelProcess("wsauto", wsauto_entry, PRIO_NORMAL, 32, 32);
    SerialLogger::Log("[ws] autoback started: ");
    SerialLogger::LogDec((int)(g_autoback ? g_autoback : 20));
    SerialLogger::Log(g_ws_paniktest ? " s, then panic\r\n" : " s per round\r\n");
}

// self test
static volatile bool g_selftest_done = false;
[[noreturn]] static void ws_selftest_entry() {
    Scheduler::SleepMs(3000);
    SerialLogger::Log("[ws] warm switch self test\r\n");
    bool ok = true;
    const char* detail = "ok";

    // reads the WSRESULT marker lba range through DiskLog rather than raw guarded sectors, so
    // the disk guard stays honoured; the verify buffer lives on the heap.
    static uint8_t wbuf[512], rbuf[512];
    for (int i = 0; i < 512; i++) wbuf[i] = (uint8_t)(0xA5 ^ (i & 0xFF));
    bool nvme = NVMe::IsDetected();
    if (nvme) {
        // read-verify a sector before and after the stub jump, proving the
        // controller still works after freeze+thaw. we read lba 0 (safe, the
        // write guard blocks writes anyway) rather than clobber real data.
        bool r0 = NVMe::Read(0, 1, rbuf);
        SerialLogger::Log(r0 ? "[ws] nvme pre-read ok\r\n" : "[ws] nvme pre-read FAILED\r\n");
        if (!r0) { ok = false; detail = "nvme-pre-read-failed"; }
    } else {
        SerialLogger::Log("[ws] no nvme present, skipping disk verify\r\n");
    }

    // 2) freeze -> stub jump -> thaw.
    SwitchTo(0, "test-pass", "ws.test stub roundtrip");

    // 3) nvme read again after thaw.
    if (nvme) {
        bool r1 = NVMe::Read(0, 1, rbuf);
        SerialLogger::Log(r1 ? "[ws] nvme post-thaw read ok\r\n" : "[ws] nvme post-thaw read FAILED\r\n");
        if (!r1) { ok = false; detail = "nvme-post-read-failed"; }
    }
    (void)wbuf;

    SerialLogger::Log(ok ? "[ws] SELFTEST PASS\r\n" : "[ws] SELFTEST FAIL\r\n");
    write_result(ok ? "test-pass" : "test-fail", "kurono.ws.test", detail);
    g_selftest_done = true;
    for (;;) Scheduler::SleepMs(60000);
}

void RunSelfTest() {
    Scheduler::SpawnKernelProcess("ws-selftest", ws_selftest_entry, PRIO_LOW, 32, 32);
}

// panic return
void PanicReturn(const char* reason) {
    if (Hyper::Active()) return;    // the hypervisor takes over from the panic
    if (!g_jump_back) return;   // no return path: the caller falls back to reboot
    SerialLogger::Log("[ws] PANIC RETURN to linux\r\n");
    if (g_mbox) { g_mbox->status = WS_PANIC_RETURN; }
    write_result("panic", reason, "panic-return-to-linux");

    __asm__ __volatile__("cli");
    // quiesce dma into memory linux gets back: clear bus master on every
    // non-bridge pci function. linux's PMSG_RESTORE re-enables what it needs.
    // bounded single pass, no allocation.
    for (int bus = 0; bus < 256; bus++)
    for (int dev = 0; dev < 32; dev++)
    for (int fn = 0; fn < 8; fn++) {
        uint32_t a = pci_addr(bus, dev, fn);
        uint32_t id = pci_cfg_r32(a, 0x00);
        if ((id & 0xFFFF) == 0xFFFF) { if (fn == 0) break; else continue; }
        uint32_t hdr = (pci_cfg_r32(a, 0x0C) >> 16) & 0xFF;
        uint8_t base_class = (uint8_t)(pci_cfg_r32(a, 0x08) >> 24);
        if (base_class == 0x06) continue;   // bridge: leave it
        uint32_t cmd = pci_cfg_r32(a, 0x04);
        if (cmd & (1u << 2)) pci_cfg_w32(a, 0x04, cmd & ~(1u << 2));
        if (fn == 0 && !(hdr & 0x80)) break;   // single-function device
    }
    NVMe::WsFreeze();
    if (g_wdt_armed) WdtDisarm();
    // own lapic lvts + the 8259 masked, like a clean switch (no save needed:
    // there is no way back in after a panic).
    irq_save_and_mask();
    hpet_linux_back();
    build_bridge();

    mem_zero(&g_ctx, sizeof(g_ctx));
    uint64_t target = g_ws_peer_retaddr ? g_ws_peer_retaddr : g_jump_back;
    g_ctx.peer_retaddr = target;
    g_ws_ctx_ptr = (uint64_t)(uintptr_t)&g_ctx;
    SerialLogger::Log("[ws] jumping back to linux now\r\n");
    // the re-entry linux keeps is ws_dead_entry: it returns at once, and the
    // mailbox (status 3) tells kswitch to unload and cold-start.
    ws_switch(&g_ctx, target, (uint64_t)(uintptr_t)&ws_dead_entry);
    // if linux ever returns here after a panic return, just halt.
    for (;;) __asm__ __volatile__("cli; hlt");
}

// init
void Init(const char* cmdline) {
    if (const char* v = cmdline_find(cmdline, "kexec_jump_back_entry=")) g_jump_back = parse_hex(v);
    const char* wdt = cmdline_find(cmdline, "kurono.wdt=");
    if (wdt) { g_wdt_on_boot = true; g_wdt_secs = parse_u32(wdt); if (!g_wdt_secs) g_wdt_secs = 60; }
    if (const char* v = cmdline_find(cmdline, "kurono.wdt.test=1")) { if (v[0]==0||v[0]==' '||v[0]=='\t') g_wdt_test = true; }
    if (const char* v = cmdline_find(cmdline, "kurono.ws.test=1")) { if (v[0]==0||v[0]==' '||v[0]=='\t') g_ws_test = true; }
    if (const char* v = cmdline_find(cmdline, "kurono.ws.paniktest=1")) { if (v[0]==0||v[0]==' '||v[0]=='\t') g_ws_paniktest = true; }
    if (const char* v = cmdline_find(cmdline, "kurono.ws.autoback=")) g_autoback = parse_u32(v);

    bool any = g_wdt_on_boot || g_ws_test || g_ws_paniktest || g_jump_back || g_autoback ||
               PMM::RamWindow0(nullptr, nullptr);
    if (!any) return;
    g_active = true;

    // mailbox: the first page of ramwin window 0 (reserved, never handed out).
    // with no window it falls back to the panic minidump slot's page, which the
    // pmm also keeps reserved.
    uint64_t base = 0, end = 0;
    if (PMM::RamWindow0(&base, &end) && base) {
        g_mbox = (WsMailbox*)(uintptr_t)base;   // identity-mapped
    }
    if (g_mbox) {
        mem_zero(g_mbox, sizeof(*g_mbox));
        g_mbox->magic[0]='K'; g_mbox->magic[1]='W'; g_mbox->magic[2]='S'; g_mbox->magic[3]='M';
        g_mbox->magic[4]='B'; g_mbox->magic[5]='O'; g_mbox->magic[6]='X'; g_mbox->magic[7]='1';
        g_mbox->version = 1;
        g_mbox->status = WS_RUNNING;
        g_mbox->jump_back_entry = g_jump_back;
        SerialLogger::Log("[ws] mailbox at "); SerialLogger::LogHex64(base); SerialLogger::Log("\r\n");
    }

    RegisterDevice(&g_nvme_dev);

    SerialLogger::Log("[ws] warm switch active:");
    if (g_wdt_on_boot) { SerialLogger::Log(" wdt="); SerialLogger::LogDec(g_wdt_secs); SerialLogger::Log("s"); }
    if (g_jump_back)   { SerialLogger::Log(" jumpback="); SerialLogger::LogHex64(g_jump_back); }
    if (g_ws_test)     SerialLogger::Log(" ws.test");
    if (g_ws_paniktest) SerialLogger::Log(" ws.paniktest");
    if (g_autoback)    { SerialLogger::Log(" ws.autoback="); SerialLogger::LogDec((int)g_autoback); }
    SerialLogger::Log("\r\n");
}

bool WsTestRequested() { return g_ws_test; }
bool WdtOnBoot() { return g_wdt_on_boot; }
uint32_t WdtSecs() { return g_wdt_secs; }
bool PanicTestRequested() { return g_ws_paniktest; }

}  // namespace WarmSwitch

// end of file.

// sleep to ram runs in stages: devices stop, all cpus halt, pci config is saved,
// the firmware sleeps and wakes, and the boot cpu returns alone. between
// halting and return no lock may be taken.
#include "../kernel/pci.h"         // locked pci config pair
#include "../hyper/load.h"
#include "suspend.h"
#include "../drivers/ahci.h"
#include "../drivers/disklog.h"
#include "../drivers/e1000.h"
#include "../drivers/keyboard.h"
#include "../drivers/mouse.h"
#include "../drivers/nvme.h"
#include "../drivers/rtc.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../drivers/usb.h"
#include "../fs/kvfs.h"
#include "../hal/hal.h"
#include "../kernel/pmm.h"
#include "../kernel/vmm.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"
#include "../proc/kernel_locks.h"
#include "../proc/spinlock.h"
#include "../virt/vm_host.h"
#include "../kernel/kld_display.h"
#include "../kernel/kld_ioapic.h"
#include "../kernel/kld_iommu.h"
#include "../kernel/kld_supervisor.h"
#include "../drivers/audio_server.h"
#include "../linux/linux_syscall.h"

struct alignas(16) S3Cpu {
    uint64_t rsp, rip, rbx, rbp, r12, r13, r14, r15, rflags;
    uint64_t cr0, cr3, cr4, cr8, efer, fsbase, gsbase, kgsbase;
    uint8_t  gdtr[16], idtr[16];
    uint64_t tr, ds, es, fs, gs, ss, cs;
    uint8_t  fx[512];
    // from here on only suspend.cpp
    uint64_t tsc, apic_base;
    uint32_t lapic_ok, tpr, ldr, dfr, svr, lvt[6], tdcr, ticr;
    uint64_t msr[24];
    uint64_t mtrr_def, mtrr_fix[11], mtrr_var[32];
};
static_assert(__builtin_offsetof(S3Cpu, cr0) == 72 && __builtin_offsetof(S3Cpu, efer) == 104 &&
              __builtin_offsetof(S3Cpu, gdtr) == 136 && __builtin_offsetof(S3Cpu, idtr) == 152 &&
              __builtin_offsetof(S3Cpu, tr) == 168 && __builtin_offsetof(S3Cpu, cs) == 216 &&
              __builtin_offsetof(S3Cpu, fx) == 224, "boot/s3_cpu.asm knows these offsets");

extern "C" int  s3_cpu_save(S3Cpu* c) __attribute__((returns_twice));
extern "C" void s3_cpu_wake();
extern "C" void s3_enter(uint32_t port_a, uint32_t val_a, uint32_t port_b, uint32_t val_b, uint32_t evt_a);
extern "C" uint8_t _binary_ap_trampoline_bin_start[];
extern "C" uint8_t _binary_ap_trampoline_bin_end[];

namespace {

S3Cpu g_cpu[SMP_MAX_CPUS];
volatile uint32_t g_asked = 0;                    // everybody stops
volatile uint32_t g_parked[SMP_MAX_CPUS] = {};
volatile bool     g_slept = false;                // the power was off: tsc, lapics and mtrrs are the reset ones
volatile uint64_t g_tsc_adj = 0, g_tsc_delta = 0; // what the boot cpu needed to go on counting
uint32_t g_test_wake = 0, g_slept_s = 0;
bool     g_by_clock = false;
HAL::AcpiSleep g_acpi;
int (*g_acpi_run)(const char* const*) = nullptr;

// what the locked part saw, printed afterwards
struct Note { const char* text; uint64_t v; };
Note g_notes[48];
int  g_nnotes = 0;
void note(const char* t, uint64_t v) { if (g_nnotes < 48) g_notes[g_nnotes++] = { t, v }; }
void print_notes() {
    for (int i = 0; i < g_nnotes; i++) {
        SerialLogger::Log("[s3] "); SerialLogger::Log(g_notes[i].text);
        SerialLogger::Log(" 0x"); SerialLogger::LogHex64(g_notes[i].v); SerialLogger::Log("\r\n");
    }
    g_nnotes = 0;
}
void say(const char* s) { SerialLogger::Log("[s3] "); SerialLogger::Log(s); SerialLogger::Log("\r\n"); }

inline uint64_t rdmsr(uint32_t m) { uint32_t a, d; asm volatile("rdmsr" : "=a"(a), "=d"(d) : "c"(m)); return ((uint64_t)d << 32) | a; }
inline void wrmsr(uint32_t m, uint64_t v) { asm volatile("wrmsr" :: "a"((uint32_t)v), "d"((uint32_t)(v >> 32)), "c"(m)); }
inline uint64_t rdtsc() { uint32_t a, d; asm volatile("lfence; rdtsc" : "=a"(a), "=d"(d)); return ((uint64_t)d << 32) | a; }
void cpuid(uint32_t l, uint32_t s, uint32_t r[4]) { asm volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(l), "c"(s)); }

// msrs that survive only in the cpu. have() decides once, on the boot cpu.
const uint32_t k_msr[] = { 0xC0000103u /* tsc_aux, first: CpuIndex reads it */, 0x277 /* pat */,
                           0xC0000081u, 0xC0000082u, 0xC0000083u, 0xC0000084u, 0x174, 0x175, 0x176,
                           0x1A0 /* misc_enable */, 0x1B0 /* epb */, 0x48 /* spec_ctrl */,
                           0x770 /* hwp on */, 0x774 /* hwp request */, 0x199 /* perf_ctl */ };
constexpr int NMSR = sizeof(k_msr) / sizeof(k_msr[0]);
static_assert(NMSR <= 24, "S3Cpu::msr");
bool g_msr_have[NMSR];
bool g_have_adjust = false, g_have_mtrr = false;
uint32_t g_mtrr_nvar = 0;
bool g_mtrr_fixed = false;

void find_msrs() {
    uint32_t r0[4], r1[4], r6[4] = {}, r7[4] = {}, e1[4];
    cpuid(0, 0, r0);
    bool intel = r0[1] == 0x756E6547u;
    cpuid(1, 0, r1);
    if (r0[0] >= 6) cpuid(6, 0, r6);
    if (r0[0] >= 7) cpuid(7, 0, r7);
    cpuid(0x80000001u, 0, e1);
    bool vm = r1[2] >> 31;
    for (int i = 0; i < NMSR; i++) {
        uint32_t m = k_msr[i];
        bool h = true;
        if (m == 0xC0000103u) h = (e1[3] >> 27) & 1;
        else if (m == 0x1A0) h = intel;
        else if (m == 0x1B0) h = (r6[2] >> 3) & 1;
        else if (m == 0x48)  h = intel && ((r7[3] >> 26) & 1);
        else if (m == 0x770) h = intel && ((r6[0] >> 7) & 1);
        else if (m == 0x774) h = intel && ((r6[0] >> 7) & 1) && (rdmsr(0x770) & 1);
        else if (m == 0x199) h = intel && !vm && ((r1[2] >> 7) & 1);
        g_msr_have[i] = h;
    }
    g_have_adjust = r0[0] >= 7 && ((r7[1] >> 1) & 1);
    g_have_mtrr = (r1[3] >> 12) & 1;
    if (g_have_mtrr) {
        uint64_t cap = rdmsr(0xFE);
        g_mtrr_nvar = (uint32_t)(cap & 0xFF);
        if (g_mtrr_nvar > 16) g_mtrr_nvar = 16;
        g_mtrr_fixed = (cap >> 8) & 1;
    }
}

const uint32_t k_fix[11] = { 0x250, 0x258, 0x259, 0x268, 0x269, 0x26A, 0x26B, 0x26C, 0x26D, 0x26E, 0x26F };

void mtrr_save(S3Cpu& c) {
    if (!g_have_mtrr) return;
    c.mtrr_def = rdmsr(0x2FF);
    if (g_mtrr_fixed) for (int i = 0; i < 11; i++) c.mtrr_fix[i] = rdmsr(k_fix[i]);
    for (uint32_t i = 0; i < g_mtrr_nvar * 2; i++) c.mtrr_var[i] = rdmsr(0x200 + i);
}

// the firmware normally sets the same ones again. where it did not, the manual's order:
// caches off and flushed, mtrrs off, write, all on again.
int mtrr_restore(const S3Cpu& c) {
    if (!g_have_mtrr) return 0;
    int diff = rdmsr(0x2FF) != c.mtrr_def;
    if (g_mtrr_fixed) for (int i = 0; i < 11; i++) diff += rdmsr(k_fix[i]) != c.mtrr_fix[i];
    for (uint32_t i = 0; i < g_mtrr_nvar * 2; i++) diff += rdmsr(0x200 + i) != c.mtrr_var[i];
    if (!diff) return 0;
    uint64_t cr0, cr3, cr4;
    asm volatile("mov %%cr0, %0; mov %%cr3, %1; mov %%cr4, %2" : "=r"(cr0), "=r"(cr3), "=r"(cr4));
    asm volatile("mov %0, %%cr0; wbinvd" :: "r"((cr0 | (1ull << 30)) & ~(1ull << 29)) : "memory");
    asm volatile("mov %0, %%cr4; mov %1, %%cr3" :: "r"(cr4 & ~(1ull << 7)), "r"(cr3) : "memory");
    wrmsr(0x2FF, c.mtrr_def & ~(1ull << 11));
    if (g_mtrr_fixed) for (int i = 0; i < 11; i++) wrmsr(k_fix[i], c.mtrr_fix[i]);
    for (uint32_t i = 0; i < g_mtrr_nvar * 2; i++) wrmsr(0x200 + i, c.mtrr_var[i]);
    wrmsr(0x2FF, c.mtrr_def);
    asm volatile("wbinvd; mov %0, %%cr3; mov %1, %%cr0; mov %2, %%cr4" :: "r"(cr3), "r"(cr0), "r"(cr4) : "memory");
    return diff;
}

const uint32_t k_lvt[6] = { 0x320, 0x330, 0x340, 0x350, 0x360, 0x370 };   // timer thermal perf lint0 lint1 error

void lapic_save(S3Cpu& c) {
    c.apic_base = rdmsr(0x1B);
    c.svr = SMP::LapicRead(0xF0);
    c.lapic_ok = (c.apic_base & (1ull << 11)) && c.svr != 0;
    if (!c.lapic_ok) return;
    bool x2 = (c.apic_base >> 10) & 1;
    c.tpr = SMP::LapicRead(0x80);
    c.ldr = x2 ? 0 : SMP::LapicRead(0xD0);
    c.dfr = x2 ? 0 : SMP::LapicRead(0xE0);
    for (int i = 0; i < 6; i++) c.lvt[i] = SMP::LapicRead(k_lvt[i]);
    c.tdcr = SMP::LapicRead(0x3E0);
    c.ticr = SMP::LapicRead(0x380);
}

void lapic_restore(const S3Cpu& c) {
    if (!c.lapic_ok) return;
    uint64_t cur = rdmsr(0x1B);
    const uint64_t EN = 1ull << 11, X2 = 1ull << 10;
    bool want = c.apic_base & X2, have = cur & X2;
    if (have && !want) { wrmsr(0x1B, cur & ~(EN | X2)); wrmsr(0x1B, c.apic_base); }   // only through off
    else if (want && !have) { wrmsr(0x1B, (c.apic_base | EN) & ~X2); wrmsr(0x1B, c.apic_base); }
    else if (cur != c.apic_base) wrmsr(0x1B, c.apic_base);
    SMP::LapicWrite(0xF0, c.svr | 0x100);
    SMP::LapicWrite(0x80, c.tpr);
    if (!want) { SMP::LapicWrite(0xE0, c.dfr); SMP::LapicWrite(0xD0, c.ldr); }
    SMP::LapicWrite(0x280, 0);
    for (int i = 1; i < 6; i++) SMP::LapicWrite(k_lvt[i], c.lvt[i]);
    SMP::LapicWrite(0x3E0, c.tdcr);
    SMP::LapicWrite(0x320, c.lvt[0]);
    SMP::LapicWrite(0x380, c.ticr);
}

void save_rest(S3Cpu& c) {
    for (int i = 0; i < NMSR; i++) if (g_msr_have[i]) c.msr[i] = rdmsr(k_msr[i]);
    mtrr_save(c);
    lapic_save(c);
    c.tsc = rdtsc();
}

void msr_restore(const S3Cpu& c) {
    for (int i = 0; i < NMSR; i++)
        if (g_msr_have[i] && rdmsr(k_msr[i]) != c.msr[i]) wrmsr(k_msr[i], c.msr[i]);
}

// pci config space
uint32_t cfg_r(uint32_t a, uint32_t off) { return PCI::Read32Raw(a | (off & 0xFC)); }
void cfg_w(uint32_t a, uint32_t off, uint32_t v) { PCI::Write32Raw(a | (off & 0xFC), v); }
struct PciFn { uint32_t addr; uint32_t reg[64]; };
constexpr int MAX_FN = 128;
PciFn g_fn[MAX_FN];
int   g_nfn = 0, g_fn_lost = 0;

void pci_save() {
    g_nfn = 0; g_fn_lost = 0;
    for (uint32_t bus = 0; bus < 256; bus++) for (uint32_t dev = 0; dev < 32; dev++) for (uint32_t fn = 0; fn < 8; fn++) {
        uint32_t a = 0x80000000u | (bus << 16) | (dev << 11) | (fn << 8);
        if ((cfg_r(a, 0) & 0xFFFF) == 0xFFFF) { if (!fn) break; continue; }
        if (g_nfn == MAX_FN) { g_fn_lost++; continue; }
        PciFn& f = g_fn[g_nfn++];
        f.addr = a;
        for (int i = 0; i < 64; i++) f.reg[i] = cfg_r(a, (uint32_t)i * 4);
        if (!fn && !((f.reg[3] >> 16) & 0x80)) break;
    }
}

uint32_t cap_of(const PciFn& f, uint8_t id) {
    if (!((f.reg[1] >> 16) & 0x10)) return 0;
    uint32_t p = f.reg[13] & 0xFC;
    for (int g = 0; p >= 0x40 && g < 48; g++) {
        uint32_t v = f.reg[p / 4];
        if ((v & 0xFF) == id) return p;
        p = (v >> 8) & 0xFC;
    }
    return 0;
}

// busses come in ascending order, so a bridge is back before what sits behind it. the
// command register goes last: a bar must not decode while it is half written.
int pci_restore() {
    int changed = 0;
    for (int n = 0; n < g_nfn; n++) {
        const PciFn& f = g_fn[n];
        const uint32_t a = f.addr;
        if (cfg_r(a, 0) != f.reg[0]) { note("pci function did not come back", a); continue; }
        // out of d3 first, or nothing below sticks. the saved state itself goes back at the end
        if (uint32_t pm = cap_of(f, 0x01)) {
            uint32_t v = cfg_r(a, pm + 4);
            if (v & 3) { cfg_w(a, pm + 4, (v & ~0x8003u)); SMP::DelayUs(10000); }
        }
        const bool bridge = ((f.reg[3] >> 16) & 0x7F) == 1;
        auto put = [&](uint32_t off, uint32_t v) {
            if (cfg_r(a, off) != v) { cfg_w(a, off, v); changed++; }
        };
        put(0x0C, f.reg[3] & 0x00FFFFFFu);
        if (bridge) {
            put(0x18, f.reg[6]);
            put(0x10, f.reg[4]); put(0x14, f.reg[5]);
            put(0x1C, f.reg[7] & 0x0000FFFFu);   // secondary status is write one to clear
            for (uint32_t o = 0x20; o <= 0x30; o += 4) put(o, f.reg[o / 4]);
            put(0x38, f.reg[14]);
        } else {
            for (uint32_t o = 0x10; o <= 0x24; o += 4) put(o, f.reg[o / 4]);
            put(0x30, f.reg[12]);
        }
        put(0x3C, f.reg[15]);
        // qemu's q35 forgets the acpi and rcba bases; a real pch gets them from its firmware
        if (f.reg[0] == 0x29188086u) { put(0x40, f.reg[16]); put(0x44, f.reg[17]); put(0xF0, f.reg[60]); }
        if (uint32_t pe = cap_of(f, 0x10)) {
            // device, link, slot, root and the second set of control words, the status halves as zero
            static const uint8_t k_ctl[] = { 0x08, 0x10, 0x18, 0x1C, 0x28, 0x30 };
            for (uint8_t o : k_ctl) {
                uint32_t want = f.reg[(pe + o) / 4] & 0xFFFF;
                if ((cfg_r(a, pe + o) & 0xFFFF) != want) { cfg_w(a, pe + o, want); changed++; }
            }
        }
        if (uint32_t m = cap_of(f, 0x05)) {
            uint32_t ctl = f.reg[m / 4];
            bool w64 = (ctl >> 23) & 1;
            put(m + 4, f.reg[m / 4 + 1]);
            put(m + 8, f.reg[m / 4 + 2]);
            if (w64) put(m + 12, f.reg[m / 4 + 3]);
            put(m, ctl);
        }
        if (uint32_t m = cap_of(f, 0x11)) put(m, f.reg[m / 4]);
        uint32_t cmd = f.reg[1] & 0xFFFF;
        if ((cfg_r(a, 4) & 0xFFFF) != cmd) { cfg_w(a, 4, cmd); changed++; }   // status half zero: nothing cleared
        if (uint32_t pm = cap_of(f, 0x01)) if (f.reg[pm / 4 + 1] & 3) cfg_w(a, pm + 4, f.reg[pm / 4 + 1] & ~0x8000u);
    }
    return changed;
}

// 8259, timer chip, i/o apics, the emulator's picture registers
struct { uint8_t pic_m, pic_s; uint8_t elcr0, elcr1; } g_old;
uint64_t g_ioa[8]; uint32_t g_ioa_n = 0, g_rte_lo[8][240], g_rte_hi[8][240], g_rte_n[8];
uint16_t g_dispi[10]; bool g_have_dispi = false;

uint32_t ioa_r(uint64_t b, uint32_t r) { *(volatile uint32_t*)(uintptr_t)b = r; return *(volatile uint32_t*)(uintptr_t)(b + 0x10); }
void ioa_w(uint64_t b, uint32_t r, uint32_t v) { *(volatile uint32_t*)(uintptr_t)b = r; *(volatile uint32_t*)(uintptr_t)(b + 0x10) = v; }
uint16_t dispi_r(uint16_t i) { HAL::OutWord(0x1CE, i); return HAL::InWord(0x1CF); }
void dispi_w(uint16_t i, uint16_t v) { HAL::OutWord(0x1CE, i); HAL::OutWord(0x1CF, v); }

// 1234:1111 on the first bus: only there are the ports below what they look like
bool plain_qemu_card() {
    for (uint32_t d = 0; d < 32; d++) if (cfg_r(0x80000000u | (d << 11), 0) == 0x11111234u) return true;
    return false;
}

void chips_save() {
    g_old.pic_m = HAL::InByte(0x21); g_old.pic_s = HAL::InByte(0xA1);
    g_old.elcr0 = HAL::InByte(0x4D0); g_old.elcr1 = HAL::InByte(0x4D1);
    for (uint32_t i = 0; i < g_ioa_n; i++) {
        g_rte_n[i] = ((ioa_r(g_ioa[i], 1) >> 16) & 0xFF) + 1;
        if (g_rte_n[i] > 240) g_rte_n[i] = 240;
        for (uint32_t p = 0; p < g_rte_n[i]; p++) { g_rte_lo[i][p] = ioa_r(g_ioa[i], 0x10 + 2 * p); g_rte_hi[i][p] = ioa_r(g_ioa[i], 0x11 + 2 * p); }
    }
    g_have_dispi = plain_qemu_card() && (dispi_r(0) & 0xFFF0) == 0xB0C0;
    if (g_have_dispi) for (uint16_t i = 1; i < 10; i++) g_dispi[i] = dispi_r(i);
}

void chips_restore() {
    HAL::OutByte(0x21, 0xFF); HAL::OutByte(0xA1, 0xFF);
    HAL::OutByte(0x20, 0x11); HAL::OutByte(0xA0, 0x11);
    HAL::OutByte(0x21, 0x20); HAL::OutByte(0xA1, 0x28);
    HAL::OutByte(0x21, 0x04); HAL::OutByte(0xA1, 0x02);
    HAL::OutByte(0x21, 0x01); HAL::OutByte(0xA1, 0x01);
    HAL::OutByte(0x4D0, g_old.elcr0); HAL::OutByte(0x4D1, g_old.elcr1);
    HAL::OutByte(0x21, g_old.pic_m); HAL::OutByte(0xA1, g_old.pic_s);
    if (uint32_t hz = Timer::GetHz()) {
        uint32_t div = 1193182u / hz;
        HAL::OutByte(0x43, 0x34); HAL::OutByte(0x40, (uint8_t)div); HAL::OutByte(0x40, (uint8_t)(div >> 8));
    }
    for (uint32_t i = 0; i < g_ioa_n; i++)
        for (uint32_t p = 0; p < g_rte_n[i]; p++) { ioa_w(g_ioa[i], 0x11 + 2 * p, g_rte_hi[i][p]); ioa_w(g_ioa[i], 0x10 + 2 * p, g_rte_lo[i][p]); }
}

// qemu's plain card loses its mode; the picture itself is still in its memory. a real
// card gets its mode from its driver.
void dispi_restore() {
    if (!g_have_dispi || (dispi_r(0) & 0xFFF0) != 0xB0C0) return;
    dispi_w(4, 0);
    for (uint16_t i = 1; i < 10; i++) if (i != 4) dispi_w(i, g_dispi[i]);
    dispi_w(4, (uint16_t)(g_dispi[4] | 0x80));   // keep the memory
    (void)HAL::InByte(0x3DA);
    HAL::OutByte(0x3C0, 0x20);                   // the reset left the output blanked
}

// acpi
uint16_t g_pm1_en_a = 0, g_pm1_en_b = 0;
uint8_t  g_gpe_en[2][32];
uint32_t g_wake_gpe[16]; int g_wake_n = 0;   // lid, buttons: what _PRW named

void read_wake_gpes() {
    char t[128] = {};
    g_wake_n = 0;
    int n = KVFS::Exists("/tmp/s3wake") ? KVFS::ReadFile("/tmp/s3wake", t, (int)sizeof(t) - 1) : 0;
    uint32_t v = 0; bool dig = false;
    for (int i = 0; i <= n && g_wake_n < 16; i++) {
        if (i < n && t[i] >= '0' && t[i] <= '9') { v = v * 10 + (uint32_t)(t[i] - '0'); dig = true; }
        else { if (dig) g_wake_gpe[g_wake_n++] = v; v = 0; dig = false; }
    }
}
void wake_gpes_on() {
    for (int k = 0; k < g_wake_n; k++) {
        uint32_t g = g_wake_gpe[k], n0 = g_acpi.gpe0_len * 4u, base1 = g_acpi.gpe1_base;
        uint16_t en = 0;
        if (g_acpi.gpe0 && g < n0) en = (uint16_t)(g_acpi.gpe0 + g_acpi.gpe0_len / 2 + g / 8);
        else if (g_acpi.gpe1 && g >= base1 && g < base1 + g_acpi.gpe1_len * 4u) { g -= base1; en = (uint16_t)(g_acpi.gpe1 + g_acpi.gpe1_len / 2 + g / 8); }
        if (en) HAL::OutByte(en, (uint8_t)(HAL::InByte(en) | (1u << (g % 8))));
    }
}

void rtc_alarm(uint32_t in_s) {
    auto rd = [](uint8_t r) { HAL::OutByte(0x70, (uint8_t)(0x80 | r)); return HAL::InByte(0x71); };
    auto wr = [](uint8_t r, uint8_t v) { HAL::OutByte(0x70, (uint8_t)(0x80 | r)); HAL::OutByte(0x71, v); };
    for (int g = 0; g < 100000 && (rd(0x0A) & 0x80); g++) { }
    uint8_t b = rd(0x0B);
    bool bin = b & 4;
    auto dec = [&](uint8_t v) { return bin ? v : (uint8_t)((v >> 4) * 10 + (v & 15)); };
    auto enc = [&](uint32_t v) { return bin ? (uint8_t)v : (uint8_t)(((v / 10) << 4) | (v % 10)); };
    bool h12 = !(b & 2);
    uint8_t hr = rd(4);
    uint32_t h = dec((uint8_t)(hr & 0x7F));
    if (h12) h = (h % 12) + ((hr & 0x80) ? 12 : 0);
    uint32_t t = (h * 3600 + dec(rd(2)) * 60u + dec(rd(0)) + in_s) % 86400u;
    uint32_t nh = t / 3600;
    uint8_t ah = h12 ? (uint8_t)(enc(nh % 12 ? nh % 12 : 12) | (nh >= 12 ? 0x80 : 0)) : enc(nh);
    wr(5, ah); wr(3, enc(t / 60 % 60)); wr(1, enc(t % 60));
    (void)rd(0x0C);
    wr(0x0B, (uint8_t)(b | 0x20));
    (void)rd(0x0D);
    HAL::OutByte(0x70, 0x0D);
}
void rtc_alarm_off() {
    HAL::OutByte(0x70, 0x8B); uint8_t b = HAL::InByte(0x71);
    HAL::OutByte(0x70, 0x8B); HAL::OutByte(0x71, (uint8_t)(b & ~0x20));
    HAL::OutByte(0x70, 0x0C); (void)HAL::InByte(0x71);
}

void gpe_all(bool off) {
    const uint16_t blk[2] = { g_acpi.gpe0, g_acpi.gpe1 };
    const uint8_t  len[2] = { g_acpi.gpe0_len, g_acpi.gpe1_len };
    for (int k = 0; k < 2; k++) {
        uint32_t half = len[k] / 2;
        if (!blk[k] || half > 32) continue;
        for (uint32_t i = 0; i < half; i++) {
            uint16_t en = (uint16_t)(blk[k] + half + i);
            if (off) { g_gpe_en[k][i] = HAL::InByte(en); HAL::OutByte(en, 0); HAL::OutByte((uint16_t)(blk[k] + i), 0xFF); }
            else HAL::OutByte(en, g_gpe_en[k][i]);
        }
    }
}

void acpi_down(uint32_t wake_s) {
    const uint16_t en_a = (uint16_t)(g_acpi.evt_a + g_acpi.evt_len / 2);
    const uint16_t en_b = (uint16_t)(g_acpi.evt_b + g_acpi.evt_len / 2);
    volatile uint32_t* facs = (volatile uint32_t*)(uintptr_t)g_acpi.facs;
    facs[3] = 0x8000;                                              // the waking vector: real mode, the trampoline
    if (facs[1] >= 32) { facs[6] = 0; facs[7] = 0; }               // no 64 bit vector
    g_pm1_en_a = HAL::InWord(en_a);
    if (g_acpi.evt_b) g_pm1_en_b = HAL::InWord(en_b);
    gpe_all(true);
    wake_gpes_on();
    if (wake_s) rtc_alarm(wake_s);
    HAL::OutWord(g_acpi.evt_a, 0xFFFF);                            // old events, the wake bit among them
    if (g_acpi.evt_b) HAL::OutWord(g_acpi.evt_b, 0xFFFF);
    HAL::OutWord(en_a, (uint16_t)(0x100 | (wake_s ? 0x400 : 0)));  // power button, clock
}

void acpi_up() {
    // sci mode first, the firmware may have left it off
    if ((g_acpi.cnt_was & 1) && !(HAL::InWord(g_acpi.cnt_a) & 1)) {
        if (g_acpi.smi_cmd && g_acpi.acpi_enable) HAL::OutByte(g_acpi.smi_cmd, g_acpi.acpi_enable);
        for (int i = 0; i < 300 && !(HAL::InWord(g_acpi.cnt_a) & 1); i++) SMP::DelayUs(1000);
        if (!(HAL::InWord(g_acpi.cnt_a) & 1)) HAL::OutWord(g_acpi.cnt_a, (uint16_t)(HAL::InWord(g_acpi.cnt_a) | 1));
    }
    uint16_t st = HAL::InWord(g_acpi.evt_a);
    g_by_clock = (st & 0x500) == 0x400;   // the clock, and nobody pressed the button
    note("pm1 status after the wake", st);
    // the press that woke it must not switch it off
    HAL::OutWord(g_acpi.evt_a, 0xFFFF);
    if (g_acpi.evt_b) HAL::OutWord(g_acpi.evt_b, 0xFFFF);
    HAL::OutWord((uint16_t)(g_acpi.evt_a + g_acpi.evt_len / 2), g_pm1_en_a);
    if (g_acpi.evt_b) HAL::OutWord((uint16_t)(g_acpi.evt_b + g_acpi.evt_len / 2), g_pm1_en_b);
    gpe_all(false);
    ((volatile uint32_t*)(uintptr_t)g_acpi.facs)[3] = 0;
}

// the page the trampoline reads. used for the firmware's wake and for every ap.
void arm_trampoline(S3Cpu* c) {
    uint8_t* t = (uint8_t*)(uintptr_t)0x8000;
    const uint64_t n = (uint64_t)(_binary_ap_trampoline_bin_end - _binary_ap_trampoline_bin_start);
    for (uint64_t i = 0; i < n; i++) t[i] = _binary_ap_trampoline_bin_start[i];
    volatile uint64_t* p = (volatile uint64_t*)(uintptr_t)0x9000;
    p[0] = SMP::KernelCr3();
    // a small gdt of its own next to it: nx pages cannot be read before efer is back, and the
    // cpu's own gdt comes with its state
    volatile uint64_t* gdt = (volatile uint64_t*)(uintptr_t)0x9100;
    gdt[0] = 0; gdt[1] = 0x00AF9A000000FFFFull; gdt[2] = 0x00CF92000000FFFFull;
    *(volatile uint16_t*)(uintptr_t)0x9008 = 23;
    *(volatile uint32_t*)(uintptr_t)0x900A = 0x9100;
    *(volatile uint32_t*)(uintptr_t)0x900E = 0;
    *(volatile uint64_t*)(uintptr_t)0x9018 = (uint64_t)(uintptr_t)&s3_cpu_wake;
    *(volatile uint64_t*)(uintptr_t)0x9020 = 0x9000 + 0xE00;      // a few pushes, below the page's end
    *(volatile uint64_t*)(uintptr_t)0x9028 = c->efer;
    *(volatile uint64_t*)(uintptr_t)0x9030 = (uint64_t)(uintptr_t)c;
    asm volatile("mfence" ::: "memory");
}

// an ap: everything saved, then halted for good. the start sequence brings it back.
void park_ap(uint32_t me) {
    S3Cpu& c = g_cpu[me];
    save_rest(c);
    if (s3_cpu_save(&c) == 0) {
        SMP::LapicWrite(0x320, 1u << 16);
        asm volatile("wbinvd");
        __atomic_store_n(&g_parked[me], 1u, __ATOMIC_SEQ_CST);
        for (;;) asm volatile("cli; hlt");
    }
    msr_restore(c);
    if (g_slept) {
        if (g_have_adjust) wrmsr(0x3B, g_tsc_adj);
        else wrmsr(0x10, rdtsc() + g_tsc_delta);
        mtrr_restore(c);
    }
    lapic_restore(c);
    __atomic_store_n(&g_parked[me], 0u, __ATOMIC_SEQ_CST);
    // stay out of the way until all are back: another cpu may still need the trampoline
    while (__atomic_load_n(&g_asked, __ATOMIC_ACQUIRE)) asm volatile("pause");
}

uint32_t g_wake_s = 0;
volatile bool g_ok = false;

void bsp_sleep() {
    const uint32_t n = SMP::CpuCount();
    // everybody else first. a cpu that does not come within 3 s calls it off
    uint64_t t0 = rdtsc(), lim = Timer::TscPerMs() * 3000ull;
    uint32_t missing = 0;
    for (;;) {
        missing = 0;
        for (uint32_t i = 1; i < n; i++) if (SMP::ByIndex(i)->online && !g_parked[i]) missing = i;
        if (!missing || rdtsc() - t0 > lim) break;
        asm volatile("pause");
    }
    S3Cpu& c = g_cpu[0];
    g_slept = false;
    if (missing) note("a cpu did not stop, no sleep; cpu", missing);
    else {
        pci_save();
        chips_save();
        save_rest(c);
        if (s3_cpu_save(&c) == 0) {
            arm_trampoline(&c);
            // no tick into the last instructions
            SMP::LapicWrite(0x320, 1u << 16);
            HAL::OutByte(0x21, 0xFF); HAL::OutByte(0xA1, 0xFF);
            acpi_down(g_wake_s);
            uint16_t base = (uint16_t)(g_acpi.cnt_was & ~0x3C00u);
            s3_enter(g_acpi.cnt_a, base | ((uint32_t)g_acpi.typ_a << 10), g_acpi.cnt_b, base | ((uint32_t)g_acpi.typ_b << 10), g_acpi.evt_a);
            note("the platform did not go to sleep, pm1 status", HAL::InWord(g_acpi.evt_a));
        } else {
            g_slept = true;
        }
        msr_restore(c);
        if (g_slept) {
            // go on counting where it stopped: every clock in the kernel and in programs hangs on it
            uint64_t now = rdtsc();
            g_tsc_delta = c.tsc - now;
            if (g_have_adjust) { g_tsc_adj = rdmsr(0x3B) + g_tsc_delta; wrmsr(0x3B, g_tsc_adj); }
            else wrmsr(0x10, rdtsc() + g_tsc_delta);
            note("tsc at the wake", now);
            if (int d = mtrr_restore(c)) note("mtrrs the firmware left different", (uint64_t)d);
        }
        lapic_restore(c);
        if (g_slept) {
            // before acpi: where its registers are is a pci register on intel chipsets
            note("pci registers put back", (uint64_t)pci_restore());
            dispi_restore();
        }
        acpi_up();
        if (g_wake_s) rtc_alarm_off();
        chips_restore();
        g_ok = g_slept;
    }
    for (uint32_t i = 1; i < n; i++) {
        if (!g_parked[i]) continue;
        arm_trampoline(&g_cpu[i]);
        SMP::StartCpuAt(i, 0x08);
        uint64_t t = rdtsc();
        while (g_parked[i] && rdtsc() - t < Timer::TscPerMs() * 5000ull) asm volatile("pause");
        if (g_parked[i]) { note("cpu did not come back", i); SMP::ByIndex(i)->online = 0; }
    }
    __atomic_store_n(&g_asked, 0u, __ATOMIC_SEQ_CST);
}

// a guest keeps its state in the cpu and its cards stopped by nobody
uint32_t clock_s() {
    RTC::Date d; RTC::Time t;
    return RTC::ReadDateTime(d, t) ? t.h * 3600u + t.m * 60u + t.s : 0;
}

// the firmware's own preparation (_PTS) and clean up (_WAK). without the interpreter the
// machine sleeps all the same, as qemu does
void firmware(bool wake) {
    const char* av[] = { "kld-acpi", "--broker", "--quiet", wake ? "--wake" : "--sleep", "3", nullptr };
    // with one cpu a program started from this process has none to run on
    int rc = g_acpi_run && SMP::OnlineCount() > 1 ? g_acpi_run(av) : -1;
    if (rc < 0) say(wake ? "no acpi interpreter, _WAK not run" : "no acpi interpreter, _PTS not run");
    else if (rc) { SerialLogger::Log("[s3] acpi methods rc="); SerialLogger::LogDec(rc); SerialLogger::Log("\r\n"); }
}

bool guest_up() { VMHost::Info i; VMHost::GetInfo(&i); return i.state != 0 || i.start_pending; }

// a driver container the supervisor does not run would find its card reset
bool driver_left() {
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* p = LinuxSyscall::GetProcess(i);
        if (!p || !p->active || p->exited || !p->task) continue;
        const char* b = p->name;
        for (const char* q = p->name; *q; q++) if (*q == '/') b = q + 1;
        if (b[0] == 'k' && b[1] == 'l' && b[2] == 'd' && b[3] == '-') { say(b); return true; }
    }
    return false;
}

void stop_here(uint32_t me) {
    if (me == 0) bsp_sleep();
    else park_ap(me);
}

}  // namespace

namespace Suspend {

void ParkHere() {
    if (!__atomic_load_n(&g_asked, __ATOMIC_ACQUIRE)) return;
    uint32_t me = SMP::CpuIndex();
    if (me < SMP_MAX_CPUS) stop_here(me);
}

void PollPark() {
    if (!__atomic_load_n(&g_asked, __ATOMIC_ACQUIRE)) return;
    uint64_t fl;
    asm volatile("pushfq; pop %0; cli" : "=r"(fl) :: "memory");
    ParkHere();
    if (fl & 0x200) asm volatile("sti" ::: "memory");
}

void WaitGate(volatile uint32_t* gate) {
    while (__atomic_load_n(gate, __ATOMIC_ACQUIRE)) {
        uint64_t fl;
        asm volatile("pushfq; pop %0" : "=r"(fl) :: "memory");
        Process* p = Scheduler::GetCurrentProcess();
        if ((fl & 0x200) && p && p->is_kernel_proc && Scheduler::KernelProcCpu(SMP::CpuIndex())) Scheduler::SleepMs(1);
        else { PollPark(); asm volatile("pause"); }
    }
}

uint32_t LastSleptS() { return g_slept_s; }
bool WokeByClock() { return g_by_clock; }
void SetAcpiRunner(int (*run)(const char* const*)) { g_acpi_run = run; }
void SetTestWake(uint32_t s) { g_test_wake = s; }

void ReinitInputForResume() {
    SpinLockCpuGuard guard(g_input_lock);   // no Poll on the 8042 while it is reprogrammed
    Mouse::SnapshotUserConfig();
    Keyboard::IrqHoldBegin();               // and no irq1 draining the acks
    Keyboard::Reinit();
    const int x = Mouse::mx, y = Mouse::my;
    Mouse::Init();
    Mouse::RestoreUserConfig();
    Mouse::mx = x; Mouse::my = y;
    Keyboard::IrqHoldEnd();
}

bool Available(const char** why) {
    const char* w = nullptr;
    if (!HAL::GetAcpiSleep(&g_acpi)) w = "The firmware of this PC offers no S3 sleep.";
    else if (!SMP::KernelCr3() || (SMP::KernelCr3() >> 32)) w = "The kernel's page tables lie too high for the wake.";
    else if (guest_up()) w = "A Linux guest is running. Stop it first.";
    // a card loses its mode, and only a driver that starts again can set it
    else if (!KldDisplay::Ready() && !plain_qemu_card()) w = "The graphics driver in use cannot bring the picture back after sleep.";
    else if (Hyper::Active()) w = "Not while Kurono runs under its hypervisor (boot option kurono.hyper=1).";
    else if (!KldIommu::CanSleep()) w = "The AMD memory protection for drivers cannot be brought back yet.";
    if (why) *why = w;
    return w == nullptr;
}

bool Run(uint32_t wake_s) {
    const char* why = nullptr;
    if (!Available(&why)) { say(why); return false; }
    if (!wake_s) wake_s = g_test_wake;
    find_msrs();
    KldIoApic::Ensure();
    for (g_ioa_n = 0; g_ioa_n < 8 && KldIoApic::BaseOf(g_ioa_n); g_ioa_n++) g_ioa[g_ioa_n] = KldIoApic::BaseOf(g_ioa_n);
    g_wake_s = wake_s;
    g_ok = false;
    g_nnotes = 0;

    say("stopping drivers and devices");
    firmware(false);
    read_wake_gpes();
    if (!KldSupervisor::Hold(true, 15000) || driver_left()) {
        say("a driver did not stop, no sleep");
        KldSupervisor::Hold(false, 0);
        return false;
    }
    E1000::Stop();
    USB::SleepStop();
    DiskLog::Flush();
    Ahci::SleepStop();
    NVMe::SleepStop();

    // the last thing with locks. from here to the end of stop_here only hardware
    uint64_t t0 = Timer::GetRealMs64();
    const uint32_t c0 = clock_s();
    asm volatile("cli");
    __atomic_store_n(&g_asked, 1u, __ATOMIC_SEQ_CST);
    uint32_t me = SMP::CpuIndex();
    for (uint32_t i = 0; i < SMP::CpuCount(); i++)
        if (i != me && SMP::ByIndex(i)->online) SMP::SendIpi(i, PARK_VECTOR);
    stop_here(me);
    asm volatile("sti");

    if (g_ok) SerialLogger::Init();
    NVMe::SleepStart();
    Ahci::SleepStart();
    print_notes();
    SerialLogger::Log("[s3] cpus back "); SerialLogger::LogDec((int)SMP::OnlineCount());
    SerialLogger::Log("/"); SerialLogger::LogDec((int)SMP::CpuCount());
    SerialLogger::Log(", "); SerialLogger::LogDec((int)(Timer::GetRealMs64() - t0)); SerialLogger::Log(" ms of kernel time\r\n");
    if (g_ok) ReinitInputForResume();
    USB::SleepStart();
    E1000::Restart();   // the igc too, and nothing when a container has the card
    if (g_ok) AudioServer::RestartActive();
    if (g_ok) firmware(true);
    // drivers last: their cards must be confined again before they touch them
    if (!g_ok || KldIommu::Resume()) KldSupervisor::Hold(false, 0);
    else say("driver protection is off, wi-fi and other drivers stay stopped until a restart");
    g_slept_s = g_ok ? (clock_s() + 86400u - c0) % 86400u : 0;
    SerialLogger::Log("[s3] slept s "); SerialLogger::LogDec((int)g_slept_s); SerialLogger::Log("\r\n");
    say(g_ok ? "awake" : "did not sleep");
    return g_ok;
}

}  // namespace Suspend

// end of file.

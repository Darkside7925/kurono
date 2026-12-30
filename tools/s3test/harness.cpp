// s3test: the parts of the kernel suspend.cpp needs, as small as they go. every cpu runs a
// loop with its own timer interrupt; the boot cpu sleeps a few times in the middle of it and
// then checks that nothing was lost.
#include "../../src/system/suspend.h"
#include "../../src/hal/hal.h"
#include "../../src/kernel/kld_display.h"
#include "../../src/kernel/kld_ioapic.h"
#include "../../src/kernel/kld_iommu.h"
#include "../../src/kernel/kld_supervisor.h"
#include "../../src/kernel/pmm.h"
#include "../../src/drivers/ahci.h"
#include "../../src/drivers/audio_server.h"
#include "../../src/drivers/disklog.h"
#include "../../src/drivers/e1000.h"
#include "../../src/drivers/keyboard.h"
#include "../../src/drivers/mouse.h"
#include "../../src/drivers/nvme.h"
#include "../../src/drivers/rtc.h"
#include "../../src/drivers/serial.h"
#include "../../src/drivers/timer.h"
#include "../../src/drivers/usb.h"
#include "../../src/fs/kvfs.h"
#include "../../src/linux/linux_syscall.h"
#include "../../src/proc/scheduler.h"
#include "../../src/proc/smp.h"
#include "../../src/virt/vm_host.h"

typedef uint64_t u64; typedef uint32_t u32; typedef uint8_t u8;
static inline void outb(uint16_t p, u8 v) { asm volatile("outb %0,%1" :: "a"(v), "Nd"(p)); }
static inline u8 inb(uint16_t p) { u8 v; asm volatile("inb %1,%0" : "=a"(v) : "Nd"(p)); return v; }
static inline u64 rdmsr(u32 m) { u32 a, d; asm volatile("rdmsr" : "=a"(a), "=d"(d) : "c"(m)); return ((u64)d << 32) | a; }
static inline void wrmsr(u32 m, u64 v) { asm volatile("wrmsr" :: "a"((u32)v), "d"((u32)(v >> 32)), "c"(m)); }
static inline u64 rdtsc() { u32 a, d; asm volatile("lfence; rdtsc" : "=a"(a), "=d"(d)); return ((u64)d << 32) | a; }

extern "C" { extern u8 pml4[]; extern u64 gdt[]; void isr32(); void isr67(); void isr255(); void isr_bad(); void ap_first();
             extern u8 _binary_ap_trampoline_bin_start[], _binary_ap_trampoline_bin_end[]; }

// hal
void HAL::OutByte(uint16_t p, uint8_t v) { outb(p, v); }
uint8_t HAL::InByte(uint16_t p) { return inb(p); }
void HAL::OutWord(uint16_t p, uint16_t v) { asm volatile("outw %0,%1" :: "a"(v), "Nd"(p)); }
uint16_t HAL::InWord(uint16_t p) { uint16_t v; asm volatile("inw %1,%0" : "=a"(v) : "Nd"(p)); return v; }
void HAL::OutLong(uint16_t p, uint32_t v) { asm volatile("outl %0,%1" :: "a"(v), "Nd"(p)); }
uint32_t HAL::InLong(uint16_t p) { uint32_t v; asm volatile("inl %1,%0" : "=a"(v) : "Nd"(p)); return v; }
uint64_t BootAcpi::Rsdp() { return 0; }
#include "acpi_part.inc"   // cut out of hal.cpp by run.sh

void SerialLogger::Init() {}
void SerialLogger::Log(const char* s) { while (*s) outb(0x3F8, (u8)*s++); }
void SerialLogger::LogDec(int v) { char b[16]; int n = 0; if (v < 0) { outb(0x3F8, '-'); v = -v; } do b[n++] = (char)('0' + v % 10); while (v /= 10); while (n) outb(0x3F8, (u8)b[--n]); }
void SerialLogger::LogHex64(uint64_t v) { for (int i = 60; i >= 0; i -= 4) outb(0x3F8, (u8)"0123456789abcdef"[(v >> i) & 15]); }
static void log(const char* s, u64 v) { SerialLogger::Log(s); SerialLogger::LogHex64(v); SerialLogger::Log("\r\n"); }

void SerialLogger::outb(uint16_t p, uint8_t v) { ::outb(p, v); }
// clock
static u64 g_per_ms = 1;
uint32_t Timer::pit_freq = 1000;
uint64_t Timer::TscPerMs() { return g_per_ms; }
uint64_t Timer::GetRealMs64() { return rdtsc() / g_per_ms; }
void Scheduler::SleepMs(uint32_t ms) { u64 t = Timer::GetRealMs64(); while (Timer::GetRealMs64() - t < ms) asm volatile("pause"); }
static u8 cmos(u8 r) { outb(0x70, r); return inb(0x71); }
static int bcd(u8 v) { return (v >> 4) * 10 + (v & 15); }
bool RTC::ReadDateTime(Date& d, Time& t) { while (cmos(0x0A) & 0x80) {} d = {}; t.s = (u8)bcd(cmos(0)); t.m = (u8)bcd(cmos(2)); t.h = (u8)bcd(cmos(4)); return true; }

// cpus
static PerCpu g_pc[8];
static u32 g_n = 0;
static const u64 LAPIC = 0xFEE00000;
uint32_t SMP::LapicRead(uint32_t r) { return *(volatile u32*)(LAPIC + r); }
void SMP::LapicWrite(uint32_t r, uint32_t v) { *(volatile u32*)(LAPIC + r) = v; }
uint32_t SMP::CpuCount() { return g_n; }
uint32_t SMP::CpuIndex() { return LapicRead(0x20) >> 24; }
PerCpu* SMP::ByIndex(uint32_t i) { return &g_pc[i]; }
uint32_t SMP::OnlineCount() { u32 k = 0; for (u32 i = 0; i < g_n; i++) k += g_pc[i].online; return k; }
uint64_t SMP::KernelCr3() { return (u64)pml4; }
void SMP::DelayUs(uint32_t us) { u64 t = rdtsc(), n = g_per_ms * us / 1000; while (rdtsc() - t < n) asm volatile("pause"); }
static void icr(u32 dest, u32 low) { SMP::LapicWrite(0x310, dest << 24); SMP::LapicWrite(0x300, low); while (SMP::LapicRead(0x300) & (1u << 12)) asm volatile("pause"); }
void SMP::SendIpi(uint32_t i, uint8_t v) { icr(i, (1u << 14) | v); }
void SMP::StartCpuAt(uint32_t i, uint8_t v) { icr(i, 0xC500); DelayUs(10000); icr(i, 0x8500); for (int k = 0; k < 2; k++) { icr(i, 0x4600u | v); DelayUs(500); } }

// what is not here
namespace KldDisplay { bool Ready() { return false; } }
namespace AudioServer { bool RestartActive() { return true; } }
namespace KldSupervisor { bool Hold(bool, uint32_t) { return true; } }
namespace KldIommu { bool Resume() { return true; } bool CanSleep() { return true; } }
namespace KldIoApic { bool Ensure() { return true; } uint64_t BaseOf(uint32_t i) { return i ? 0 : 0xFEC00000ull; } }
namespace VMHost { void GetInfo(Info* o) { *o = {}; } }
LinuxProcess* LinuxSyscall::GetProcess(int) { return nullptr; }
void USB::SleepStop() {} void USB::SleepStart() {} void Ahci::SleepStop() {} void Ahci::SleepStart() {}
void NVMe::SleepStop() {} void NVMe::SleepStart() {} bool E1000::Stop() { return false; } bool E1000::Restart() { return false; }
bool DiskLog::Flush() { return true; } void Keyboard::Reinit() {} void Mouse::Init() {} int Mouse::mx, Mouse::my;
bool KVFS::Exists(const char*) { return false; } int KVFS::ReadFile(const char*, void*, uint32_t) { return 0; }
bool Scheduler::KernelProcCpu(uint32_t) { return true; } Process* Scheduler::GetCurrentProcess() { return nullptr; }

// interrupts
struct __attribute__((packed)) Gate { uint16_t lo, sel; u8 ist, type; uint16_t mid; u32 hi, z; };
static Gate g_idt[256];
static u8 g_tss[8][104];
static u64 g_gdt[8][8];
static volatile u64 g_ticks[8], g_loops[8], g_last[8], g_bad = 0;
extern "C" void on_irq(u64 v) {
    u32 me = SMP::CpuIndex();
    if (v == 32) g_ticks[me]++;
    if (v != 255) SMP::LapicWrite(0xB0, 0);
    if (v == Suspend::PARK_VECTOR) Suspend::ParkHere();
}
extern "C" void bad_fault(u64* f) { u64 c; asm volatile("mov %%cr2,%0" : "=r"(c)); log("[s3test] FAIL fault cpu ", SMP::CpuIndex()); for (int i = 0; i < 5; i++) log("   ", f[i]); log("  cr2 ", c); }
static void gate(int v, void (*f)()) { u64 a = (u64)f; g_idt[v] = { (uint16_t)a, 8, 0, 0x8E, (uint16_t)(a >> 16), (u32)(a >> 32), 0 }; }
static void cpu_setup(u32 me) {
    for (int i = 0; i < 3; i++) g_gdt[me][i] = gdt[i];
    u64 b = (u64)g_tss[me];
    g_gdt[me][5] = 103 | ((b & 0xFFFFFF) << 16) | (0x89ull << 40) | (((b >> 24) & 0xFF) << 56);
    g_gdt[me][6] = b >> 32;
    struct __attribute__((packed)) { uint16_t l; u64 b; } gp = { 63, (u64)g_gdt[me] }, ip = { 4095, (u64)g_idt };
    asm volatile("lgdt %0; lidt %1; ltr %w2" :: "m"(gp), "m"(ip), "r"(0x28));
    wrmsr(0xC0000101, 0x1000 + me); wrmsr(0xC0000102, 0x2000 + me); wrmsr(0xC0000100, 0x3000 + me);
    wrmsr(0xC0000082, 0x123400 + me); wrmsr(0x277, (rdmsr(0x277) & ~0xFF00ull) | 0x100);
    wrmsr(0xC0000080, rdmsr(0xC0000080) | 0x801);
    SMP::LapicWrite(0xF0, 0x1FF);
    SMP::LapicWrite(0x3E0, 3); SMP::LapicWrite(0x320, 32 | (1u << 17)); SMP::LapicWrite(0x380, 60000);
    asm volatile("sti");
}
static bool same_state(u32 me) {
    uint16_t tr; asm volatile("str %0" : "=r"(tr));
    return rdmsr(0xC0000101) == 0x1000 + me && rdmsr(0xC0000102) == 0x2000 + me && rdmsr(0xC0000100) == 0x3000 + me &&
           rdmsr(0xC0000082) == 0x123400 + me && ((rdmsr(0x277) >> 8) & 0xFF) == 1 && tr == 0x28;
}
// registers that must survive an interrupt anywhere, a sleep included
static void spin_check(u32 me) {
    double x = 1.5 + me; u64 k = 0x55AA + me;
    asm volatile("movsd %0, %%xmm9; mov %1, %%r13; mov $3000, %%ecx; 1: pause; dec %%ecx; jnz 1b; movsd %%xmm9, %0; mov %%r13, %1"
                 : "+m"(x), "+m"(k) :: "xmm9", "r13", "rcx");
    if (x != 1.5 + me || k != 0x55AA + me) __atomic_store_n(&g_bad, 100 + me, __ATOMIC_SEQ_CST);
    u64 t = rdtsc();
    if (t < g_last[me]) __atomic_store_n(&g_bad, 200 + me, __ATOMIC_SEQ_CST);
    g_last[me] = t;
    g_loops[me]++;
}
static volatile u32 g_check = 0, g_checked[8];
extern "C" [[noreturn]] void ap_main() {
    u32 me = SMP::CpuIndex();
    cpu_setup(me);
    g_pc[me].apic_id = me; g_pc[me].online = 1;
    for (;;) {
        spin_check(me);
        if (g_check != g_checked[me]) { if (!same_state(me)) g_bad = 300 + me; g_checked[me] = g_check; }
    }
}

static u32 cfg(u32 a, u32 o) { HAL::OutLong(0xCF8, a | o); return HAL::InLong(0xCFC); }
static u64 pci_sum() {
    u64 h = 14695981039346656037ull;
    for (u32 d = 0; d < 32; d++) for (u32 f = 0; f < 8; f++) {
        u32 a = 0x80000000u | (d << 11) | (f << 8);
        if ((cfg(a, 0) & 0xFFFF) == 0xFFFF) continue;
        for (u32 o = 0; o < 0x40; o += 4) { u32 v = cfg(a, o); if (o == 4) v &= 0xFFFF; h = (h ^ v) * 1099511628211ull; }
    }
    return h;
}

extern "C" void cmain() {
    for (int i = 0; i < 256; i++) gate(i, isr_bad);
    gate(32, isr32); gate(67, isr67); gate(255, isr255);
    outb(0x21, 0xFF); outb(0xA1, 0xFF);
    // tsc against the timer chip, 50 ms
    outb(0x61, (u8)((inb(0x61) & ~2) | 1)); outb(0x43, 0xB0); u32 c = 59659; outb(0x42, (u8)c); outb(0x42, (u8)(c >> 8));
    u64 t0 = rdtsc(); while (!(inb(0x61) & 0x20)) {} g_per_ms = (rdtsc() - t0) / 50;
    cpu_setup(0);
    g_pc[0].online = 1; g_n = 1;
    u64 n = (u64)(_binary_ap_trampoline_bin_end - _binary_ap_trampoline_bin_start);
    for (u32 i = 1; i < WANT; i++) {
        for (u64 k = 0; k < n; k++) ((u8*)0x8000)[k] = _binary_ap_trampoline_bin_start[k];
        volatile u64* p = (volatile u64*)0x9000;
        p[0] = (u64)pml4; for (int g = 0; g < 3; g++) ((volatile u64*)0x9100)[g] = gdt[g];
        *(volatile uint16_t*)0x9008 = 23; *(volatile u64*)0x900A = 0x9100;
        *(volatile u64*)0x9018 = (u64)&ap_first; *(volatile u64*)0x9020 = 0x20000 + i * 0x4000;
        SMP::StartCpuAt(i, 8);
        for (int w = 0; w < 1000 && !g_pc[i].online; w++) SMP::DelayUs(1000);
        g_n = i + 1;
    }
    log("[s3test] cpus ", SMP::OnlineCount());
    // a mode of its own, to see it again afterwards
    auto di = [](uint16_t i, uint16_t v) { HAL::OutWord(0x1CE, i); HAL::OutWord(0x1CF, v); };
    di(4, 0); di(1, 640); di(2, 400); di(3, 32); di(4, 0x41);
    const u64 pci = pci_sum();
    int bad = 0;
    for (int round = 1; round <= ROUNDS; round++) {
        u64 l[8], k[8];
        const char* why = nullptr;
        if (!Suspend::Available(&why)) { SerialLogger::Log(why); bad = 1; break; }
        bool ok = Suspend::Run(3);
        g_check++;
        for (u32 i = 0; i < g_n; i++) { l[i] = g_loops[i]; k[i] = g_ticks[i]; }
        for (int i = 0; i < 2000; i++) spin_check(0);
        SMP::DelayUs(200000);
        if (!ok) { log("[s3test] FAIL did not sleep ", (u64)round); bad++; }
        if (Suspend::LastSleptS() < 2 || Suspend::LastSleptS() > 30) { log("[s3test] FAIL slept ", Suspend::LastSleptS()); bad++; }
        if (!Suspend::WokeByClock()) { log("[s3test] FAIL not the clock ", 0); bad++; }
        if (!same_state(0)) { log("[s3test] FAIL boot cpu state ", 0); bad++; }
        for (u32 i = 0; i < g_n; i++) {
            if (i && (g_loops[i] == l[i] || g_checked[i] != g_check)) { log("[s3test] FAIL cpu stands still ", i); bad++; }
            if (g_ticks[i] < k[i] + 5) { log("[s3test] FAIL no timer on cpu ", i); bad++; }
        }
        if (g_bad) { log("[s3test] FAIL bad ", g_bad); bad++; }
        if (pci_sum() != pci) { log("[s3test] FAIL pci config ", (u64)round); bad++; }
        HAL::OutWord(0x1CE, 1); if (HAL::InWord(0x1CF) != 640) { log("[s3test] FAIL picture mode ", 0); bad++; }
        // the clocks of all cpus still agree
        for (u32 i = 1; i < g_n; i++) { u64 a = g_last[i], b = rdtsc(); if (a > b + g_per_ms || b - a > 100 * g_per_ms) { log("[s3test] FAIL tsc off on cpu ", i); bad++; } }
    }
    SerialLogger::Log(bad ? "[s3test] FAILED\r\n" : "[s3test] PASS\r\n");
    HAL::OutWord(0x604, 0x2000);
    for (;;) asm volatile("hlt");
}

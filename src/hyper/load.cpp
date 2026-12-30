#include "load.h"
#include "hyper.h"
#include "../kernel/pmm.h"
#include "../kernel/kimage.h"
#include "../drivers/serial.h"
#include "../proc/smp.h"
#include "../kernel/panic.h"
#include "../kernel/kld_iommu.h"
#include "../hal/hal.h"
#include "mbi.h"
// puts the hypervisor under kurono: copies hyper.bin into memory of its own, maps it
// for the moment of the launch and calls it once. it fetches the other cpus itself.

extern "C" const uint8_t _binary_hyper_bin_start[];
extern "C" const uint8_t _binary_hyper_bin_end[];

extern "C" uint8_t kernel_text_start[], kernel_text_end[], kernel_const_start[], kernel_const_end[];
extern "C" uint8_t kernel_data_start[], kernel_data_end[], kernel_boot_start[], kernel_boot_end[], kernel_boot_zero[], hyper_mbi[], _start[];   // kurono_linker.ld

// saves what a c call must keep, tells the hypervisor where this cpu goes on, and
// comes back with 0 as a guest or with the reason it stayed outside.
extern "C" int hyper_enter(const HvBoot* boot, uint64_t entry);
asm(R"(
    .text
    .globl hyper_enter
hyper_enter:
    pushfq
    cli
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsi, %rax
    leaq 1f(%rip), %rsi
    movq %rsp, %rdx
    callq *%rax
    jmp 2f
1:  xorl %eax, %eax
2:  popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    popfq
    ret
)");

// a call whose letters travel in twelve registers: r = rax, rcx, rdx, rbx, -, rbp, rsi, rdi, r8..r15
extern "C" void hyper_call_all(uint64_t* r);
asm(R"(
    .text
    .globl hyper_call_all
hyper_call_all:
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    pushq %rdi
    movq %rdi, %rax
    movq 8(%rax), %rcx
    movq 16(%rax), %rdx
    movq 24(%rax), %rbx
    movq 48(%rax), %rsi
    movq 56(%rax), %rdi
    movq 64(%rax), %r8
    movq 72(%rax), %r9
    movq 80(%rax), %r10
    movq 88(%rax), %r11
    movq 96(%rax), %r12
    movq 104(%rax), %r13
    movq 112(%rax), %r14
    movq 120(%rax), %r15
    movq (%rax), %rax
    vmcall
    xchgq %rdi, (%rsp)
    movq %rax, (%rdi)
    movq %rcx, 8(%rdi)
    movq %rdx, 16(%rdi)
    movq %rsi, 48(%rdi)
    movq %r8, 64(%rdi)
    movq %r9, 72(%rdi)
    movq %r10, 80(%rdi)
    movq %r11, 88(%rdi)
    movq %r12, 96(%rdi)
    movq %r13, 104(%rdi)
    movq %r14, 112(%rdi)
    movq %r15, 120(%rdi)
    popq %rax
    movq %rax, 56(%rdi)
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    ret
)");

extern "C" int g_hv_not_vm __attribute__((weak));   // test only: pretend this is no vm
namespace {
    HvBoot  g_boot;
    bool    g_on = false;               // the boot cpu is under it

    // taken as the very first act of kernel_main
    alignas(16) uint8_t g_clean[HV_MAX_DATA];      // the linker script checks that it all fits
    alignas(16) uint8_t g_info[HV_MAX_MBI], g_next[HV_MAX_MBI];
    uint32_t g_info_len = 0;

    uint64_t* root() {
        uint64_t cr3; asm volatile("mov %%cr3,%0" : "=r"(cr3));
        return (uint64_t*)PMM::PhysToVirt(cr3 & 0x000FFFFFFFFFF000ull);
    }
    void reload_cr3() { uint64_t v; asm volatile("mov %%cr3,%0; mov %0,%%cr3" : "=r"(v) :: "memory"); }

    bool token(const char* s, const char* t) {
        if (!s) return false;
        for (const char* p = s; *p; p++) {
            if (p != s && p[-1] != ' ') continue;
            uint32_t i = 0;
            while (t[i] && p[i] == t[i]) i++;
            if (!t[i] && (p[i] == 0 || p[i] == ' ')) return true;
        }
        return false;
    }
    bool starts(const char* s, const char* t) { while (*t) if (*s++ != *t++) return false; return true; }
    const char* why(int e) {
        switch (e) {
            case HVE_NO_VMX: return "this processor has no vt-x";
            case HVE_LOCKED: return "the firmware switched vt-x off";
            case HVE_CTLS:   return "the processor lacks a needed control";
            case HVE_EPT:    return "the processor has no 1 gb ept pages";
            case HVE_MEM:    return "its memory is too small";
            case HVE_VMXON:  return "vmxon failed";
            case HVE_VMCS:   return "the vmcs was refused";
            case HVE_BOOT:   return "bad hand-over";
            default:         return "vmlaunch failed";
        }
    }
    void say(const char* a, uint64_t n, const char* b) {
        SerialLogger::Log("[hyper] "); SerialLogger::Log(a); SerialLogger::LogDec((int)n); SerialLogger::Log(b); SerialLogger::Log("\r\n");
    }
}

static uint32_t g_wide = 0, g_high = 0;     // the screen of the start
void Hyper::Early(uint64_t magic, uint64_t mbi) {
    // the key for the word comes from the loader. it is taken out of there first of all, also when
    // nobody needs it: no program of kurono's ever finds it
    if (magic == 0x36D76289) {
        const uint32_t all = *(const uint32_t*)mbi;
        for (uint64_t at = 8; at + 8 <= all; ) {
            volatile uint32_t* t = (volatile uint32_t*)(mbi + at);
            const uint32_t size = t[1];
            if (!t[0] || size < 8 || size > all - at) break;
            if (t[0] == 8 && size >= 32) { g_wide = t[5]; g_high = t[6]; }
            if (t[0] == 0x4B48 && size == 16 + 32 + HV_REC_BYTES) {
                g_boot.have = t[2];
                volatile uint8_t* b = (volatile uint8_t*)&t[4];
                for (uint32_t i = 0; i < 32; i++) { g_boot.key[i] = b[i]; b[i] = 0; }
                for (uint32_t i = 0; i < HV_REC_BYTES; i++) g_boot.rec[i] = b[32 + i];
            }
            at += (size + 7) & ~7ull;
        }
    }
    const uint64_t n = (uint64_t)(kernel_data_end - kernel_data_start);
    if (n > sizeof(g_clean) || magic != 0x36D76289) return;     // then a crash ends in a restart of the machine
    uint32_t len = *(const uint32_t*)mbi;
    if (len < 16 || len > sizeof(g_info)) return;
    // always: a kernel hot swap needs it too (src/hotswap), and 256 KB cost nothing here
    for (uint64_t i = 0; i < n; i++) g_clean[i] = kernel_data_start[i];
    for (uint32_t i = 0; i < len; i++) g_info[i] = ((const uint8_t*)mbi)[i];
    g_info_len = len;
}

namespace {
void seal_all(const char* cmdline, bool first) {
    // from here on nothing changes kurono's code, constants and interrupt table
    auto seal = [](const char* name, uint32_t what, const uint8_t* a, const uint8_t* z) {
        uint64_t pa = KernelPhysOf(a), len = ((uint64_t)(z - a) + 4095) & ~4095ull;
        bool ok = ((uint64_t)a & 4095) == 0 && Hyper::Call(HV_CALL_SEAL, what, pa, len) == 0;
        SerialLogger::Log(ok ? "[hyper] to seal: " : "[hyper] NOT sealed: "); SerialLogger::Log(name);
        SerialLogger::Log(", "); SerialLogger::LogDec((int)(len >> 10)); SerialLogger::Log(" kb\r\n");
    };
    if (!token(cmdline, "kurono.hyper.seal=0")) {
    if (first) {
    seal("code", HV_SEAL_CODE, kernel_text_start, kernel_text_end);
    seal("constants", HV_SEAL_CONST, kernel_const_start, kernel_const_end);
    seal("start code", HV_SEAL_BOOT, kernel_boot_start, kernel_boot_zero);
    }
    struct __attribute__((packed)) { uint16_t lim; uint64_t base; } idt;
    asm volatile("sidt %0" : "=m"(idt));
    if (idt.lim == 4095) seal("interrupt table", HV_SEAL_IDT, (const uint8_t*)idt.base, (const uint8_t*)idt.base + 4096);
    else SerialLogger::Log("[hyper] NOT sealed: interrupt table, there is none yet\r\n");
    }
    SerialLogger::Log(Hyper::Call(HV_CALL_SEAL, HV_SEAL_CLOSE) == 0 ? "[hyper] sealed\r\n" : "[hyper] WARNING the seals did not all hold\r\n");
}

void say_dma() {
    uint32_t n = Hyper::DmaUnits();
    if (n) { KldIommu::UseHypervisor(); say("devices are kept out as well, vt-d units owned: ", n, ""); }
    else SerialLogger::Log("[hyper] WARNING: no vt-d here, a device can still write into its memory\r\n");
}

// started again by the hypervisor: it is there already, and so are its seals except the
// interrupt table's
void came_back(const char* cmdline) {
    g_on = true;
    char text[241];
    for (uint32_t i = 0; i < 30; i++) { uint64_t v = Hyper::Call(HV_CALL_WHY, i); for (int k = 0; k < 8; k++) text[i * 8 + k] = (char)(v >> (k * 8)); }
    text[240] = 0;
    static const char* const how[] = { "?", "a triple fault", "it stopped answering", "a panic", "the hypervisor stopped" };
    uint64_t kind = Hyper::Call(HV_CALL_COUNT, HV_COUNT_KIND);
    say("kurono is back without a restart of the machine, time ", Hyper::Call(HV_CALL_COUNT, HV_COUNT_BACK), "");
    SerialLogger::Log("[hyper] it died of: "); SerialLogger::Log(how[kind < 5 ? kind : 0]);
    if (text[0]) { SerialLogger::Log(": "); SerialLogger::Log(text); }
    SerialLogger::Log("\r\n");
    say_dma();
    seal_all(cmdline, false);
}
}

bool Hyper::CleanData(const uint8_t** p, uint32_t* n) {
    *p = g_clean; *n = (uint32_t)(kernel_data_end - kernel_data_start);
    return g_info_len != 0;
}
bool Hyper::StartInfo(const uint8_t** p, uint32_t* n) { *p = g_info; *n = g_info_len; return g_info_len != 0; }
static void forget_key() { for (uint32_t i = 0; i < 32; i++) *(volatile uint8_t*)&g_boot.key[i] = 0; }

bool Hyper::Active() { return g_on; }
void Hyper::CallAll(uint64_t* r) { if (g_on) hyper_call_all(r); else r[0] = HV_BAD_CALL; }
bool Hyper::Guests() { return g_on && (g_boot.vm_room || Call(HV_CALL_VM_CAP, 0x480) != HV_BAD_CALL); }   // the start info is clean again after a new start
uint64_t Hyper::OwnBytes() { return g_boot.bytes; }
uint64_t Hyper::OwnMemory() { return g_boot.phys; }

uint64_t Hyper::Call(uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t* second) {
    if (!g_on) return HV_BAD_CALL;
    asm volatile("vmcall" : "+a"(nr), "+b"(a), "+c"(b), "+d"(c) :: "memory");
    if (second) *second = c;
    return nr;
}

void Hyper::Start(const char* cmdline) {
    struct Forget { ~Forget() { forget_key(); } } at_the_end;     // whichever way out
    if (!token(cmdline, "kurono.hyper=1")) return;
    const char* back = cmdline;
    while (*back && !(back != cmdline && back[-1] == ' ' && starts(back, "kurono.hyper.back="))) back++;
    if (*back) { came_back(cmdline); return; }
    uint32_t a, b, c, d;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(c & (1u << 5))) { SerialLogger::Log("[hyper] off: this processor has no vt-x\r\n"); return; }

    uint64_t* l4 = root();
    if (l4[511]) { SerialLogger::Log("[hyper] off: its address range is taken\r\n"); return; }
    // twice the size, so that an aligned half is in there; the rest goes back
    g_boot.nunits = token(cmdline, "kurono.hyper.dma=0") ? 0 : (uint32_t)KldIommu::VtdUnits(g_boot.unit, HV_MAX_UNITS);
    g_boot.pic_room = token(cmdline, "kurono.faultscreen=0") ? 0 : HV_PIC_BYTES;
    g_boot.ask_room = token(cmdline, "kurono.hyper.ask=0") ? 0 : hv_ask_bytes(g_wide, g_high);
    g_boot.vm_room = token(cmdline, "kurono.hyper.vm=0") ? 0 : HV_VM_BYTES;
    const uint64_t bytes = HV_BYTES + (g_boot.nunits ? HV_DMA_BYTES : 0) + g_boot.pic_room + g_boot.ask_room + g_boot.vm_room;
    const uint64_t pages = bytes >> 12, extra = 512;
    uint64_t raw = PMM::AllocContiguousBelow(pages + extra, 0x100000000ull);    // the other cpus reach it from 32 bit code
    uint64_t t3 = PMM::AllocFrame(), t2 = PMM::AllocFrame();
    if (!raw || !t3 || !t2) { SerialLogger::Log("[hyper] off: no memory\r\n"); return; }
    const uint64_t phys = (raw + 0x1FFFFF) & ~0x1FFFFFull, end = raw + ((pages + extra) << 12);
    if (phys > raw) PMM::FreeContiguous(raw, (phys - raw) >> 12);
    if (phys + bytes < end) PMM::FreeContiguous(phys + bytes, (end - phys - bytes) >> 12);

    uint64_t* dst = (uint64_t*)PMM::PhysToVirt(phys);
    for (uint64_t i = 0; i < bytes / 8; i++) dst[i] = 0;
    const uint64_t n = (uint64_t)(_binary_hyper_bin_end - _binary_hyper_bin_start);
    for (uint64_t i = 0; i < n; i++) ((uint8_t*)dst)[i] = _binary_hyper_bin_start[i];

    // these two tables are kurono's own; the copies of the root made later carry the
    // entry along, but once the ept is on it leads nowhere.
    uint64_t *l3 = (uint64_t*)PMM::PhysToVirt(t3), *l2 = (uint64_t*)PMM::PhysToVirt(t2);
    for (int i = 0; i < 512; i++) l3[i] = l2[i] = 0;
    for (uint64_t i = 0; i < bytes >> 21; i++) l2[i] = (phys + (i << 21)) | 0x83;
    l3[510] = t2 | 3;
    l4[511] = t3 | 3;
    reload_cr3();

    g_boot.magic = HV_MAGIC;
    g_boot.bytes_struct = sizeof(HvBoot);
    g_boot.hang_secs = 20;
    if (token(cmdline, "kurono.hyper.hang=4")) g_boot.hang_secs = 4;      // for the tests
    g_boot.spec = token(cmdline, "kurono.hyper.spec=unsafe") ? 1 : token(cmdline, "kurono.hyper.spec=noclear") ? 2 : token(cmdline, "kurono.hyper.spec=bhibit") ? 3 : 0;
    {
        uint64_t rb[HV_MAX_RAM], re[HV_MAX_RAM];
        const uint32_t raw = PMM::GetUsableRanges(rb, re, HV_MAX_RAM);
        const uint32_t n = raw < HV_MAX_RAM ? raw : HV_MAX_RAM;
        for (uint32_t i = 1; i < n; i++) {        // the firmware list need not be sorted
            const uint64_t b = rb[i], e = re[i];
            uint32_t k = i;
            while (k && rb[k - 1] > b) { rb[k] = rb[k - 1]; re[k] = re[k - 1]; k--; }
            rb[k] = b; re[k] = e;
        }
        uint32_t m = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (m && rb[i] <= re[m - 1]) { if (re[i] > re[m - 1]) re[m - 1] = re[i]; }
            else { rb[m] = rb[i]; re[m] = re[i]; m++; }
        }
        if (raw > HV_MAX_RAM) {                   // it could have fitted before neighbours were joined
            SerialLogger::Log("[hyper] WARNING: usable ram entries dropped, joined and kept / had ");
            SerialLogger::LogDec((int)(raw - n)); SerialLogger::Log("/"); SerialLogger::LogDec((int)n); SerialLogger::Log("/");
            SerialLogger::LogDec((int)raw); SerialLogger::Log("\r\n");
        }
        g_boot.nranges = m;
        for (uint32_t i = 0; i < m; i++) { g_boot.ram[i].base = rb[i]; g_boot.ram[i].end = re[i]; }
    }
    {
        uint16_t a = 0, b = 0; uint8_t ta = 0, tb = 0;
        const bool have = HAL::GetAcpiPm1(&a, &b, &ta, &tb);
        if (!have) SerialLogger::Log("[hyper] WARNING: no acpi pm1 control port found: S3 is not watched\r\n");
        auto add = [&](uint16_t port, uint8_t off) {
            if (!port || g_boot.npm1 >= HV_MAX_PM1) return;
            for (uint32_t i = 0; i < g_boot.npm1; i++) if (g_boot.pm1_port[i] == port) return;
            g_boot.pm1_port[g_boot.npm1] = port; g_boot.pm1_off[g_boot.npm1] = off; g_boot.npm1++;
        };
        if (have) { add(a, ta); if (b) add(b, tb); }
        // the emulator poweroff ports only inside a vm: on a pc 0x4004 may be the graphics card
        uint32_t c1, b1, c1x, d1;
        asm volatile("cpuid" : "=a"(c1), "=b"(b1), "=c"(c1x), "=d"(d1) : "a"(1u), "c"(0u));
        bool novm = false;
        if (&g_hv_not_vm) novm = g_hv_not_vm != 0;
        if ((c1x & (1u << 31)) && !novm) { add(0x604, 0); add(0xB004, 0); add(0x4004, 5); }
    }
    g_boot.phys = phys;
    g_boot.bytes = bytes;
    uint32_t digit = 0, mlen = g_info_len ? hyper_build_mbi(g_info, g_info_len, phys, bytes, g_next, sizeof(g_next), &digit) : 0;
    if (mlen) {
        g_boot.data = g_clean; g_boot.data_phys = KernelPhysOf(kernel_data_start); g_boot.data_len = (uint64_t)(kernel_data_end - kernel_data_start);
        g_boot.mbi = g_next; g_boot.mbi_phys = KernelPhysOf(hyper_mbi); g_boot.mbi_len = mlen; g_boot.mbi_digit = digit;
        g_boot.zero_phys = KernelPhysOf(kernel_boot_zero); g_boot.zero_len = (uint64_t)(kernel_boot_end - kernel_boot_zero);
        g_boot.entry_phys = KernelPhysOf(_start);
    } else SerialLogger::Log("[hyper] no clean start information: a crash will restart the machine\r\n");
    int e = hyper_enter(&g_boot, HV_VA);
    if (e) {
        SerialLogger::Log("[hyper] off: "); SerialLogger::Log(why(e));
        SerialLogger::Log(" (code "); SerialLogger::LogDec(e); SerialLogger::Log(")\r\n");
        l4[511] = 0; reload_cr3();
        PMM::FreeContiguous(phys, pages);
        return;
    }
    g_on = true;
    say("under kurono on the boot cpu, keeps ", bytes >> 20, " mb");
    SerialLogger::Log("[hyper] lives at "); SerialLogger::LogHex64(phys); SerialLogger::Log("\r\n");
    root()[511] = 0;            // the way in is not needed any more
    reload_cr3();
    say("other cpus fetched, all under it: ", Call(HV_CALL_GATHER), "");
    say_dma();
    seal_all(cmdline, true);
}

void Hyper::Finish() {
    if (!g_on) return;
    // all cpus of the machine, also those kurono does not use: one that stayed outside could
    // be started by anybody with kernel rights and would own the memory below us
    const uint32_t under = (uint32_t)Call(HV_CALL_HELLO), outside = (uint32_t)Call(HV_CALL_COUNT, HV_COUNT_OUTSIDE);
    say("cpus under it: ", under, "");
    if (outside || under < SMP::CpuCount()) {
        say("WARNING, NOT PROTECTED: cpus kurono knows ", SMP::CpuCount(), "");
        say("cpus that answered but could not be taken: ", outside, "");
    }
}

void Hyper::Leaving() { if (g_on) Call(HV_CALL_LEAVE); }
__attribute__((target("general-regs-only"))) void Hyper::Busy(uint32_t secs) { if (g_on) Call(HV_CALL_ALIVE, secs); }
uint32_t Hyper::DmaUnits() { return g_on ? (uint32_t)Call(HV_CALL_COUNT, HV_COUNT_DMA) : 0; }

__attribute__((force_align_arg_pointer, target("general-regs-only"))) void Hyper::Beat() {
    if (!g_on) return;
    static uint64_t s_last = 0;
    uint32_t a, d; asm volatile("rdtsc" : "=a"(a), "=d"(d));
    uint64_t now = ((uint64_t)d << 32) | a;
    if (now - s_last < 2000000000ull) return;       // about a second
    s_last = now;
    if (Call(HV_CALL_ALIVE) == 1) PaintAgain();
    // the screen the panic text would go to; it can move when a display driver starts
    static uint64_t s_fb = 0; static uint32_t s_w = 0, s_scale = 0;
    uint64_t fb = 0; uint32_t pitch = 0, w = 0, h = 0; uint8_t bpp = 0;
    if (KernelPanic::GetFramebuffer(&fb, &pitch, &w, &h, &bpp) && bpp == 32 && (fb != s_fb || w != s_w || Scale() != s_scale)) {
        s_fb = fb; s_w = w; s_scale = Scale();
        Screen(PMM::VirtToPhys(fb), w, h, pitch);
    }
}

void Hyper::Screen(uint64_t phys, uint32_t w, uint32_t h, uint32_t pitch) {
    if (!g_on) return;
    if (Call(HV_CALL_SCREEN, phys, ((uint64_t)w << 32) | h, pitch | (uint64_t)Scale() << 48)) SerialLogger::Log("[hyper] this screen cannot be used for its messages\r\n");
}

// called at the end of a panic, on whatever stack is left: no sse (it wants an aligned
// stack, and the reason was lost in a second fault for that).
#define PANIC_SAFE __attribute__((force_align_arg_pointer, target("general-regs-only")))
PANIC_SAFE void Hyper::Died(const char* why) {
    if (!g_on) return;
    for (int part = 0; why && *why && part < 10; part++) {
        uint64_t v[3] = { 0, 0, 0 };
        for (int i = 0; i < 24 && *why; i++) v[i / 8] |= (uint64_t)(uint8_t)*why++ << (i % 8 * 8);
        Call(HV_CALL_NOTE, v[0], v[1], v[2]);
    }
    Call(HV_CALL_DEAD);
}

void Hyper::LogCounts(const char* when) {
    if (!g_on) return;
    static const struct { const char* name; uint32_t nr; } list[] = {
        { " cpuid ", 10 }, { " call ", 18 }, { " cr ", 28 }, { " rdmsr ", 31 }, { " wrmsr ", 32 }, { " xsetbv ", 55 },
        { " ept ", 48 }, { " init ", 3 }, { " sipi ", 4 }, { " mtrr ", HV_COUNT_MTRR }, { " nmi ", HV_COUNT_NMI }, { " timer ", 52 },
        { " touched ", HV_COUNT_TOUCHES }, { " refused ", HV_COUNT_REFUSED },
        { " longest-silence ", HV_COUNT_SILENCE },
    };
    SerialLogger::Log("[hyper] exits "); SerialLogger::Log(when); SerialLogger::Log(":");
    for (auto& e : list) { SerialLogger::Log(e.name); SerialLogger::LogDec((int)Call(HV_CALL_COUNT, e.nr)); }
    SerialLogger::Log(" kcycles "); SerialLogger::LogDec((int)(Call(HV_CALL_COUNT, HV_COUNT_CYCLES) / 1000));
    SerialLogger::Log("\r\n");
}

#include "../load.h"
#include "../hyper.h"
#include "../../kernel/pmm.h"
#include "../../drivers/serial.h"
#include "../../proc/smp.h"
#include "../../kernel/panic.h"
#include "../../kernel/kld_iommu.h"
#include "../../hal/hal.h"
// runs the real load.cpp and selftest.cpp on a bare machine, then what kurono itself
// does not do in a normal boot: INIT and SIPI to a cpu that is already under it.

extern "C" uint8_t hyper_mbi[], kernel_text_start[], kernel_const_start[];
extern "C" uint8_t tramp[], tramp_end[];
extern "C" const uint8_t g_big[5 << 20] = { 1 };      // constants over several 2 mb pages, as in kurono
static volatile uint32_t g_order;
static volatile uint32_t g_up, g_total, g_no_vmx;

static void out8(uint16_t p, uint8_t v) { asm volatile("outb %0,%1" :: "a"(v), "Nd"(p)); }
static inline uint64_t rdmsr(uint32_t m) { uint32_t a, d; asm volatile("rdmsr" : "=a"(a), "=d"(d) : "c"(m)); return ((uint64_t)d << 32) | a; }
static inline void wrmsr(uint32_t m, uint64_t v) { asm volatile("wrmsr" :: "c"(m), "a"((uint32_t)v), "d"((uint32_t)(v >> 32))); }
static bool g_log_no_acpi, g_log_ram_drop;
static bool has_str(const char* s, const char* sub) {
    for (; *s; s++) { const char* a = s, *b = sub; while (*b && *a == *b) { a++; b++; } if (!*b) return true; }
    return false;
}
void SerialLogger::Log(const char* s) {
    if (has_str(s, "no acpi pm1 control port found")) g_log_no_acpi = true;
    if (has_str(s, "usable ram entries dropped")) g_log_ram_drop = true;
    while (*s) out8(0x3F8, (uint8_t)*s++);
}
void SerialLogger::LogDec(int v) { char b[12]; int k = 0; unsigned u = v < 0 ? -(unsigned)v : (unsigned)v; do b[k++] = (char)('0' + u % 10); while (u /= 10); if (v < 0) out8(0x3F8, '-'); while (k) out8(0x3F8, (uint8_t)b[--k]); }
void SerialLogger::LogHex64(uint64_t v) { for (int i = 60; i >= 0; i -= 4) out8(0x3F8, (uint8_t)"0123456789abcdef"[(v >> i) & 15]); }
static uint64_t g_next = 0x2000000;       // 32 mb on
uint64_t PMM::AllocContiguous(uint64_t n) { uint64_t p = g_next + 0x3000; g_next = p + n * 4096; return p; }
uint64_t PMM::AllocContiguousBelow(uint64_t n, uint64_t) { return AllocContiguous(n); }
uint64_t PMM::AllocFrame() { return AllocContiguous(1); }
void PMM::FreeContiguous(uint64_t, uint64_t) {}
void* PMM::PhysToVirt(uint64_t p) { return (void*)p; }
uint64_t PMM::VirtToPhys(uint64_t a) { return a; }
static int g_ram_many;
static int g_no_acpi;
extern "C" { int g_hv_not_vm = 0; }
uint32_t PMM::GetUsableRanges(uint64_t* base, uint64_t* end, uint32_t max) {
    if (!max) return 0;
    if (!g_ram_many) { base[0] = 0; end[0] = 256ull << 20; return 1; }
    if (g_ram_many == 2) { base[0] = 0; end[0] = 0xb00000; base[1] = 0xb00000; end[1] = 256ull << 20; return 2; }
    if (g_ram_many == 3) {      // more than the 128 kept: the warning must say entries were dropped
        const uint32_t n = 200, put = n < max ? n : max;
        for (uint32_t i = 0; i < put; i++) { base[i] = (uint64_t)i << 19; end[i] = (uint64_t)(i + 1) << 19; }
        return n;
    }
    uint64_t b[93], e[93]; int n = 0;
    auto add = [&](uint64_t lo, uint64_t hi) { b[n] = lo; e[n] = hi; n++; };
    for (int i = 0; i < 5; i++) add((uint64_t)i << 21, (uint64_t)(i + 1) << 21);
    add(0xa00000, 0xb00000); add(0xb00000, 0xc00000);
    uint64_t at = 0xc00000;
    while (n < 92) { uint64_t step = (0x10000000ull - at) / (uint64_t)(92 - n); if (step > (1ull << 21)) step = 1ull << 21; add(at, at + step); at += step; }
    add(at, 0x10000000ull);
    // shuffled, and the pieces around 10 mb come after the first 32
    uint8_t order[93]; int k = 0;
    for (int i = 40; i < 72; i++) order[k++] = (uint8_t)i;
    for (int i = 0; i < 40; i++) order[k++] = (uint8_t)i;
    for (int i = 72; i < 93; i++) order[k++] = (uint8_t)i;
    const uint32_t put = n < (int)max ? (uint32_t)n : max;
    for (uint32_t i = 0; i < put; i++) { base[i] = b[order[i]]; end[i] = e[order[i]]; }
    return (uint32_t)n;
}
static volatile uint64_t* const g_detbuf = (volatile uint64_t*)0x8000000;
static bool g_iommu;         // i=1: q35 with one vt-d unit where qemu puts it
int KldIommu::VtdUnits(uint64_t* b, int) { if (g_iommu) *b = 0xFED90000; return g_iommu; }
void KldIommu::UseHypervisor() {}
uint32_t Hyper::Scale() { return 100; } void Hyper::PaintAgain() {}
bool HAL::GetAcpiPm1(uint16_t* a, uint16_t* b, uint8_t* ta, uint8_t* tb) { if (g_no_acpi) return false; *a = 0x1234; *b = 0; *ta = 5; *tb = 0; return true; }
bool KernelPanic::GetFramebuffer(uint64_t*, uint32_t*, uint32_t*, uint32_t*, uint8_t*) { return false; }
uint32_t SMP::LapicRead(uint32_t r) { return *(volatile uint32_t*)(0xFEE00000ull + r); }
void SMP::LapicWrite(uint32_t r, uint32_t v) { *(volatile uint32_t*)(0xFEE00000ull + r) = v; }
uint32_t SMP::CpuCount() { return g_total; }
uint32_t SMP::OnlineCount() { return g_up + 1; }

static void wait_us(uint64_t us) { for (uint64_t i = 0; i < us; i++) out8(0x80, 0); }
static void icr(uint32_t apic, uint32_t v) {
    *(volatile uint32_t*)0xFEE00310ull = apic << 24; *(volatile uint32_t*)0xFEE00300ull = v; wait_us(300);
}
alignas(4096) static uint64_t g_idt[512];
// what kurono switches on early: wp, umip, smep, smap, nx and a system call entry
static void protections(bool smep_smap = true) {
    uint32_t a = 7, b, c = 0, d;
    asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    uint64_t v; asm volatile("mov %%cr0,%0" : "=r"(v)); asm volatile("mov %0,%%cr0" :: "r"(v | 0x10020));
    asm volatile("mov %%cr4,%0" : "=r"(v));
    if (c & 4) v |= 1u << 11;
    if (smep_smap && (b & (1u << 7))) v |= 1u << 20;
    if (smep_smap && (b & (1u << 20))) v |= 1u << 21;
    asm volatile("mov %0,%%cr4" :: "r"(v));
    asm volatile("rdmsr; or $0x801,%%eax; wrmsr" :: "c"(0xC0000080u) : "eax", "edx");
    asm volatile("wrmsr" :: "c"(0xC0000082u), "a"((uint32_t)(uint64_t)tramp), "d"(0));
}
// the qemu "std" card without a bios
static void mode(uint16_t w, uint16_t h) {
    const uint16_t v[][2] = { { 4, 0 }, { 1, w }, { 2, h }, { 3, 32 }, { 4, 0x41 } };
    for (auto& r : v) { asm volatile("outw %0,%1" :: "a"(r[0]), "Nd"((uint16_t)0x1CE)); asm volatile("outw %0,%1" :: "a"(r[1]), "Nd"((uint16_t)0x1CF)); }
}
static void apic_on() { *(volatile uint32_t*)0xFEE000F0ull = 0x1FF; }
extern "C" { volatile uint32_t g_nmis = 0; volatile uint64_t g_gp = 0, g_ud = 0, g_db = 0; }
asm(".text\n.globl nmi_gate\nnmi_gate: lock incl g_nmis(%rip)\niretq\n"
    ".globl db_gate\ndb_gate: push %rax\n cmpq $8, 16(%rsp)\n je 1f\n andq $~0x100, 32(%rsp)\n jmp 2f\n1: andq $~0x100, 24(%rsp)\n2: incq g_db(%rip)\n pop %rax\n iretq\n"
    ".globl kick_gate\nkick_gate: push %rax\nmov $0xFEE000B0, %eax\nmovl $0, (%rax)\npop %rax\niretq\n"
    ".globl gp_gate\ngp_gate: incq g_gp(%rip)\naddq $8, %rsp\naddq $3, (%rsp)\niretq\n"
    ".globl ud_gate\nud_gate: incq g_ud(%rip)\naddq $3, (%rsp)\niretq\n");
extern "C" void kick_gate();
extern "C" void gp_gate();
extern "C" void ud_gate();
extern "C" void db_gate();
extern "C" void ac_gate();
static uint64_t get_xcr0() { uint32_t a, d; asm volatile("xor %%ecx, %%ecx; xgetbv" : "=a"(a), "=d"(d) :: "ecx"); return (uint64_t)d << 32 | a; }
static void set_xcr0(uint64_t v) { asm volatile("xsetbv" :: "c"(0u), "a"((uint32_t)v), "d"((uint32_t)(v >> 32))); }
// an xcr0 without sse would leave ring -1's own sse code without its state: refused, and sse still works.
static void xcr0_check() {
    auto say = [](const char* w, bool ok) { SerialLogger::Log(ok ? "[mini] ok   " : "[mini] FAIL "); SerialLogger::Log(w); SerialLogger::Log("\r\n"); };
    uint32_t a, b, c, d; asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1u), "c"(0u));
    if (!(c & (1u << 26))) { say("no xsave here, xcr0 not tried", true); return; }
    uint64_t cr4; asm volatile("mov %%cr4, %0" : "=r"(cr4));
    asm volatile("mov %0, %%cr4" :: "r"(cr4 | (1ull << 18)));
    uint64_t org = get_xcr0();
    if ((org & 3) != 3) {
        g_gp = g_ud = 0; set_xcr0(3);
        uint64_t t = get_xcr0();
        say("an xcr0 with sse is taken", g_gp == 0 && g_ud == 0 && t == 3);
        org = 3;
    }
    g_gp = g_ud = 0;
    set_xcr0(1);
    const uint64_t cur = get_xcr0();
    say("an xcr0 with only x87 is taken under the hypervisor", g_gp == 0 && g_ud == 0 && cur == 1);
    g_gp = g_ud = 0;
    set_xcr0(0);
    say("an xcr0 without x87 is refused", g_gp == 1 && g_ud == 0);
    if (get_xcr0() != org) set_xcr0(org);
    asm volatile("mov %0, %%cr4" :: "r"(cr4));
}
// a #db loop must come out to the hypervisor every time and still reach its handler.
static void exc_check() {
    auto say = [](const char* w, bool ok) { SerialLogger::Log(ok ? "[mini] ok   " : "[mini] FAIL "); SerialLogger::Log(w); SerialLogger::Log("\r\n"); };
    const uint64_t before = Hyper::Call(HV_CALL_COUNT, 0);
    g_db = 0;
    for (int i = 0; i < 40; i++) asm volatile("pushfq; orq $0x100, (%%rsp); popfq; nop" ::: "memory", "cc");
    const uint64_t after = Hyper::Call(HV_CALL_COUNT, 0);
    say("a debug exception loop comes out and its handler still runs", g_db == 40 && after - before >= 40);
    // rdpmc is zero and monitor goes through the hypervisor, never the host's counters.
    const uint64_t r15 = Hyper::Call(HV_CALL_COUNT, 15), r39 = Hyper::Call(HV_CALL_COUNT, 39);
    uint64_t a = 0x1234, d = 0x5678;
    asm volatile("xor %%ecx, %%ecx; rdpmc" : "+a"(a), "+d"(d) :: "ecx");
    say("rdpmc comes out as zero", a == 0 && d == 0 && Hyper::Call(HV_CALL_COUNT, 15) > r15);
    uint64_t at = 0x12345678;
    asm volatile("mov %0, %%rax; xor %%ecx, %%ecx; xor %%edx, %%edx; monitor" :: "r"(at) : "rax", "rcx", "rdx", "memory");
    say("monitor comes out", Hyper::Call(HV_CALL_COUNT, 39) > r39);
    // a pm1 write that asks for another sleep than off is refused; off and plain config bits pass.
    if (!g_no_acpi) {
        const uint64_t f0 = Hyper::Call(HV_CALL_COUNT, HV_COUNT_REFUSED);
        asm volatile("outw %0,%1" :: "a"((uint16_t)0x2400), "Nd"((uint16_t)0x1234));
        const uint64_t f1 = Hyper::Call(HV_CALL_COUNT, HV_COUNT_REFUSED);
        asm volatile("outb %0,%1" :: "a"((uint8_t)0x20), "Nd"((uint16_t)0x1235));
        const uint64_t f2 = Hyper::Call(HV_CALL_COUNT, HV_COUNT_REFUSED);
        asm volatile("outw %0,%1" :: "a"((uint16_t)0x3400), "Nd"((uint16_t)0x1234));
        const uint64_t f3 = Hyper::Call(HV_CALL_COUNT, HV_COUNT_REFUSED);
        asm volatile("outw %0,%1" :: "a"((uint16_t)0x0100), "Nd"((uint16_t)0x1234));
        const uint64_t f4 = Hyper::Call(HV_CALL_COUNT, HV_COUNT_REFUSED);
        say("a pm1 sleep other than off is refused, off and plain bits pass", f1 == f0 + 1 && f2 == f1 + 1 && f3 == f2 && f4 == f3);
    }
}
extern "C" {
uint8_t g_user_stack[4096] __attribute__((aligned(16)));
uint64_t g_ac_data[4] __attribute__((aligned(16)));
uint64_t g_save_rsp;
}
alignas(16) static uint64_t ac_gdt[7];
alignas(4096) static uint64_t ac_pml4[512];
alignas(4096) static uint64_t ac_pdpt[512];
alignas(16) static uint8_t ac_tss[104];
static uint64_t g_ac_before;
extern "C" { volatile uint64_t g_ac_count = 0; volatile uint64_t g_int1_count = 0; uint64_t g_int1_before = 0; volatile uint64_t g_int1_active = 0; volatile uint64_t g_dr6_seen = 0; }
extern "C" void ac_gate();
extern "C" void ring3_entry();
extern "C" void ac_enter_ring3();
extern "C" int ac_handler() { g_ac_count++; return g_ac_count >= 40; }
extern "C" void ac_finish();
extern "C" void int1_gate();
extern "C" void ring3_int1_entry();
extern "C" void int1_enter_ring3();
extern "C" void int1_finish();
asm(".text\n"
    ".globl ring3_entry\nring3_entry:\n"
    " movabs $g_ac_data, %rsi\n addq $1, %rsi\n1: movq (%rsi), %rax\n jmp 1b\n"
    ".globl ac_gate\nac_gate:\n"
    " push %rax; push %rcx; push %rdx; push %rbx; push %rsi; push %rdi; push %r8; push %r9; push %r10; push %r11\n"
    " call ac_handler\n test %eax, %eax\n jnz ac_finished\n"
    " pop %r11; pop %r10; pop %r9; pop %r8; pop %rdi; pop %rsi; pop %rbx; pop %rdx; pop %rcx; pop %rax\n"
    " addq $8, %rsp\n iretq\n"
    "ac_finished:\n"
    " movabs $g_save_rsp, %rax\n movq (%rax), %rsp\n andq $-16, %rsp\n call ac_finish\n ud2\n"
    ".globl ac_enter_ring3\nac_enter_ring3:\n"
    " movq %rsp, g_save_rsp(%rip)\n"
    " movabs $g_user_stack, %rax\n addq $4096, %rax\n"
    " pushq $0x23\n pushq %rax\n pushq $0x40002\n pushq $0x1B\n"
    " movabs $ring3_entry, %rax\n pushq %rax\n iretq\n"
    // int1 at cpl3: icebp is a type 5 #DB exit, handed back and the handler still runs.
    ".globl ring3_int1_entry\nring3_int1_entry:\n"
    "3: .byte 0xf1\n jmp 3b\n"
    ".globl int1_gate\nint1_gate:\n"
    " push %rax; push %rcx; push %rdx; push %rsi\n"
    " mov %dr6, %rax\n mov %rax, g_dr6_seen(%rip)\n xor %eax, %eax\n mov %rax, %dr6\n"
    " andq $~0x100, 48(%rsp)\n"
    " incq g_db(%rip)\n"
    " incq g_int1_count(%rip)\n"
    " cmpq $0, g_int1_active(%rip)\n je 4f\n"
    " cmpq $40, g_int1_count(%rip)\n jae 2f\n"
    "4: pop %rsi; pop %rdx; pop %rcx; pop %rax\n iretq\n"
    "2: movabs $g_save_rsp, %rax\n movq (%rax), %rsp\n andq $-16, %rsp\n call int1_finish\n ud2\n"
    ".globl int1_enter_ring3\nint1_enter_ring3:\n"
    " movq %rsp, g_save_rsp(%rip)\n"
    " movabs $g_user_stack, %rax\n addq $4096, %rax\n"
    " pushq $0x23\n pushq %rax\n pushq $0x40002\n pushq $0x1B\n"
    " movabs $ring3_int1_entry, %rax\n pushq %rax\n iretq\n");
extern "C" void int1_finish() {
    const uint64_t after = Hyper::Call(HV_CALL_COUNT, 0);
    const bool ok = g_int1_count == 40 && after - g_int1_before >= 40;
    SerialLogger::Log(ok ? "[mini] ok   an icebp int1 at cpl 3 is handed back and its handler still runs\r\n" : "[mini] FAIL an icebp int1 at cpl 3 is not handled\r\n");
    SerialLogger::Log("[mini] DONE\r\n");
    out8(0xF4, 0);
    for (;;) asm volatile("cli; hlt");
}
extern "C" void ac_finish() {
    const uint64_t after = Hyper::Call(HV_CALL_COUNT, 0);
    const bool ok = g_ac_count == 40 && after - g_ac_before >= 40;
    SerialLogger::Log(ok ? "[mini] ok   the #ac loop comes out every time and its handler still runs\r\n" : "[mini] FAIL the #ac loop is not intercepted\r\n");
    SerialLogger::Log("[mini] DONE\r\n");
    out8(0xF4, 0);
    for (;;) asm volatile("cli; hlt");
}
static void ring3_setup() {
    uint64_t cr0; asm volatile("mov %%cr0, %0" : "=r"(cr0));
    for (int i = 0; i < 512; i++) { ac_pml4[i] = 0; ac_pdpt[i] = 0; }
    ac_pml4[0] = (uint64_t)ac_pdpt | 7;
    for (int i = 0; i < 4; i++) ac_pdpt[i] = ((uint64_t)i << 30) | 0x87;
    ac_gdt[0] = 0; ac_gdt[1] = 0x00209B0000000000ull; ac_gdt[2] = 0x00CF93000000FFFFull;
    ac_gdt[3] = 0x00AFFB000000FFFFull; ac_gdt[4] = 0x00CFF3000000FFFFull;
    const uint64_t base = (uint64_t)ac_tss;
    ac_gdt[5] = (103ull) | ((base & 0xFFFFFFull) << 16) | (0x89ull << 40) | (((base >> 24) & 0xFFull) << 56);
    ac_gdt[6] = base >> 32;
    for (int i = 0; i < 104; i++) ac_tss[i] = 0;
    *(uint64_t*)(ac_tss + 4) = (uint64_t)g_user_stack + sizeof(g_user_stack);
    *(uint16_t*)(ac_tss + 102) = 104;
    struct __attribute__((packed)) { uint16_t l; uint64_t b; } gd = { 55, (uint64_t)ac_gdt };
    asm volatile("lgdt %0" :: "m"(gd) : "memory");
    asm volatile("ltr %0" :: "r"((uint16_t)0x28));
    asm volatile("mov %0, %%cr3" :: "r"((uint64_t)ac_pml4) : "memory");
    asm volatile("mov %0, %%cr0" :: "r"(cr0 | 0x40000ull) : "memory");
}
// a #ac loop at cpl 3 is intercepted and the handler still runs.
static void ac_test() {
    ring3_setup();
    g_ac_before = Hyper::Call(HV_CALL_COUNT, 0);
    g_ac_count = 0;
    ac_enter_ring3();
}
// a hardware write watchpoint's #DB must leave its dr6 bit for the handler.
static void dr6_check() {
    auto say = [](const char* w, bool ok) { SerialLogger::Log(ok ? "[mini] ok   " : "[mini] FAIL "); SerialLogger::Log(w); SerialLogger::Log("\r\n"); };
    alignas(8) static volatile uint64_t word;
    word = 0;
    asm volatile("mov %0, %%dr0; mov %1, %%dr7" :: "r"((uint64_t)&word), "r"(0x000D0001ull) : "memory");
    g_dr6_seen = 0;
    word = 0x1234;
    asm volatile("xor %%eax, %%eax; mov %%rax, %%dr7; mov %%rax, %%dr0" ::: "rax", "memory");
    say("a hardware write watchpoint's #db has its dr6 bit", (g_dr6_seen & 1) == 1);
}
// an icebp (#DB type 5) at cpl 3 is handed back and the handler still runs.
static void int1_test() {
    ring3_setup();
    g_int1_before = Hyper::Call(HV_CALL_COUNT, 0);
    g_int1_count = 0; g_int1_active = 1;
    int1_enter_ring3();
}
static bool g_spec_unsafe;
static int g_spec_mode;
// speculation protections: bits reported, ibrs kept on, l1d/buffers/ibpb around a guest.
static void spec_check(bool with_guest) {
    auto say = [](const char* w, bool ok) { SerialLogger::Log(ok ? "[mini] ok   " : "[mini] FAIL "); SerialLogger::Log(w); SerialLogger::Log("\r\n"); };
    const uint64_t spec = Hyper::Call(HV_CALL_COUNT, HV_COUNT_SPEC);
    const uint64_t l1d = Hyper::Call(HV_CALL_COUNT, HV_COUNT_L1D);
    const uint64_t ib = Hyper::Call(HV_CALL_COUNT, HV_COUNT_IBPB);
    const uint64_t bu = Hyper::Call(HV_CALL_COUNT, HV_COUNT_BUFFERS);
    const uint64_t want = g_spec_unsafe ? 0 : 7;
    uint32_t a7, b7, c7, d7; asm volatile("cpuid" : "=a"(a7), "=b"(b7), "=c"(c7), "=d"(d7) : "a"(7u), "c"(0u));
    uint64_t arch = (d7 & (1u << 29)) ? rdmsr(0x10A) : 0;
    const bool bhi_want = !g_spec_unsafe && (arch & (1ull << 20));
    say("the cpu's safe bits are seen", (spec & 7) == want && ((spec & 128) != 0) == bhi_want);
    if (g_spec_unsafe && with_guest) say("l1d and buffers are cleared and ibpb issued around a guest", l1d > 0 && bu > 0 && ib > 0);
    if (spec & 64) {
        const uint64_t was = rdmsr(0x48);
        wrmsr(0x48, 0);
        const uint64_t now = rdmsr(0x48);
        if (!(now & 1)) wrmsr(0x48, was);
        say("ibrs stays on inside the hypervisor", (now & 1) != 0);
        // an affected cpu keeps BHI_DIS_S set when kurono writes 0
        const bool bhi_forced = !(arch & (1ull << 20)) || g_spec_mode == 1 || g_spec_mode == 3;
        say("bhi stays disabled inside the hypervisor", ((now & (1ull << 10)) != 0) == bhi_forced);
    }
}
static void gate(uint64_t* t, uint32_t v, void (*f)()) { const uint64_t h = (uint64_t)f; t[v * 2] = (h & 0xFFFF) | (8ull << 16) | (0x8Eull << 40) | ((h >> 16 & 0xFFFF) << 48); t[v * 2 + 1] = h >> 32; }
extern "C" void nmi_gate();
extern "C" void clock_watch(); static void guest_job();
extern "C" void ap_main() {
    // an nmi is taken and forgotten, everything else still ends in a triple fault
    alignas(16) static uint64_t s_idt[512];
    uint64_t h = (uint64_t)nmi_gate;
    s_idt[4] = (h & 0xFFFF) | (8ull << 16) | (0x8Eull << 40) | ((h >> 16 & 0xFFFF) << 48); s_idt[5] = h >> 32;
    struct __attribute__((packed)) { uint16_t l; uint64_t b; } t = { 4095, (uint64_t)s_idt };
    gate(s_idt, 0x42, kick_gate);
    asm volatile("lidt %0" :: "m"(t));
    protections();
    uint32_t a = 1, b, c = 0, d;
    asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    if (!(c & 32)) __atomic_fetch_add(&g_no_vmx, 1u, __ATOMIC_SEQ_CST);
    __atomic_fetch_add(&g_up, 1u, __ATOMIC_SEQ_CST);
    apic_on();
    for (;;) { asm volatile("sti; hlt; cli"); if (g_order == 1) { g_order = 0; icr(0, 0xC500); } if (g_order == 4) { g_order = 0; clock_watch(); } if (g_order == 9) { g_order = 0; asm volatile("cli"); guest_job(); } if (g_order == 8) { g_order = 0; for (;;) asm volatile("pause"); } if (g_order == 10) { g_order = 0; asm volatile("cli"); while (g_order != 11) asm volatile("pause"); asm volatile("sti"); g_order = 12; } while (g_order == 2) { icr(0, 0x4400); wait_us(3000); } }
}
static bool start_ap(uint32_t apic) {
    *(volatile uint64_t*)0x9018 = (uint64_t)ap_main;
    *(volatile uint64_t*)0x9020 = PMM::AllocContiguous(4) + 0x4000;
    uint32_t was = g_up;
    icr(apic, 0xC500); wait_us(10000); icr(apic, 0x8500);
    icr(apic, 0x4608); icr(apic, 0x4608);
    for (int i = 0; i < 1000 && g_up == was; i++) wait_us(1000);
    return g_up != was;
}
// qemu's -kernel speaks multiboot1; the hypervisor starts kurono again with multiboot2
alignas(8) static uint8_t g_mbi2[1024];
static uint32_t g_changed = 0x11223344;     // in .data: must be clean again after a new start
static const char* info(uint64_t magic, uint64_t mbi) {
    if (magic == 0x36D76289) return (const char*)(mbi + 16);
    const char* c = (const char*)(uint64_t)*(uint32_t*)(mbi + 16);
    uint32_t n = 0; while (c[n]) n++;
    uint32_t* w = (uint32_t*)g_mbi2;
    w[2] = 1; w[3] = 9 + n;
    for (uint32_t i = 0; i <= n; i++) g_mbi2[16 + i] = (uint8_t)c[i];
    uint32_t end = (17 + n + 7) & ~7u;
    // k=1: a key as the loader hands it over, k=2: and the record of the last run, from fixed memory
    for (const char* p = c; *p; p++) if (p[0] == 'k' && p[1] == '=' && p > c && p[-1] == ' ' && p[2] > '0' && p[2] < '3') {
        w[end / 4] = 0x4B48; w[end / 4 + 1] = 16 + 32 + HV_REC_BYTES; w[end / 4 + 2] = p[2] == '2' ? HV_HAVE_KEY | HV_HAVE_REC : HV_HAVE_KEY; w[end / 4 + 3] = 0;
        for (uint32_t i = 0; i < 32; i++) g_mbi2[end + 16 + i] = (uint8_t)(0xA0 + i) ^ *(volatile uint8_t*)0x9200;
        if (p[2] == '2') for (uint32_t i = 0; i < HV_REC_BYTES; i++) g_mbi2[end + 48 + i] = ((const uint8_t*)0x1F00000)[i];
        end += 16 + 32 + HV_REC_BYTES;
    }
    w[end / 4] = 0; w[end / 4 + 1] = 8; w[0] = end + 8;
    bool keep = true; for (const char* p = c; *p; p++) if (p[0] == 'b' && p[1] == '=' && p[2] == '0') keep = false;      // b=0: no way back
    if (keep) Hyper::Early(0x36D76289, (uint64_t)g_mbi2);
    return c;
}
static uint32_t pci(uint32_t bdf, uint32_t reg) { uint32_t v; asm volatile("outl %0,%1" :: "a"(0x80000000u | (bdf << 8) | reg), "Nd"((uint16_t)0xCF8)); asm volatile("inl %1,%0" : "=a"(v) : "Nd"((uint16_t)0xCFC)); return v; }
static void pci_set(uint32_t bdf, uint32_t reg, uint32_t v) { (void)pci(bdf, reg); asm volatile("outl %0,%1" :: "a"(v), "Nd"((uint16_t)0xCFC)); }
static uint32_t find(uint32_t id) { for (uint32_t d = 0; d < 32; d++) if (pci(d << 3, 0) == id) return d << 3; return 0; }

// qemu's "edu" card: a dma engine with a 4 kb buffer, as simple as they come
static volatile uint8_t* g_edu; static uint32_t g_edu_rid;
static void edu(bool to_ram, uint64_t pa) {
    auto w = [](uint32_t o, uint64_t v) { *(volatile uint64_t*)(g_edu + o) = v; };
    w(0x80, to_ram ? 0x40000 : pa); w(0x88, to_ram ? pa : 0x40000); w(0x90, 64); w(0x98, to_ram ? 3 : 1);
    for (int i = 0; i < 1000 && (*(volatile uint64_t*)(g_edu + 0x98) & 1); i++) wait_us(1000);
}
alignas(4096) static volatile uint64_t g_from[512], g_to[512];
static bool copy_works(uint64_t mark) {
    for (int i = 0; i < 8; i++) { g_from[i] = mark + (uint64_t)i; g_to[i] = 0; }
    edu(false, (uint64_t)g_from); edu(true, (uint64_t)g_to);
    for (int i = 0; i < 8; i++) if (g_to[i] != mark + (uint64_t)i) return false;
    return true;
}
extern "C" const uint8_t _binary_hyper_bin_start[];
static void device_checks() {
    auto say = [](const char* w, bool ok) { SerialLogger::Log(ok ? "[mini] ok   " : "[mini] FAIL "); SerialLogger::Log(w); SerialLogger::Log("\r\n"); };
    g_edu_rid = find(0x11E81234);
    if (!g_edu_rid) { SerialLogger::Log("[mini] FAIL no edu card\r\n"); return; }
    pci_set(g_edu_rid, 4, pci(g_edu_rid, 4) | 6);
    g_edu = (volatile uint8_t*)(uint64_t)(pci(g_edu_rid, 0x10) & ~15u);
    say("a device reaches ordinary memory", copy_works(0x1111000011110000));
    if (!Hyper::DmaUnits()) {
        // the control: i=2, a card but no vt-d. the seals alone do not stop a device
        const uint64_t c = (uint64_t)kernel_text_start, old = *(volatile uint64_t*)c;
        for (int k = 0; k < 8; k++) g_from[k] = ((volatile uint64_t*)c)[k];
        g_from[0] = ~old; edu(false, (uint64_t)g_from); edu(true, c);
        SerialLogger::Log(*(volatile uint64_t*)c == ~old ? "[mini] ok   control: without vt-d a device does write kurono's code\r\n" : "[mini] FAIL control\r\n");
        g_from[0] = old; edu(false, (uint64_t)g_from); edu(true, c);
        return;
    }
    uint64_t at = 0;
    while (Hyper::Call(HV_CALL_DMA_FAULT, 0, 0, 0, &at) >> 63) {}
    auto refused = [&](uint64_t pa) { uint64_t f = Hyper::Call(HV_CALL_DMA_FAULT, 0, 0, 0, &at); return (f >> 63) && (f & 0xFFFF) == g_edu_rid && at == (pa & ~4095ull); };
    const uint64_t code = (uint64_t)kernel_text_start, was = *(volatile uint64_t*)code;
    edu(true, code);
    say("a device cannot write kurono's code", *(volatile uint64_t*)code == was); say("and that is reported", refused(code));
    if (Hyper::OwnMemory()) {
        const uint64_t own = Hyper::OwnMemory();
        edu(false, own); (void)refused(own); edu(true, (uint64_t)g_to);
        bool same = true; for (int i = 0; i < 64; i++) same &= ((volatile uint8_t*)g_to)[i] == _binary_hyper_bin_start[i];
        say("a device cannot read the hypervisor", !same);
        copy_works(0x4141414141414141); edu(true, own); say("nor write it, reported", refused(own));
        edu(true, own + Hyper::OwnBytes() - 4096); say("nor its last page", refused(own + Hyper::OwnBytes() - 4096));
    }
    const uint64_t f = (uint64_t)g_from, t = (uint64_t)g_to, page = 1ull << 16;
    say("a device moves into a domain", !Hyper::Call(HV_CALL_DMA_ASSIGN, g_edu_rid, 2) && Hyper::Call(HV_CALL_DMA_ASSIGN, g_edu_rid, HV_DMA_ASK) == 2);
    say("and reaches nothing there", !copy_works(0x2222000022220000));
    say("until it is given pages", !Hyper::Call(HV_CALL_DMA_MAP, 2 | (1 << 8) | page, f, f) && !Hyper::Call(HV_CALL_DMA_MAP, 2 | (3 << 8) | page, t, t) && copy_works(0x3333000033330000));
    edu(true, f); say("read only is read only", g_from[0] == 0x3333000033330000);
    say("a page taken back is gone at once", Hyper::Call(HV_CALL_DMA_UNMAP, 2 | page, t) == 1 && !copy_works(0x4444000044440000));
    Hyper::Call(HV_CALL_DMA_ASSIGN, g_edu_rid, 0);
    say("a blocked device reaches nothing", !copy_works(0x5555000055550000));
    say("the domain can go", !Hyper::Call(HV_CALL_DMA_CLOSE, 2));
    Hyper::Call(HV_CALL_DMA_ASSIGN, g_edu_rid, 2);          // left like this when it dies: a new start must clean up
}

// q=N: the hypervisor's own questions. a script on the other side presses the keys (ask_test.py).
#include "../ask_text.h"
static uint64_t ask(uint32_t what, const char* text, uint64_t more = 0) {
    static const uint8_t order[12] = { 1, 2, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
    uint64_t r[16] = {}; uint32_t n = 0;
    while (text[n] && n < 96) { r[order[n / 8]] |= (uint64_t)(uint8_t)text[n] << (n % 8 * 8); n++; }
    r[0] = HV_CALL_ASK; r[3] = (what | n << 8 | (uint32_t)(text[n] != 0) << 16) ^ more;
    uint64_t was[16]; for (int i = 0; i < 16; i++) was[i] = r[i];
    Hyper::CallAll(r);
    bool same = true; for (int i = 1; i < 16; i++) if (i != 4 && i != 5 && r[i] != was[i]) same = false;
    if (!same) SerialLogger::Log("[mini] FAIL a register changed over a question\r\n");
    return r[0];
}
static uint64_t password(uint32_t rounds, uint8_t change) {
    static const uint8_t digest[32] = { 0x9b,0x8c,0x68,0xe6,0x42,0xf7,0x46,0x44,0x89,0x38,0x47,0x9f,0x35,0x37,0xc6,0xb3,0xce,0xce,0x73,0x83,0xef,0x02,0xe3,0x61,0x84,0xce,0xee,0xc5,0x63,0x0e,0x9b,0x17 };
    uint64_t r[16] = {}; const uint8_t order[7] = { 1, 2, 6, 7, 8, 9, 10 };
    for (int i = 0; i < 32; i++) r[order[i / 8]] |= (uint64_t)(uint8_t)(digest[i] ^ change) << (i % 8 * 8);
    for (int i = 0; i < 16; i++) r[order[4 + i / 8]] |= (uint64_t)(uint8_t)"00112233aabbccdd"[i] << (i % 8 * 8);
    r[0] = HV_CALL_PASSWORD; r[3] = rounds | 16ull << 32;
    Hyper::CallAll(r);
    return r[0] & 0xFFFFFFFF;
}
static uint64_t now_tsc() { uint32_t a, d; asm volatile("lfence; rdtsc" : "=a"(a), "=d"(d)); return (uint64_t)d << 32 | a; }
static uint8_t in8(uint16_t p) { uint8_t v; asm volatile("inb %1,%0" : "=a"(v) : "Nd"(p)); return v; }
static int g_rounds = 200;          // c=N: ten times N
static volatile uint64_t g_other_tsc, g_back, g_jump; static volatile uint32_t g_busy;
// the second cpu: does its clock ever go back or jump while questions are asked?
extern "C" void clock_watch() {
    uint64_t last = now_tsc();
    for (;;) {
        const uint64_t t = now_tsc();
        if (t < last) g_back++; else if (t - last > g_jump) g_jump = t - last;
        last = g_other_tsc = t;
        if (g_order == 5) { g_order = 0; g_busy = (uint32_t)ask(HV_ASK_DISK, "the other cpu") + 100; }
        if (g_order == 6) { asm volatile("mov %0,%%rsp; ud2" :: "r"(0x700000000000ull)); }
    }
}
static void questions(char q, uint32_t cpus) {
    auto say = [](const char* w, bool ok) { SerialLogger::Log(ok ? "[mini] ok   " : "[mini] FAIL "); SerialLogger::Log(w); SerialLogger::Log("\r\n"); };
    auto show = [](const char* w, uint64_t v) { SerialLogger::Log("[mini] "); SerialLogger::Log(w); SerialLogger::Log(" -> "); SerialLogger::LogDec((int)(v & 0xFFFFFFFF)); SerialLogger::Log(" ms "); SerialLogger::LogDec((int)(v >> 32)); SerialLogger::Log("\r\n"); };
    SerialLogger::Log("[mini] own "); SerialLogger::LogHex64(Hyper::OwnMemory()); SerialLogger::Log(" "); SerialLogger::LogHex64(Hyper::OwnBytes()); SerialLogger::Log("\r\n");
    if (cpus > 1) { g_order = 4; icr(1, 0x4400); wait_us(20000); }
    if (g_rounds != 200) for (uint32_t i = 2; i < cpus; i++) { g_order = 8; icr(i, 0x4400); while (g_order == 8) asm volatile("pause"); }       // they are at work, not asleep
    wait_us(20000);
    const uint32_t nmis = g_nmis; uint64_t stop = 0;
    if (q == '1') {
        // what nobody may say
        say("no password known: it cannot ask", ask(HV_ASK_FILES, "x") == HV_SAID_CANNOT);
        say("too few rounds are refused", password(1000, 0) == (HV_BAD_CALL & 0xFFFFFFFF));
        say("too many as well", password(400000000, 0) == (HV_BAD_CALL & 0xFFFFFFFF));
        say("a password is taken", password(200000, 0) == HV_SAID_YES);
        say("the same again needs no question", password(200000, 0) == HV_SAID_YES);
        static const uint32_t none[] = { 24, 25, 26, 77, 254 }; for (uint32_t w : none) say("a number that is none", ask(w, "x") == HV_BAD_CALL);
        say("more letters than there are", ask(HV_ASK_FILES, "", 97 << 8) == HV_BAD_CALL && ask(HV_ASK_FILES, "", 255 << 8) == HV_BAD_CALL);
        say("anything above", ask(HV_ASK_FILES, "", 1ull << 17) == HV_BAD_CALL && ask(HV_ASK_FILES, "", 1ull << 63) == HV_BAD_CALL);
        say("the tiles need a key", ask(HV_ASK_SETUP, "") == HV_SAID_FAILED || (Hyper::Call(HV_CALL_RECORD, 0) != HV_BAD_CALL));
        say("no record past the last part", Hyper::Call(HV_CALL_RECORD, 4) == HV_BAD_CALL && Hyper::Call(HV_CALL_RECORD, ~0ull) == HV_BAD_CALL);
        // the controller
        out8(0x64, 0xD2); wait_us(100); out8(0x60, 0x1E); wait_us(2000); say("a made up key does not arrive", !(in8(0x64) & 1));
        out8(0x64, 0xAD); out8(0x60, 0xF5); wait_us(2000); say("switching the keyboard off is only answered", (in8(0x64) & 1) && in8(0x60) == 0xFA);
        out8(0x64, 0x20); wait_us(100); say("its settings read back as written", in8(0x60) & 0x10);
        out8(0x64, 0xAE);
        uint32_t v; asm volatile("inl %1,%0" : "=a"(v) : "Nd"((uint16_t)0x60)); say("four ports at once: nothing", v == 0xFFFFFFFF);
        SerialLogger::Log("[mini] type abc\r\n");
        uint32_t seen = 0; for (int i = 0; i < 20000 && seen < 6; i++) { if (in8(0x64) & 1) { SerialLogger::LogHex64(in8(0x60)); SerialLogger::Log("\r\n"); seen++; } wait_us(500); }
        say("ordinary keys arrive", seen == 6);
        SerialLogger::Log("[mini] press the three\r\n");
        const uint64_t t0 = now_tsc();
        while (!Hyper::Call(HV_CALL_COUNT, HV_COUNT_FROZEN) && now_tsc() - t0 < 60000000000ull) { if (in8(0x64) & 1) { SerialLogger::LogHex64(in8(0x60)); SerialLogger::Log(" key\r\n"); } wait_us(500); }
        wait_us(300000); while (in8(0x64) & 1) { SerialLogger::LogHex64(in8(0x60)); SerialLogger::Log(" key\r\n"); wait_us(1000); }
        SerialLogger::Log("[mini] and nobody reads\r\n");
        const uint64_t f0 = Hyper::Call(HV_CALL_COUNT, HV_COUNT_FROZEN);
        for (int i = 0; i < 200 && Hyper::Call(HV_CALL_COUNT, HV_COUNT_FROZEN) == f0; i++) wait_us(100000);
        say("the three are seen though nobody reads", Hyper::Call(HV_CALL_COUNT, HV_COUNT_FROZEN) != f0);
        while (in8(0x64) & 1) { (void)in8(0x60); wait_us(1000); }
        SerialLogger::Log("[mini] ask 1\r\n"); show("said 1", ask(HV_ASK_FILES, "write /etc/hosts"));
        SerialLogger::Log("[mini] ask 2\r\n"); show("said 2", ask(HV_ASK_COMMAND, "a command with \x01\n\xff strange letters and far more of them than there is room for, so that it is cut somewhere here"));
        SerialLogger::Log("[mini] ask 3\r\n"); show("said 3", ask(HV_ASK_INSTALL, ""));
        if (cpus > 1) {
            const uint64_t mine = now_tsc(), theirs = g_other_tsc;
            say("the clocks of both cpus agree", mine + 30000000 > theirs && theirs + 30000000 > mine);
            say("no clock went back", !g_back); show("longest jump on the other cpu, kcycles", g_jump / 1000);
        }
        SerialLogger::Log("[mini] a third no comes\r\n"); show("said 4", ask(HV_ASK_KILL, "pid 4711"));
        SerialLogger::Log("[mini] ask 5\r\n"); show("said 5", ask(HV_ASK_KILL, "pid 4711"));
        SerialLogger::Log("[mini] ask 6\r\n"); show("said 6", ask(HV_ASK_KILL, "pid 4711"));
        show("said 7", ask(HV_ASK_KILL, "pid 4711"));
    }
    if (q == '2') {         // the three tiles
        say("a password is taken", password(200000, 0) == HV_SAID_YES);
        SerialLogger::Log("[mini] setup\r\n"); show("said setup", ask(HV_ASK_SETUP, ""));
        { const uint64_t v = Hyper::Call(HV_CALL_COUNT, HV_COUNT_WATER); show("water, 0.01 ms a picture", v & 0xFFFF); show("water, the dearest", v >> 16 & 0xFFFF); show("water, pictures a second", v >> 32 & 0xFFFF); }
        show("said setup again", ask(HV_ASK_SETUP, ""));
        show("spares", Hyper::Call(HV_CALL_COUNT, HV_COUNT_SPARES));
        say("there is a record", Hyper::Call(HV_CALL_RECORD, 0) == 1);
        for (uint32_t half = 0; half < 2; half++) {
            uint64_t r[16] = {}; r[0] = HV_CALL_RECORD; r[3] = 2 + half; Hyper::CallAll(r);
            static const uint8_t order[12] = { 1, 2, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
            for (int i = 0; i < 96; i++) ((volatile uint8_t*)0x1F00000)[half * 96 + i] = (uint8_t)(r[order[i / 8]] >> (i % 8 * 8));
        }
        SerialLogger::Log("[mini] record "); for (int i = 0; i < 24; i++) SerialLogger::LogHex64(((volatile uint64_t*)0x1F00000)[i]); SerialLogger::Log("\r\n");
        Hyper::Call(HV_CALL_RECORD, 1); say("and it is on the disk now", Hyper::Call(HV_CALL_RECORD, 0) == 0);
    }
    if (q == '2' || q == '3') {
        if (q == '3') show("a password from kurono, the same", password(200000, 0));
        SerialLogger::Log("[mini] ask 1\r\n"); show("said 1", ask(HV_ASK_COMMAND, "kpkg update"));
        SerialLogger::Log("[mini] another password\r\n"); show("said new", password(200000, 1));
        SerialLogger::Log("[mini] forgotten\r\n"); show("said rescue", ask(HV_ASK_RESCUE, ""));
        show("a password after the code", password(200000, 2)); SerialLogger::Log("[mini] back\r\n"); show("and back", password(200000, 0));
        SerialLogger::Log("[mini] scan\r\n"); wait_us(8000000);
    }
    if (q == '4') {         // two hundred, one after the other
        password(200000, 0); uint32_t yes = 0, busy = 0;
        for (int i = 0; i < g_rounds; i++) { SerialLogger::Log("[mini] ask\r\n"); uint64_t a; do a = ask(HV_ASK_FILES, "number"); while ((a & 0xFF) == HV_SAID_BUSY && ++busy); if ((a & 0xFF) == HV_SAID_YES) yes++; a = Hyper::Call(HV_CALL_COUNT, HV_COUNT_SPEED) >> 48; if (a > stop) stop = a; }
        show("tries that took longest to stop all cpus, 0.1 ms", stop);
        show("tries that were given up, a cpu did not stop in time", busy);
        say("no nmi of the hypervisor's own reached kurono", g_nmis == nmis);
        show("yes", yes); say("no clock went back", !g_back); show("longest jump on the other cpu, kcycles", g_jump / 1000);
    }
    if (q == '5') {         // two at once
        password(200000, 0); uint32_t one = 0, other = 0;
        for (int i = 0; i < 30; i++) {
            g_busy = 0; SerialLogger::Log("[mini] ask\r\n"); g_order = 5;
            for (int k = i * 40; k; k--) asm volatile("pause");
            uint64_t a = ask(HV_ASK_FILES, "this cpu"); while (!g_busy) asm volatile("pause");
            if ((a & 0xFF) == HV_SAID_YES) one++; if (((g_busy - 100) & 0xFF) == HV_SAID_YES) other++;
            if (((a & 0xFF) == HV_SAID_BUSY) + (((g_busy - 100) & 0xFF) == HV_SAID_BUSY) > 1) say("both busy", false);
        }
        say("no nmi of the hypervisor's own reached kurono", g_nmis == nmis);
        show("yes here", one); show("yes there", other);
    }
    if (q == '7' || q == '8') {       // no keyboard; nobody there
        password(200000, 0); SerialLogger::Log("[mini] ask\r\n");
        show(q == '7' ? "said without a keyboard" : "said", ask(HV_ASK_FILES, "x"));
    }
    if (q == '6') {         // the other cpu dies while a question is about to come
        password(200000, 0);
        uint32_t spin = (uint32_t)(now_tsc() >> 4) & 4095; g_order = 6; while (spin--) asm volatile("pause");
        ask(HV_ASK_FILES, "it dies"); for (;;) asm volatile("pause");
    }
}

enum { RBX_ = 3 };
#include "mini_guest.inc"

extern "C" void mini_main(uint64_t magic, uint64_t mbi) {
    const char* cmd = info(magic, mbi);
    const bool again = magic == 0x36D76289;
    if (again) SerialLogger::Log(g_changed == 0x11223344 ? "[mini] ok   started again with clean data\r\n" : "[mini] FAIL old data\r\n");
    g_changed = 0;
    if (again) g_next = 0x6000000;      // this toy does not read the memory map, so it steps over by itself
    uint32_t cpus = 1;
    bool on = false, guest = false; char die = 0, q = 0; bool skip = false, card = false, actest = false; bool spec_unsafe = false; bool int1test = false; bool vtest = false; int manymem = 0; bool noacpi = false, notvm = false; int spec_mode = 0;
    for (const char* p = cmd; *p; p++) {
        if (p[0] == 'n' && p[1] == '=') { cpus = (uint32_t)(p[2] - '0'); if (p[3] >= '0' && p[3] <= '9') cpus = cpus * 10 + (uint32_t)(p[3] - '0'); }
        if (p[0] == 'h' && p[1] == '=') on = p[2] == '1';
        if (p[0] == 'g' && p[1] == '=' && p > cmd && p[-1] == ' ') guest = p[2] == '1';
        if (p[0] == 's' && p[1] == '=' && p > cmd && p[-1] == ' ') skip = p[2] == '1';
        if (p[0] == 'i' && p[1] == '=' && p > cmd && p[-1] == ' ') { g_iommu = p[2] == '1'; card = p[2] != '0'; }
        if (p[0] == 't' && p[1] == '=' && p > cmd && p[-1] == ' ') die = p[2];
        if (p[0] == 'c' && p[1] == '=' && p > cmd && p[-1] == ' ') g_rounds = (p[2] - '0') * 10;
        if (p[0] == 'a' && p[1] == '=' && p > cmd && p[-1] == ' ') actest = p[2] == '1';
        if (p[0] == 'j' && p[1] == '=' && p > cmd && p[-1] == ' ') int1test = p[2] == '1';
        if (p[0] == 'v' && p[1] == '=' && p > cmd && p[-1] == ' ') vtest = p[2] == '1';
        if (p[0] == 'm' && p[1] == '=' && p > cmd && p[-1] == ' ') manymem = p[2] - '0';
        if (p[0] == 'o' && p[1] == '=' && p > cmd && p[-1] == ' ') noacpi = p[2] == '1';
        if (p[0] == 'z' && p[1] == '=' && p > cmd && p[-1] == ' ') notvm = p[2] == '1';
        if (p[0] == 'u' && p[1] == '=' && p > cmd && p[-1] == ' ') { spec_mode = p[2] - '0'; spec_unsafe = spec_mode != 0; }
        if (p[0] == 'q' && p[1] == '=' && p > cmd && p[-1] == ' ') q = p[2];
    }
    SerialLogger::Log("[mini] start\r\n");
    if (manymem) g_ram_many = manymem;
    if (noacpi) g_no_acpi = 1;
    if (notvm) g_hv_not_vm = 1;
    protections(!(actest || int1test));
    uint64_t h = (uint64_t)nmi_gate; g_idt[4] = (h & 0xFFFF) | (8ull << 16) | (0x8Eull << 40) | ((h >> 16 & 0xFFFF) << 48); g_idt[5] = h >> 32; gate(g_idt, 0x42, kick_gate);
    gate(g_idt, 6, ud_gate); gate(g_idt, 13, gp_gate); gate(g_idt, 1, int1_gate); gate(g_idt, 17, ac_gate); out8(0x21, 0xFF); out8(0xA1, 0xFF);
    struct __attribute__((packed)) { uint16_t l; uint64_t b; } idt = { 4095, (uint64_t)g_idt };
    asm volatile("lidt %0" :: "m"(idt));
    if (on) {
        static char hcmd[128];
        const char* base = again ? "kurono.hyper=1 kurono.hyper.hang=4 kurono.hyper.back=1" : "kurono.hyper=1 kurono.hyper.hang=4";
        int n = 0; while (base[n] && n < 120) hcmd[n] = base[n], n++;
        if (spec_mode == 1) { const char* more = " kurono.hyper.spec=unsafe"; for (int i = 0; more[i] && n < 127; i++) hcmd[n++] = more[i]; }
        if (spec_mode == 2) { const char* more = " kurono.hyper.spec=noclear"; for (int i = 0; more[i] && n < 127; i++) hcmd[n++] = more[i]; }
        if (spec_mode == 3) { const char* more = " kurono.hyper.spec=bhibit"; for (int i = 0; more[i] && n < 127; i++) hcmd[n++] = more[i]; }
        hcmd[n] = 0;
        g_spec_unsafe = spec_unsafe;
        g_spec_mode = spec_mode;
        Hyper::Start(hcmd);
    }
    if (again && on) SerialLogger::Log(Hyper::Guests() ? "[mini] ok   guests stay on after a new start\r\n" : "[mini] FAIL guests are off after a new start\r\n");
    if (again && on && vtest) {
        bool painted = false; for (int i = 0; i < 320 * 200; i += 97) if (g_detbuf[i]) painted = true;
        char txt[241]; for (int i = 0; i < 30; i++) { uint64_t v = Hyper::Call(HV_CALL_WHY, i); for (int k = 0; k < 8; k++) txt[i * 8 + k] = (char)(v >> (k * 8)); } txt[240] = 0;
        bool say = false; for (int i = 0; txt[i]; i++) if (txt[i] == 'h' && txt[i+1] == 'y' && txt[i+2] == 'p') say = true;
        const uint64_t kind = Hyper::Call(HV_CALL_COUNT, HV_COUNT_KIND);
        SerialLogger::Log(painted && say && kind == 4 ? "[mini] ok   the hypervisor's death reason was shown on the screen and kept for this start's log\r\n" : "[mini] FAIL hypervisor death reason\r\n");
    }
    for (uint32_t i = 0; i < (uint32_t)(tramp_end - tramp); i++) ((volatile uint8_t*)0x8000)[i] = tramp[i];
    uint64_t cr3; asm volatile("mov %%cr3,%0" : "=r"(cr3));
    *(volatile uint64_t*)0x9000 = cr3;
    asm volatile("sgdt (%0)" :: "r"(0x9008ull) : "memory");
    // s=1: the last cpu is left alone at first, like one that kurono does not use
    const uint32_t use = skip ? cpus - 1 : cpus;
    for (uint32_t i = 1; i < use; i++) if (!start_ap(i)) SerialLogger::Log("[mini] FAIL a cpu did not start\r\n");
    g_total = cpus;
    Hyper::Finish();
    if (on && cpus > 1 && !q && !guest && !actest && !int1test && !vtest && !noacpi && !notvm) {
        auto say = [](const char* w, bool ok) { SerialLogger::Log(ok ? "[mini] ok   " : "[mini] FAIL "); SerialLogger::Log(w); SerialLogger::Log("\r\n"); };
        g_order = 10; icr(1, 0x4400);
        for (int i = 0; i < 10000 && g_order != 0; i++) wait_us(10);
        const uint64_t t0 = Hyper::Call(HV_CALL_COUNT, HV_COUNT_CPU_BASE + (1u << 8) + 52);
        wait_us(2500000);
        const uint64_t t1 = Hyper::Call(HV_CALL_COUNT, HV_COUNT_CPU_BASE + (1u << 8) + 52);
        g_order = 11;
        for (int i = 0; i < 10000 && g_order != 12; i++) wait_us(10);
        say("the other cpu gets the timer exit while it runs with interrupts off", t1 > t0 && g_order == 12);
    }
    if (on && !q && !guest && !actest && !int1test && spec_mode == 2) {
        auto say = [](const char* w, bool ok) { SerialLogger::Log(ok ? "[mini] ok   " : "[mini] FAIL "); SerialLogger::Log(w); SerialLogger::Log("\r\n"); };
        const uint64_t a = Hyper::Call(HV_CALL_VM_CREATE), b = Hyper::Call(HV_CALL_VM_CREATE);
        say("without a way to clear the cpu buffers guests are refused every time", a == HV_BAD_CALL && b == HV_BAD_CALL);
    }
    if (on && !q && !guest && !actest && !int1test && (noacpi || notvm)) {
        auto say = [](const char* w, bool ok) { SerialLogger::Log(ok ? "[mini] ok   " : "[mini] FAIL "); SerialLogger::Log(w); SerialLogger::Log("\r\n"); };
        const uint64_t r0 = Hyper::Call(HV_CALL_COUNT, HV_COUNT_REFUSED);
        if (noacpi) {
            asm volatile("outw %0,%1" :: "a"((uint16_t)0x2400), "Nd"((uint16_t)0x1234));
            say("with no acpi table the pm1 port is not watched and the warning says so", Hyper::Call(HV_CALL_COUNT, HV_COUNT_REFUSED) == r0 && g_log_no_acpi);
        } else {
            asm volatile("outw %0,%1" :: "a"((uint16_t)0x2400), "Nd"((uint16_t)0x4004));
            say("outside a vm the emulator poweroff ports are not watched", Hyper::Call(HV_CALL_COUNT, HV_COUNT_REFUSED) == r0);
        }
    }
    if (on && !q && !guest && !actest && !int1test && manymem == 3) {
        auto say = [](const char* w, bool ok) { SerialLogger::Log(ok ? "[mini] ok   " : "[mini] FAIL "); SerialLogger::Log(w); SerialLogger::Log("\r\n"); };
        say("dropped usable ram entries are counted in the warning", g_log_ram_drop);
    }
    if (actest && on) { ac_test(); }
    if (int1test && on && !q && !guest) { int1_test(); }
    if (on && !q && !guest && !actest && !int1test) { xcr0_check(); dr6_check(); exc_check(); }
    if (!q && !guest && !actest && !vtest) Hyper::SelfTest();
    if (again) for (uint64_t i = 0; i < 4096; i++) if (((const uint8_t*)hyper_mbi)[i] && i == 0) SerialLogger::Log("[mini] ok   command line: "), SerialLogger::Log(cmd), SerialLogger::Log("\r\n");
    if (on && skip) {
        g_no_vmx = 0;
        SerialLogger::Log(start_ap(cpus - 1) && g_no_vmx == 1 ? "[mini] ok   a cpu started late is under it as well\r\n" : "[mini] FAIL a cpu outside\r\n");
    }
    if (on && cpus > 1 && !q && !guest) {
        // out of the hypervisor by INIT? it does not even stop. nmis at the same moment must
        // not end in "waiting for SIPI" with an event either
        uint64_t s0 = Hyper::Call(HV_CALL_COUNT, 4), r0 = Hyper::Call(HV_CALL_COUNT, HV_COUNT_REFUSED);
        const uint32_t was = g_up, seen = g_nmis;
        for (int k = 0; k < 300; k++) { icr(1, 0x4400); icr(1, 0xC500); icr(1, 0x8500); icr(1, 0x4608); }
        bool ok = g_up == was && g_nmis >= seen + 100 && Hyper::Call(HV_CALL_COUNT, 4) == s0 && Hyper::Call(HV_CALL_COUNT, HV_COUNT_REFUSED) >= r0 + 100;
        uint32_t n = g_nmis; icr(1, 0x4400); wait_us(20000);
        SerialLogger::Log(ok && g_nmis > n ? "[mini] ok   INIT and SIPI do not move a running cpu, and it still answers\r\n" : "[mini] FAIL INIT and SIPI\r\n");
    }
    if (guest && on) guests(cpus, die && !again);
    if (on && !q && !guest && !actest) spec_check(false);
    if (on && guest && !q) spec_check(true);
    if (card) device_checks();
    Hyper::LogCounts("at the end");
    bool big = false; for (const char* p = cmd; *p; p++) if (p[0] == 'r' && p[1] == '=' && p[2] == '2') big = true;       // r=2: 2560x1600
    if (on) { const uint16_t w = big ? 2560 : 1280, h = big ? 1600 : 800; mode(w, h); Hyper::Screen(pci(find(0x11111234), 0x10) & ~15u, w, h, w * 4u); }
    if (q && on) questions(q, cpus);
    if (vtest && on && !again) {
        mode(320, 200); Hyper::Screen((uint64_t)g_detbuf, 320, 200, 320 * 4u);
        for (int i = 0; i < 320 * 200; i++) g_detbuf[i] = 0;
        Hyper::Call(HV_CALL_DEAD, 1, 2);
    }
    if (die == '1') { struct __attribute__((packed)) { uint16_t l; uint64_t b; } z = { 0, 0 }; asm volatile("lidt %0; ud2" :: "m"(z)); }
    if (die == '2') asm volatile("mov %0,%%rsp; ud2" :: "r"(0x700000000000ull));        // no stack, empty gates: a real triple fault
    if (die == '3') Hyper::Died("a panic with a reason that is longer than one piece of twenty-four letters: heap corrupted near 0x1234");
    if (die == '4') { for (int k = 0; k < 6; k++) { Hyper::Beat(); wait_us(1000000); } SerialLogger::Log("[mini] now silent\r\n"); asm volatile("cli; 1: jmp 1b"); }
    if (die == '6') { Hyper::Beat(); Hyper::Leaving(); SerialLogger::Log("[mini] switched off, it did not take\r\n"); wait_us(8000000); SerialLogger::Log("[mini] ok   nobody woke me\r\n"); }
    if (die == '7') { icr(1, 0x4400); asm volatile("mov %0,%%rsp; ud2" :: "r"(0x700000000000ull)); }
    if (die == '8') { g_order = 1; icr(1, 0x4400); for (;;) asm volatile("pause"); }     // cpu 1 sends INIT to the boot cpu: a reset on many chipsets
    if (die == '9') {       // a hang, but cpu 1 keeps sending nmis: they must not hold the watch up
        Hyper::Beat(); wait_us(3000000); Hyper::Beat(); g_order = 2; icr(1, 0x4400); SerialLogger::Log("[mini] silent under nmis\r\n");
        asm volatile("cli; 1: jmp 1b");
    }
    if (die == '5') { icr(1, 0x4030); for (;;) asm volatile("pause"); }       // another cpu dies
    SerialLogger::Log("[mini] DONE\r\n");
    out8(0xF4, 0);
}

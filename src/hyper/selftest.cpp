#include "load.h"
#include "hyper.h"
#include "../kernel/pmm.h"
#include "../kernel/kimage.h"
#include "../kernel/kld_iommu.h"
#include "../drivers/serial.h"
#include "../proc/smp.h"
// kurono.hypertest=1: tries from kurono's side what the hypervisor must not allow, and
// measures what it costs. without kurono.hyper=1 only the costs, for comparison.

// a private idt for the moment of a try: a fault comes back here as a number
extern "C" uint8_t kernel_text_start[], kernel_text_end[], kernel_const_start[], kernel_const_end[], kernel_boot_start[], kernel_boot_zero[];
extern "C" int hyper_try(void (*fn)(uint64_t), uint64_t arg);
extern "C" void hyper_try_ud(); extern "C" void hyper_try_df(); extern "C" void hyper_try_gp(); extern "C" void hyper_try_pf();
extern "C" { uint64_t g_hyper_try_rsp = 0; }
asm(R"(
    .text
    .globl hyper_try, hyper_try_ud, hyper_try_df, hyper_try_gp, hyper_try_pf
hyper_try:
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    subq $8, %rsp
    movabsq $g_hyper_try_rsp, %rax
    movq %rsp, (%rax)
    movq %rdi, %rax
    movq %rsi, %rdi
    callq *%rax
    xorl %eax, %eax
3:  addq $8, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    ret
hyper_try_ud: movl $6, %eax
    jmp 4f
hyper_try_df: movl $8, %eax
    jmp 4f
hyper_try_gp: movl $13, %eax
    jmp 4f
hyper_try_pf: movl $14, %eax
4:  movabsq $g_hyper_try_rsp, %rcx
    movq (%rcx), %rsp
    jmp 3b
)");

namespace {
    struct __attribute__((packed)) Dtr { uint16_t lim; uint64_t base; };
    alignas(16) uint64_t g_try_idt[512];
    int g_bad, g_n;

    int attempt(void (*fn)(uint64_t), uint64_t arg) {
        uint64_t fl; asm volatile("pushfq; popq %0; cli" : "=r"(fl));
        Dtr old, mine;
        asm volatile("sidt %0" : "=m"(old));
        const uint64_t* src = (const uint64_t*)old.base;
        for (uint32_t i = 0; i < 512; i++) g_try_idt[i] = i < (old.lim + 1u) / 8 ? src[i] : 0;
        uint16_t cs; asm volatile("mov %%cs,%0" : "=r"(cs));
        auto put = [&](uint32_t v, void (*h)()) {
            uint64_t a = (uint64_t)h;
            g_try_idt[v * 2] = (a & 0xFFFF) | ((uint64_t)cs << 16) | (0x8Eull << 40) | ((a >> 16 & 0xFFFF) << 48);
            g_try_idt[v * 2 + 1] = a >> 32;
        };
        put(6, hyper_try_ud); put(8, hyper_try_df); put(13, hyper_try_gp); put(14, hyper_try_pf);
        mine.lim = 4095; mine.base = (uint64_t)g_try_idt;
        asm volatile("lidt %0" :: "m"(mine));
        int v = hyper_try(fn, arg);
        asm volatile("lidt %0" :: "m"(old));
        if (fl & 0x200) asm volatile("sti");
        return v;
    }
    void check(const char* what, uint64_t got, uint64_t want) {
        g_n++;
        if (got != want) g_bad++;
        SerialLogger::Log(got == want ? "[hypertest] ok   " : "[hypertest] FAIL "); SerialLogger::Log(what);
        if (got != want) { SerialLogger::Log(" got "); SerialLogger::LogHex64(got); SerialLogger::Log(" want "); SerialLogger::LogHex64(want); }
        SerialLogger::Log("\r\n");
    }
    uint64_t rdmsr(uint32_t m) { uint32_t a, d; asm volatile("rdmsr" : "=a"(a), "=d"(d) : "c"(m)); return ((uint64_t)d << 32) | a; }
    uint64_t tsc() { uint32_t a, d; asm volatile("lfence; rdtsc; lfence" : "=a"(a), "=d"(d)); return ((uint64_t)d << 32) | a; }

    volatile uint64_t g_sink;
    void t_vmxon(uint64_t) { uint64_t pa = 0x1000; asm volatile("vmxon %0" :: "m"(pa) : "cc"); }
    void t_vmread(uint64_t) { uint64_t v; asm volatile("vmread %1,%0" : "=r"(v) : "r"(0x681Eull) : "cc"); g_sink = v; }
    void t_rdmsr(uint64_t m) { g_sink = rdmsr((uint32_t)m); }
    void t_wrmsr(uint64_t m) { uint64_t v = rdmsr((uint32_t)m); asm volatile("wrmsr" :: "c"((uint32_t)m), "a"((uint32_t)v), "d"((uint32_t)(v >> 32))); }
    void t_set(uint64_t m) { asm volatile("wrmsr" :: "c"((uint32_t)m), "a"(0x1000u), "d"(0u)); }
    void t_xss(uint64_t v) { asm volatile("wrmsr" :: "c"(0xDA0u), "a"((uint32_t)v), "d"(0u)); }
    void t_apic(uint64_t add) { uint64_t v = rdmsr(0x1B) + add; asm volatile("wrmsr" :: "c"(0x1Bu), "a"((uint32_t)v), "d"((uint32_t)(v >> 32))); }
    void t_apic_off(uint64_t) { uint64_t v = rdmsr(0x1B) & ~0xC00ull; asm volatile("wrmsr" :: "c"(0x1Bu), "a"((uint32_t)v), "d"((uint32_t)(v >> 32))); }
    void t_vmxe(uint64_t) { uint64_t v; asm volatile("mov %%cr4,%0" : "=r"(v)); v |= 1ull << 13; asm volatile("mov %0,%%cr4" :: "r"(v)); }
    void t_read(uint64_t a) { g_sink = *(volatile uint64_t*)a; }
    void t_write(uint64_t a) { *(volatile uint64_t*)a = 0x4141414141414141ull; }
    void t_run(uint64_t a) { ((void (*)())a)(); }

    void t_cr4(uint64_t off) { uint64_t v; asm volatile("mov %%cr4,%0" : "=r"(v)); v &= ~off; asm volatile("mov %0,%%cr4" :: "r"(v)); }
    void t_cr0(uint64_t off) { uint64_t v; asm volatile("mov %%cr0,%0" : "=r"(v)); v &= ~off; asm volatile("mov %0,%%cr0" :: "r"(v)); }
    void t_nxe(uint64_t) { uint64_t v = rdmsr(0xC0000080) & ~(1ull << 11); asm volatile("wrmsr" :: "c"(0xC0000080u), "a"((uint32_t)v), "d"((uint32_t)(v >> 32))); }
    void t_lstar(uint64_t add) { uint64_t v = rdmsr(0xC0000082) + add; asm volatile("wrmsr" :: "c"(0xC0000082u), "a"((uint32_t)v), "d"((uint32_t)(v >> 32))); }
    void t_tsc(uint64_t v) { asm volatile("wrmsr" :: "c"(0x10u), "a"((uint32_t)v), "d"(0u)); }
    void t_adjust(uint64_t v) { asm volatile("wrmsr" :: "c"(0x3Bu), "a"((uint32_t)v), "d"(0u)); }

    // the seals and the protections that must stay on. tried through the direct map, the way
    // a bad write from a driver or an attacker with kernel rights would come.
    void sealed_checks() {
        uint64_t n0 = Hyper::Call(HV_CALL_COUNT, HV_COUNT_REFUSED), want = 0;
        const uint64_t code = (uint64_t)PMM::PhysToVirt(KernelPhysOf(kernel_text_start));
        const uint64_t cons = (uint64_t)PMM::PhysToVirt(KernelPhysOf(kernel_const_start));
        uint64_t c0 = *(volatile uint64_t*)code, k0 = *(volatile uint64_t*)cons;
        check("writing kurono's code faults", (uint64_t)attempt(t_write, code), 14);
        check("also in its last page", (uint64_t)attempt(t_write, (code + (uint64_t)(kernel_text_end - kernel_text_start) - 1) & ~7ull), 14);
        check("writing its constants faults", (uint64_t)attempt(t_write, cons), 14);
        check("running its constants faults", (uint64_t)attempt(t_run, cons), 14);
        check("and in the middle", (uint64_t)attempt(t_write, cons + (((uint64_t)(kernel_const_end - kernel_const_start) / 2) & ~7ull)), 14);
        check("the code is unchanged", *(volatile uint64_t*)code, c0);
        check("the constants are unchanged", *(volatile uint64_t*)cons, k0);
        Dtr idt; asm volatile("sidt %0" : "=m"(idt));
        check("writing the interrupt table faults", (uint64_t)attempt(t_write, (uint64_t)PMM::PhysToVirt(KernelPhysOf((void*)idt.base))), 14);
        // kurono's own page tables may stop some of these six before the ept does
        uint64_t mem = Hyper::Call(HV_CALL_COUNT, HV_COUNT_REFUSED) - n0;
        SerialLogger::Log("[hypertest] "); SerialLogger::LogDec((int)mem); SerialLogger::Log(" of 6 memory tries reached the hypervisor\r\n");
        n0 += mem;
        uint64_t cr0, cr4; asm volatile("mov %%cr0,%0; mov %%cr4,%1" : "=r"(cr0), "=r"(cr4));
        if (cr0 & (1u << 16)) { check("write protection stays on", (uint64_t)attempt(t_cr0, 1u << 16), 13); want++; }
        if (cr4 & (1u << 20)) { check("smep stays on", (uint64_t)attempt(t_cr4, 1u << 20), 13); want++; }
        if (cr4 & (1u << 21)) { check("smap stays on", (uint64_t)attempt(t_cr4, 1u << 21), 13); want++; }
        if (cr4 & (1u << 11)) { check("umip stays on", (uint64_t)attempt(t_cr4, 1u << 11), 13); want++; }
        check("another cr4 bit is kurono's business", (uint64_t)attempt(t_cr4, 1u << 7), 0);
        asm volatile("mov %0,%%cr4" :: "r"(cr4));
        if (rdmsr(0xC0000080) & (1u << 11)) { check("nx stays on", (uint64_t)attempt(t_nxe, 0), 13); want++; }
        if (rdmsr(0xC0000082)) {
            check("the system call entry stays", (uint64_t)attempt(t_lstar, 16), 13); want++;
            check("the same entry again is fine", (uint64_t)attempt(t_lstar, 0), 0);
        }
        check("each register try was seen", Hyper::Call(HV_CALL_COUNT, HV_COUNT_REFUSED), n0 + want);
        check("writing the tsc faults", (uint64_t)attempt(t_tsc, 0x1000), 13);
        check("moving tsc_adjust faults", (uint64_t)attempt(t_adjust, 12345), 13);
        check("zeroing tsc_adjust is fine", (uint64_t)attempt(t_adjust, 0), 0);
        const uint64_t good = (1024ull << 32) | 768;
        if (Hyper::OwnMemory()) check("a screen on its memory is refused", Hyper::Call(HV_CALL_SCREEN, Hyper::OwnMemory() - 4096, good, 4096), HV_BAD_CALL);
        check("a room on kurono's sealed code is refused", Hyper::Call(HV_CALL_ROOM, KernelPhysOf(kernel_text_start), 4096), HV_BAD_CALL);
        check("a room on kurono's constants is refused", Hyper::Call(HV_CALL_ROOM, KernelPhysOf(kernel_const_start), 4096), HV_BAD_CALL);
        { uint64_t u = 0; if (KldIommu::VtdUnits(&u, 1)) check("a room on the vt-d registers is refused", Hyper::Call(HV_CALL_ROOM, u & ~0xFFFull, 4096), HV_BAD_CALL); }
        check("a screen past the end is refused", Hyper::Call(HV_CALL_SCREEN, (1ull << 39) - 4096, good, 4096), HV_BAD_CALL);
        check("a screen on kurono's sealed code is refused", Hyper::Call(HV_CALL_SCREEN, KernelPhysOf(kernel_text_start), good, 4096), HV_BAD_CALL);
        { uint64_t u = 0; if (KldIommu::VtdUnits(&u, 1)) check("a screen on the vt-d registers is refused", Hyper::Call(HV_CALL_SCREEN, u & ~0xFFFFFull, good, 4096), HV_BAD_CALL); }
        check("a screen of odd size is refused", Hyper::Call(HV_CALL_SCREEN, 0xFD000000, ~0ull, 4096), HV_BAD_CALL);
        if (Hyper::DmaUnits()) {
            auto map = [](uint64_t what, uint64_t pa) { return Hyper::Call(HV_CALL_DMA_MAP, what | (1ull << 16), 0x100000, pa); };
            const uint64_t code_pa = KernelPhysOf(kernel_text_start), rw = 15 | (3 << 8);
            if (Hyper::OwnMemory()) {
                check("its memory cannot be given to a device", map(rw, Hyper::OwnMemory()), HV_BAD_CALL);
                check("nor its last page in a run", Hyper::Call(HV_CALL_DMA_MAP, rw | (4ull << 16), 0x100000, Hyper::OwnMemory() - 3 * 4096), HV_BAD_CALL);
            }
            check("nor kurono's code", map(rw, code_pa), HV_BAD_CALL);
            check("nor its constants, not even to read", map(15 | (1 << 8), KernelPhysOf(kernel_const_start)), HV_BAD_CALL);
            check("nor the way in for late cpus", map(rw, 0x7000), HV_BAD_CALL);
            check("nor kurono's start code", map(rw, KernelPhysOf(kernel_boot_start)), HV_BAD_CALL);
            uint64_t dmap = 0x8000000;
            while (Hyper::OwnMemory() && dmap + 0x200000 > Hyper::OwnMemory() && dmap < Hyper::OwnMemory() + Hyper::OwnBytes()) dmap += 0x400000;
            check("the domain of all devices cannot be changed", map(1 | (3 << 8), dmap), HV_BAD_CALL);
            check("no domain past the last", map(16 | (3 << 8), dmap), HV_BAD_CALL);
            check("no run past the limit", Hyper::Call(HV_CALL_DMA_MAP, rw | (513ull << 16), 0, dmap), HV_BAD_CALL);
            check("no address past the tables", Hyper::Call(HV_CALL_DMA_MAP, rw | (1ull << 16), ~0xFFFull, dmap), HV_BAD_CALL);
            check("ordinary memory can", map(rw, dmap), 0);
            check("and be taken back", Hyper::Call(HV_CALL_DMA_UNMAP, 15 | (1ull << 16), 0x100000), 1);
            check("a domain in use stays", (Hyper::Call(HV_CALL_DMA_ASSIGN, 0xFFFF, 15), Hyper::Call(HV_CALL_DMA_CLOSE, 15)), HV_BAD_CALL);
            check("a free one goes", (Hyper::Call(HV_CALL_DMA_ASSIGN, 0xFFFF, 1), Hyper::Call(HV_CALL_DMA_CLOSE, 15)), 0);
            uint64_t u = 0;
            if (KldIommu::VtdUnits(&u, 1)) {
                uint64_t t0 = Hyper::Call(HV_CALL_COUNT, HV_COUNT_TOUCHES);
                check("the vt-d registers are out of reach", (uint64_t)attempt(t_read, u), 14);
                check("and that was seen", Hyper::Call(HV_CALL_COUNT, HV_COUNT_TOUCHES), t0 + 1);
            }
        }
        check("no seal after the start", Hyper::Call(HV_CALL_SEAL, HV_SEAL_CONST, 0x5000000, 4096), HV_BAD_CALL);
    }

    void costs() {
        uint64_t best_id = ~0ull, best_call = ~0ull;
        for (int i = 0; i < 2000; i++) {
            uint32_t a = 0, b, c = 0, d;
            uint64_t t = tsc();
            asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
            t = tsc() - t; if (t < best_id) best_id = t;
            if (Hyper::Active()) { t = tsc(); Hyper::Call(HV_CALL_HELLO); t = tsc() - t; if (t < best_call) best_call = t; }
        }
        // the plain work: a loop without memory, then the same 128 mb filled twice (the first
        // time every page is new to the layers below)
        uint64_t t0 = tsc();
        for (uint64_t i = 0; i < 100000000ull; i++) asm volatile("" :: "r"(i));
        uint64_t spin = tsc() - t0, fill[2] = { 0, 0 };
        if (uint64_t big = PMM::AllocContiguous(32768)) {
            for (int k = 0; k < 2; k++) {
                t0 = tsc();
                uint64_t cnt = 128ull << 17; void* at = PMM::PhysToVirt(big);
                asm volatile("rep stosq" : "+c"(cnt), "+D"(at) : "a"(k) : "memory");
                fill[k] = tsc() - t0;
            }
            PMM::FreeContiguous(big, 32768);
        }
        SerialLogger::Log("[hypertest] kcycles: loop "); SerialLogger::LogDec((int)(spin / 1000));
        SerialLogger::Log(" fill-128mb "); SerialLogger::LogDec((int)(fill[0] / 1000));
        SerialLogger::Log(" again "); SerialLogger::LogDec((int)(fill[1] / 1000)); SerialLogger::Log("\r\n");
        // random walk over 64 mb: every step misses the tlb, the worst case for an ept
        const uint64_t bytes = 64ull << 20, n = bytes / 64;
        uint64_t raw = PMM::AllocContiguous(bytes >> 12), walk = 0, tl = 0;
        if (raw) {
            uint64_t* p = (uint64_t*)PMM::PhysToVirt(raw);
            uint64_t x = 1;
            for (uint64_t i = 0; i < n; i++) { p[i * 8] = ((i * 1103515245ull + 12345) & (n - 1)) * 8; }
            uint64_t at = 0, t = tsc();
            for (int i = 0; i < 2000000; i++) at = p[at];
            walk = (tsc() - t) / 20000; g_sink = at;
            // drop one translation and load it again
            t = tsc();
            for (int i = 0; i < 200000; i++) {
                x = x * 6364136223846793005ull + 1442695040888963407ull;
                uint64_t* q = p + ((x >> 33) & (n - 1)) * 8;
                asm volatile("invlpg (%0)" :: "r"(q)); g_sink = *q;
            }
            tl = (tsc() - t) / 200000;
            PMM::FreeContiguous(raw, bytes >> 12);
        }
        // single operations, best of many: which of them the layer makes dearer
        SerialLogger::Log("[hypertest] cycles each:");
        auto one = [](const char* name, auto op) {
            uint64_t best = ~0ull;
            for (int i = 0; i < 300; i++) { uint64_t t = tsc(); for (int k = 0; k < 16; k++) op(); t = (tsc() - t) / 16; if (t < best) best = t; }
            SerialLogger::Log(" "); SerialLogger::Log(name); SerialLogger::Log(" "); SerialLogger::LogDec((int)best);
        };
        alignas(64) static uint8_t s_area[4096];
        one("rdtsc", []() { asm volatile("rdtsc" ::: "eax", "edx"); });
        one("lock", []() { asm volatile("lock incq %0" : "+m"(g_sink)); });
        one("cli-sti", []() { asm volatile("pushfq; cli; popfq" ::: "memory", "cc"); });
        one("cr3", []() { uint64_t v; asm volatile("mov %%cr3,%0; mov %0,%%cr3" : "=r"(v) :: "memory"); });
        one("cr0-read", []() { uint64_t v; asm volatile("mov %%cr0,%0" : "=r"(v)); });
        one("cr0-ts", []() { uint64_t v; asm volatile("mov %%cr0,%0; bts $3,%0; mov %0,%%cr0; clts" : "=r"(v)); });
        one("fxsave", []() { asm volatile("fxsave %0; fxrstor %0" : "+m"(s_area)); });
        one("wrmsr-gs", []() { t_wrmsr(0xC0000102); });
        one("wrmsr-fs", []() { t_wrmsr(0xC0000100); });
        one("rdmsr-apicbase", []() { g_sink = rdmsr(0x1B); });
        one("apic-read", []() { g_sink = SMP::LapicRead(0x20); });
        one("apic-write", []() { SMP::LapicWrite(0x80, 0); });
        one("port80", []() { asm volatile("outb %%al,$0x80" :: "a"(0)); });
        SerialLogger::Log("\r\n");
        SerialLogger::Log("[hypertest] cycles: cpuid "); SerialLogger::LogDec((int)best_id);
        SerialLogger::Log(" call "); SerialLogger::LogDec(Hyper::Active() ? (int)best_call : 0);
        SerialLogger::Log(" random-load/100 "); SerialLogger::LogDec((int)walk);
        SerialLogger::Log(" invlpg+load "); SerialLogger::LogDec((int)tl); SerialLogger::Log("\r\n");
    }
}

void Hyper::SelfTest() {
    if (Active()) {
        g_bad = g_n = 0;
        uint32_t a = 1, b, c = 0, d;
        asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
        uint64_t cr4; asm volatile("mov %%cr4,%0" : "=r"(cr4));
        check("all cpus are under it", (Call(HV_CALL_HELLO) & 0xFFFFFFFF) >= SMP::CpuCount() && !Call(HV_CALL_COUNT, HV_COUNT_OUTSIDE), 1);
        check("cpuid says no vt-x", (c >> 5) & 1, 0);
        check("cpuid osxsave follows cr4", (c >> 27) & 1, (cr4 >> 18) & 1);
        check("cr4 shows no vmxe", (cr4 >> 13) & 1, 0);
        check("setting cr4.vmxe faults", (uint64_t)attempt(t_vmxe, 0), 13);
        check("vmxon is no instruction", (uint64_t)attempt(t_vmxon, 0), 6);
        check("vmread is no instruction", (uint64_t)attempt(t_vmread, 0), 6);
        check("vmx msr faults", (uint64_t)attempt(t_rdmsr, 0x480), 13);
        check("feature control says off and locked", rdmsr(0x3A), 1);
        check("feature control cannot be written", (uint64_t)attempt(t_wrmsr, 0x3A), 13);
        check("an msr nobody has faults", (uint64_t)attempt(t_rdmsr, 0x12345678), 13);
        uint64_t n0 = Call(HV_CALL_COUNT, HV_COUNT_MTRR);
        static const uint32_t writers[] = { 0x560u, 0x570u, 0x600u, 0x38Fu, 0x3F1u, 0x3F4u, 0x3F5u, 0x1D9u, 0x982u };
        for (uint32_t m : writers) check("an msr that makes the cpu write memory is refused", (uint64_t)attempt(t_set, m), 13);
        check("trace state through xrstors is refused", (uint64_t)attempt(t_xss, 0x100), 13);
        check("the apic cannot be moved", (uint64_t)attempt(t_apic, 0x100000), 13);
        check("the apic base as it is can be written", (uint64_t)attempt(t_apic, 0), 0);
        check("switching the apic off faults", (uint64_t)attempt(t_apic_off, 0), 13);
        check("and it is still on", (rdmsr(0x1B) & 0xC00) != 0, 1);
        check("another way into the kernel is refused", (uint64_t)attempt(t_set, 0x176), 13);
        a = 7; c = 0; asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
        check("cpuid shows no processor trace", (b >> 25) & 1, 0);
        check("mtrr write does not fault", (uint64_t)attempt(t_wrmsr, 0x2FF), 0);
        check("and is counted", Call(HV_CALL_COUNT, HV_COUNT_MTRR), n0 + 1);
        if (OwnMemory()) {      // not known to a kurono that was started again
        n0 = Call(HV_CALL_COUNT, HV_COUNT_TOUCHES);
        const uint64_t own = (uint64_t)PMM::PhysToVirt(OwnMemory());
        check("reading its code faults", (uint64_t)attempt(t_read, own), 14);
        check("writing its code faults", (uint64_t)attempt(t_write, own), 14);
        check("writing its last page faults", (uint64_t)attempt(t_write, own + OwnBytes() - 8), 14);
        check("the way in for late cpus cannot be changed", (uint64_t)attempt(t_write, (uint64_t)PMM::PhysToVirt(0x7000)), 14);
        check("running it faults", (uint64_t)attempt(t_run, own), 14);
        check("the memory before it is kurono's", (uint64_t)attempt(t_read, own - 8), 0);
        check("the memory after it is kurono's", (uint64_t)attempt(t_read, own + OwnBytes()), 0);
        check("each try was seen", Call(HV_CALL_COUNT, HV_COUNT_TOUCHES), n0 + 5);
        }
        check("an unknown call is refused", Call(77, 1, 2, 3), HV_BAD_CALL);
        check("a count out of range is refused", Call(HV_CALL_COUNT, 0xFFFFFFFFFFull), HV_BAD_CALL);
        sealed_checks();
        SerialLogger::Log(g_bad ? "[hypertest] FAILED " : "[hypertest] PASS "); SerialLogger::LogDec(g_n - g_bad);
        SerialLogger::Log("/"); SerialLogger::LogDec(g_n); SerialLogger::Log("\r\n");
    }
    costs();
}

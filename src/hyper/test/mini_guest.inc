// g=1: guests beside this toy, and everything a bad kurono could try with their calls. each try must be
// refused or do no harm; the hypervisor must be there afterwards.
extern "C" const uint8_t guest_code[], guest_code_end[];
namespace {
struct alignas(4096) Page : HvVcpu {}; Page g_st[4];
alignas(0x200000) uint8_t g_mem[3][0x200000];           // code and counters at 0x1000 and 0x2000, a page to take away at 0x5000
volatile uint64_t g_job_a, g_job_b; volatile uint32_t g_job_run, g_job_done;
void (*volatile g_job)();
int g_gbad;

void gsay(const char* w, bool ok) { if (!ok) g_gbad++; SerialLogger::Log(ok ? "[guest] ok   " : "[guest] FAIL "); SerialLogger::Log(w); SerialLogger::Log("\r\n"); }
void gnum(const char* w, uint64_t v) { SerialLogger::Log("[guest] "); SerialLogger::Log(w); SerialLogger::Log(" "); SerialLogger::LogDec((int)v); SerialLogger::Log("\r\n"); }
uint64_t gc(uint64_t nr, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0, uint64_t* s = nullptr) { return Hyper::Call(nr, a, b, c, s); }
bool no(uint64_t v) { return v == HV_BAD_CALL; }
void put(HvVcpu& p, uint32_t i, uint64_t v) { p.f[i] = v; p.dirty |= 1ull << i; }
uint64_t gmsr(uint32_t m) { uint32_t a, d; asm volatile("rdmsr" : "=a"(a), "=d"(d) : "c"(m)); return (uint64_t)d << 32 | a; }

// real mode at off in the code page
void power_on(HvVcpu& p, uint32_t off) {
    for (uint32_t i = 0; i < sizeof(p) / 8; i++) ((volatile uint64_t*)&p)[i] = 0;
    for (uint32_t s = 0; s < 8; s++) { put(p, VF_ES_SEL + s, 0); put(p, VF_ES_BASE + s, 0); put(p, VF_ES_LIM + s, 0xFFFF); put(p, VF_ES_AR + s, s == 1 ? 0x9B : s == 6 ? 0x10000 : s == 7 ? 0x8B : 0x93); }
    put(p, VF_GDTR_BASE, 0); put(p, VF_IDTR_BASE, 0); put(p, VF_GDTR_LIM, 0xFFFF); put(p, VF_IDTR_LIM, 0x3FF);
    put(p, VF_CR0, 0x30); put(p, VF_CR0_SHADOW, 0x30); put(p, VF_CR3, 0); put(p, VF_CR4, 0); put(p, VF_CR4_SHADOW, 0); put(p, VF_EFER, 0); put(p, VF_DR7, 0x400);
    put(p, VF_CR0_MASK, 0); put(p, VF_CR4_MASK, 0); put(p, VF_PEND_DBG, 0); put(p, VF_SYSENTER_CS, 0); put(p, VF_SYSENTER_ESP, 0); put(p, VF_SYSENTER_EIP, 0);
    put(p, VF_RSP, 0x7000); put(p, VF_RIP, 0x1000 + off); put(p, VF_RFLAGS, 2); put(p, VF_ACTIVITY, 0); put(p, VF_INTERRUPTIBILITY, 0);
    put(p, VF_PROC, 0); put(p, VF_ENTRY_CTL, 0); put(p, VF_ENTRY_INTR, 0); put(p, VF_TIMER, 0xFFFFFFFF); put(p, VF_TSC_OFFSET, 0);
}
void fill(uint32_t k) {
    for (uint32_t i = 0; i < 0x8000; i++) g_mem[k][i] = 0;
    for (uint32_t i = 0; i < (uint32_t)(guest_code_end - guest_code); i++) g_mem[k][0x1000 + i] = guest_code[i];
}
volatile uint32_t& cell(uint32_t k, uint32_t at) { return *(volatile uint32_t*)&g_mem[k][at]; }
// runs until something else than an interrupt or the end of its stay
uint32_t go(uint64_t h, HvVcpu& p, uint64_t* ret = nullptr) {
    for (int i = 0; i < 100000; i++) {
        const uint64_t r = gc(HV_CALL_CPU_RUN, h);
        if (ret) *ret = r;
        if (r) return 0xFFFF;
        const uint32_t w = (uint32_t)p.x[VX_REASON];
        if (w != 1 && w != 52) return w;
        asm volatile("sti; nop; cli");
    }
    return 0xFFFE;
}
void skip(HvVcpu& p) { put(p, VF_RIP, p.f[VF_RIP] + p.x[VX_LEN]); put(p, VF_INTERRUPTIBILITY, 0); }
uint64_t refused_with(uint64_t h, HvVcpu& p, uint32_t f, uint64_t v) {
    const uint64_t was = p.f[f]; put(p, f, v);
    uint64_t s = 0; const uint64_t r = gc(HV_CALL_CPU_RUN, h, 0, 0, &s);
    put(p, f, was);
    return r == HV_RUN_REFUSED && s == f;
}
uint64_t mapped(uint64_t vm, uint64_t n, uint64_t gpa, uint64_t pa) { return gc(HV_CALL_VM_MAP, vm | n << 32, gpa, pa); }
uint64_t mapped_large(uint64_t vm, uint64_t n, uint64_t gpa, uint64_t pa) { return gc(HV_CALL_VM_MAP, vm | n << 32, gpa | HV_MAP_LARGE, pa); }

void job_loop() { while (g_job_run) { gc(HV_CALL_CPU_RUN, g_job_a); g_job_b++; asm volatile("sti; nop; cli"); } gc(HV_CALL_CPU_PUT, g_job_a); }
void job_flip() {       // changes the page all the time while the other cpu runs it
    HvVcpu& p = g_st[0]; uint64_t x = 88172645463325252ull;
    while (g_job_run) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; const uint32_t i = x >> 40 & 63; const uint32_t k = i < VF_COUNT ? i : VF_CR4; const uint64_t was = p.f[k]; p.f[k] = (x & 1) ? 0 : (x & 2) ? 1ull << (x >> 20 & 63) : x; p.dirty = 1ull << k; p.msr[2] = x; for (uint32_t n = x >> 30 & 255; n; n--) asm volatile("pause"); p.msr[2] = 0; p.f[k] = was; for (uint32_t n = x >> 38 & 255; n; n--) asm volatile("pause"); g_job_b++; }
}
void job_vmdie() { for (;;) gc(HV_CALL_CPU_RUN, g_job_a); }
void start_job(uint32_t cpu, void (*f)()) { g_job = f; g_job_run = 1; g_job_done = 0; g_job_b = 0; __atomic_store_n(&g_order, 9u, __ATOMIC_SEQ_CST); icr(cpu, 0x4400); while (g_order == 9) asm volatile("pause"); }
void end_job() { g_job_run = 0; while (!g_job_done) asm volatile("pause"); }
}
static void guest_job() { g_job(); g_job_done = 1; }

static void guests(uint32_t cpus, bool die) {
    const uint64_t pages0 = gc(HV_CALL_COUNT, HV_COUNT_GUEST_PAGES);
    fill(0); fill(1);
    uint64_t vm = gc(HV_CALL_VM_CREATE), vm2 = gc(HV_CALL_VM_CREATE);
    gsay("two guests", !no(vm) && !no(vm2) && vm != vm2);
    const uint64_t pages1 = gc(HV_CALL_COUNT, HV_COUNT_GUEST_PAGES);
    const uint64_t own = Hyper::OwnMemory(), code = (uint64_t)kernel_text_start, ram = (uint64_t)g_mem[0], ram2 = (uint64_t)g_mem[1];

    // memory
    if (own) {
        gsay("ring -1's memory is refused", no(mapped(vm, 1, 0x100000 | 7, own)));
        gsay("and its last page at the end of a run", no(mapped(vm, 4, 0x100000 | 7, own - 3 * 4096)));
        gsay("and its end, read only", no(mapped(vm, 1, 0x100000 | 1, own + Hyper::OwnBytes() - 4096)));
        gsay("and as a large page", no(mapped(vm, 512, 0x200000 | 7, own)));
        gsay("and as a state page", no(gc(HV_CALL_CPU_CREATE, vm, own + 0x5000, 0x42)));
    }
    gsay("kurono's sealed code is refused", no(mapped(vm, 1, 0x100000 | 1, code)));
    gsay("and as a state page", no(gc(HV_CALL_CPU_CREATE, vm, code, 0x42)));
    gsay("the way in for late cpus is refused", no(mapped(vm, 1, 0x100000 | 1, 0x7000)));
    gsay("kurono's sealed constants are refused", no(mapped(vm, 1, 0x100000 | 1, (uint64_t)kernel_const_start)));
    { struct __attribute__((packed)) { uint16_t l; uint64_t b; } idt; asm volatile("sidt %0" : "=m"(idt));
      gsay("kurono's sealed interrupt table is refused", no(mapped(vm, 1, 0x100000 | 1, idt.b))); }
    gsay("the interrupt controller is refused", no(mapped(vm, 1, 0x100000 | 3, 0xFEE00000)) && no(mapped(vm, 1, 0x100000 | 3, 0xFEC00000)));
    if (g_iommu) gsay("the vt-d registers are refused", no(mapped(vm, 1, 0x100000 | 3, 0xFED90000)));
    gsay("addresses that wrap are refused", no(mapped(vm, 512, 0x100000 | 7, ~0xFFFull)) && no(mapped(vm, 2, 0x100000 | 7, 0ull - 4096)) && no(mapped(vm, 1, 0x100000 | 7, 1ull << 52)) && no(mapped(vm, 2, ~0xFFFull | 7, ram)) && no(mapped(vm, 1, (1ull << 47) | 7, ram)));
    gsay("a range across the end of the guest address space is refused", no(mapped(vm, 2, ((1ull << 40) - 4096) | 7, ram)));
    gsay("no pages, too many, no rights to read, odd addresses", no(mapped(vm, 0, 0x100000 | 7, ram)) && no(mapped(vm, 513, 0x100000 | 7, ram)) && no(mapped(vm, 0xFFFFFFFF, 0x100000 | 7, ram)) && no(mapped(vm, 1, 0x100000 | 2, ram)) && no(mapped(vm, 1, 0x100000 | 15, ram)) && no(mapped(vm, 1, 0x100000 | 7, ram + 8)));
    gsay("a guest that is none", no(mapped(3, 1, 0x100000 | 7, ram)) && no(mapped(vm + 256, 1, 0x100000 | 7, ram)) && no(mapped(0xFF, 1, 0x100000 | 7, ram)));
    gsay("nothing of all this left a trace but empty tables", gc(HV_CALL_COUNT, HV_COUNT_GUEST_PAGES) <= pages1 + 6);

    gsay("memory above the firmware's ram is refused", no(mapped(vm, 1, 0x100000 | 7, 0x20000000ull)) && no(mapped(vm, 1, 0x100000 | 7, 0x200000000ull)));
    if (g_ram_many == 1) gsay("a usable ram entry past the first 32 is lent", mapped(vm, 1, 0x10000000 | 7, 0x0F000000ull) == 0);
    if (g_ram_many == 2) gsay("a 2 mb piece across two joined entries is lent", mapped_large(vm, 512, 0x10000000 | 7, 0x00A00000ull) == 0);
    gsay("ordinary memory is taken", mapped(vm, 8, 7, ram) == 0);
    gsay("the same again is fine, something else over it is not", mapped(vm, 8, 7, ram) == 0 && no(mapped(vm, 1, 7, ram + 0x9000)) && no(mapped(vm, 1, 1, ram)));
    // the size kurono asks for is the size the guest gets: 2 mb only when asked and aligned
    gsay("a misaligned or short large page is refused", no(gc(HV_CALL_VM_MAP, vm | 512ull << 32, 0x200000 | HV_MAP_LARGE | 7, ram + 0x1000)) && no(gc(HV_CALL_VM_MAP, vm | 1ull << 32, 0x200000 | HV_MAP_LARGE | 7, ram)));
    gsay("a large page is taken when asked", mapped_large(vm, 512, 0x200000 | 7, ram) == 0);
    if (gc(HV_CALL_COUNT, HV_COUNT_SPEC) & 4) {
        gsay("a part of a large page cannot go", no(gc(HV_CALL_VM_UNMAP, vm | 1ull << 32, 0x200000 | 1)) && no(gc(HV_CALL_VM_UNMAP, vm | 1ull << 32, 0x201000 | 1)));
        gsay("the whole large page goes", gc(HV_CALL_VM_UNMAP, vm | 512ull << 32, 0x200000 | 1) == 512);
    } else {
        gsay("an executable large page is split where the cpu has the itlb bug", gc(HV_CALL_VM_UNMAP, vm | 1ull << 32, 0x200000 | 1) == 1 && gc(HV_CALL_VM_UNMAP, vm | 511ull << 32, 0x201000 | 1) == 511);
    }
    gsay("without the flag it is page by page", mapped(vm, 512, 0x400000 | 7, ram2) == 0 && gc(HV_CALL_VM_UNMAP, vm | 1ull << 32, 0x400000 | 1) == 1 && gc(HV_CALL_VM_UNMAP, vm | 511ull << 32, 0x401000 | 1) == 511);

    HvVcpu& p = g_st[0]; power_on(p, 0);
    uint64_t h = gc(HV_CALL_CPU_CREATE, vm, (uint64_t)&p, 0x42);
    gsay("a guest cpu", !no(h));
    if (no(h)) return;
    const uint64_t lstar = gmsr(0xC0000082), star = gmsr(0xC0000081); uint64_t cr0; asm volatile("mov %%cr0,%0" : "=r"(cr0));
    asm volatile("wrmsr" :: "c"(0xC0000102u), "a"(0x12345000u), "d"(0)); asm volatile("mov %0,%%cr2" :: "r"(0x777000ull));
    p.msr[0] = 0x5555000; p.msr[1] = 0x23001000000000ull; p.msr[2] = 0xFFFFFFFF81000000ull; p.cr2 = 0x999000; p.r[RBX_] = 0xB0B0B0B0;
    uint32_t w = go(h, p); gsay("it runs: cpuid comes out", w == 10 && p.f[VF_RIP] > 0x1000 && p.x[VX_LEN] == 2 && p.r[RBX_] == 0xB0B0B0B0);
    if (w != 10) { SerialLogger::LogHex64(p.x[VX_REASON]); SerialLogger::Log(" "); SerialLogger::LogHex64(p.x[VX_QUAL]); SerialLogger::Log("\r\n"); return; }
    uint64_t cr2; asm volatile("mov %%cr2,%0" : "=r"(cr2));
    gsay("kurono's own registers are untouched", gmsr(0xC0000082) == lstar && gmsr(0xC0000081) == star && gmsr(0xC0000102) == 0x12345000 && cr2 == 0x777000 && p.msr[0] == 0x5555000 && p.cr2 == 0x999000);
    skip(p); w = go(h, p); gsay("a port comes out, no guest reaches a real one", w == 30 && (p.x[VX_QUAL] >> 16) == 0x80 && (p.r[0] & 0xFF) == 0x5A);
    skip(p); w = go(h, p); gsay("hlt comes out", w == 12);
    skip(p); w = go(h, p); gsay("caches off comes out", w == 28);
    uint64_t now0; asm volatile("mov %%cr0,%0" : "=r"(now0)); gsay("and did not happen", now0 == cr0);
    put(p, VF_CR0, 0x60000030); put(p, VF_CR0_SHADOW, 0x60000030);
    skip(p); w = go(h, p); asm volatile("mov %%cr0,%0" : "=r"(now0)); gsay("nor when kurono writes it itself", w == 32 && now0 == cr0);
    gsay("a write to the system call entry comes out", (uint32_t)p.r[1] == 0xC0000082);
    skip(p); w = go(h, p); gsay("so does the apic's address", w == 31 && p.r[1] == 0x1B);
    skip(p); w = go(h, p); gsay("a page that is not there comes out with its address", w == 48 && p.x[VX_GPA] == 0x9000);
    gsay("the page can come now", mapped(vm, 1, 0x9000 | 7, ram + 0x9000) == 0 && go(h, p) == 12 && cell(0, 0x9000) == 0x600D600D);
    gsay("all fields on request", gc(HV_CALL_CPU_READ, h) == 0 && p.f[VF_CS_LIM] == 0xFFFF && p.f[VF_RSP] == 0x7000);

    // what a state page may say
    power_on(p, 0);
    gsay("cr4 with vt-x, smx, or something unknown", refused_with(h, p, VF_CR4, 1u << 14) && refused_with(h, p, VF_CR4, 1ull << 32) && refused_with(h, p, VF_CR4, 1u << 23) && refused_with(h, p, VF_CR4, ~0ull));
    gsay("cr0 past 32 bits, svm in efer", refused_with(h, p, VF_CR0, 1ull << 40) && refused_with(h, p, VF_EFER, 1u << 12));
    gsay("asleep until SIPI, where no stop signal reaches", refused_with(h, p, VF_ACTIVITY, 3) && refused_with(h, p, VF_ACTIVITY, 2) && refused_with(h, p, VF_ACTIVITY, ~0ull));
    gsay("blocked as in system management mode", refused_with(h, p, VF_INTERRUPTIBILITY, 4));
    gsay("events of a kind there is not", refused_with(h, p, VF_ENTRY_INTR, 0x80000700) && refused_with(h, p, VF_ENTRY_INTR, 0x80000100) && refused_with(h, p, VF_ENTRY_INTR, 1ull << 63 | 1u << 31));
    p.dirty |= 1ull << 63; uint64_t s = 0; gsay("a field that does not exist", gc(HV_CALL_CPU_RUN, h, 0, 0, &s) == HV_RUN_REFUSED); p.dirty &= ~(1ull << 63);
    p.msr[2] = 0x8000000000000000ull; gsay("a system call entry that is no address", gc(HV_CALL_CPU_RUN, h) == HV_RUN_REFUSED && gmsr(0xC0000082) == lstar);
    p.msr[2] = 0; p.msr[0] = 0x4000000000000000ull; gsay("a kernel gs that is no address", gc(HV_CALL_CPU_RUN, h) == HV_RUN_REFUSED && gmsr(0xC0000102) == 0x12345000); p.msr[0] = 0;
    put(p, VF_CS_AR, 0); (void)gc(HV_CALL_CPU_RUN, h); gsay("nonsense in a segment: the entry fails, nothing else", p.x[VX_REASON] >> 31 & 1);
    power_on(p, 0); gsay("and it runs again when repaired", go(h, p) == 10);
    gsay("the capability call shows vt-x numbers only", no(gc(HV_CALL_VM_CAP, 0xC0000082)) && no(gc(HV_CALL_VM_CAP, 0x3A)) && no(gc(HV_CALL_VM_CAP, 0x491)) && !no(gc(HV_CALL_VM_CAP, 0x480)));
    // a guest's #db loop is intercepted and handed back to the guest
    {
        fill(0);
        static const uint8_t dh[] = { 0x66,0xFF,0x06,0x04,0x20, 0x55, 0x89,0xE5, 0x81,0x66,0x06,0xFF,0xFE, 0x5D, 0xCF };
        for (uint32_t i = 0; i < sizeof(dh); i++) g_mem[0][0x400 + i] = dh[i];
        g_mem[0][4] = 0x00; g_mem[0][5] = 0x04; g_mem[0][6] = 0; g_mem[0][7] = 0;
        cell(0, 0x2004) = 0; cell(0, 0x2008) = 0;
        power_on(p, 0x1A0);
        int ex = 0; uint32_t w2 = 0xFFFF;
        for (int i = 0; i < 1000; i++) {
            uint64_t sec = 0; const uint64_t rr = gc(HV_CALL_CPU_RUN, h, 0, 0, &sec);
            if (rr) { w2 = 0xFFFF; break; }
            w2 = (uint32_t)p.x[VX_REASON];
            if (w2 == 0 && ((p.x[VX_INTR] >> 8) & 7) == 3 && (p.x[VX_INTR] & 0xFF) == 1) {
                ex++; put(p, VF_ENTRY_INTR, 0x80000301ull);
                continue;
            }
            if (w2 == 1 || w2 == 52) { asm volatile("sti; nop; cli"); continue; }
            break;
        }
        gsay("a guest's debug exception loop is intercepted and goes back to it", w2 == 10 && ex == 40 && cell(0, 0x2004) == 40);
        // the qualification of a #db has the dr6 bits (BS for a single step)
        { fill(0);
          static const uint8_t dh2[] = { 0x66,0xFF,0x06,0x04,0x20, 0x55, 0x89,0xE5, 0x81,0x66,0x06,0xFF,0xFE, 0x5D, 0xCF };
          for (uint32_t i = 0; i < sizeof(dh2); i++) g_mem[0][0x400 + i] = dh2[i];
          g_mem[0][4] = 0x00; g_mem[0][5] = 0x04; g_mem[0][6] = 0; g_mem[0][7] = 0;
          cell(0, 0x2004) = 0; cell(0, 0x2008) = 0; power_on(p, 0x1A0); int got = 0; bool qok = false;
          for (int i = 0; i < 1000 && got < 40; i++) { uint64_t rr = gc(HV_CALL_CPU_RUN, h); if (rr) break; uint32_t w3 = (uint32_t)p.x[VX_REASON];
            if (w3 == 0 && ((p.x[VX_INTR] >> 8) & 7) == 3 && (p.x[VX_INTR] & 0xFF) == 1) { got++; if (p.x[VX_QUAL] & (1u << 14)) qok = true; put(p, VF_ENTRY_INTR, 0x80000301ull); continue; }
            if (w3 == 1 || w3 == 52) { asm volatile("sti; nop; cli"); continue; } break; }
          gsay("a guest's #db qualification carries the dr6 bits", got == 40 && qok); }
        fill(0); power_on(p, 0); mapped(vm, 8, 7, ram);
    }
    {
        // mwait, monitor, rdpmc and wbinvd come out instead of sleeping or reading host counters
        uint32_t wm;
        power_on(p, 0x1C0); wm = go(h, p); gsay("mwait comes out", wm == 36 && p.x[VX_LEN] == 3);
        power_on(p, 0x1D0); wm = go(h, p); gsay("monitor comes out", wm == 39 && p.x[VX_LEN] == 3);
        power_on(p, 0x1E0); wm = go(h, p); gsay("rdpmc comes out", wm == 15 && p.x[VX_LEN] == 2);
        const uint64_t cap = gc(HV_CALL_VM_CAP, 0x48B);
        if ((cap >> 32) & (1u << 6)) { power_on(p, 0x1F0); wm = go(h, p); gsay("wbinvd comes out", wm == 54 && p.x[VX_LEN] == 3); }
        else gsay("wbinvd is not offered here, not tried", true);
        fill(0); power_on(p, 0); mapped(vm, 8, 7, ram);
    }

    // a guest that wants to keep the cpu
    power_on(p, 0x100); put(p, VF_INTERRUPTIBILITY, 8);
    uint64_t t = now_tsc(); uint64_t r = gc(HV_CALL_CPU_RUN, h); t = now_tsc() - t;
    gsay("a guest that never stops and blocks nmis comes back", r == 0 && (p.x[VX_REASON] == 52 || p.x[VX_REASON] == 1)); gnum("after ms (3 ghz)", t / 3000000);
    power_on(p, 0x180); gsay("a guest's triple fault is its own", go(h, p) == 2);
    power_on(p, 0); t = 0; { uint64_t best = ~0ull; for (int i = 0; i < 2000; i++) { put(p, VF_RIP, 0x1000 + 6); const uint64_t a = now_tsc(); gc(HV_CALL_CPU_RUN, h); const uint64_t b = now_tsc() - a; if (p.x[VX_REASON] == 10 && b < best) best = b; } gnum("cycles for one stay with a cpuid", best); }
    { uint64_t best = ~0ull; for (int i = 0; i < 2000; i++) { const uint64_t a = now_tsc(); gc(HV_CALL_HELLO); const uint64_t b = now_tsc() - a; if (b < best) best = b; } gnum("cycles for an empty call", best); }

    // handles
    HvVcpu& p2 = g_st[1]; power_on(p2, 0);
    gsay("its own memory for the second guest", mapped(vm2, 8, 7, ram2) == 0);
    uint64_t h2 = gc(HV_CALL_CPU_CREATE, vm2, (uint64_t)&p2, 0x42);
    {
        const uint64_t ibA = gc(HV_CALL_COUNT, HV_COUNT_IBPB);
        power_on(p, 0); go(h, p);
        const uint64_t ibB = gc(HV_CALL_COUNT, HV_COUNT_IBPB);
        power_on(p2, 0); go(h2, p2); power_on(p2, 0); go(h2, p2);
        const uint64_t ibC = gc(HV_CALL_COUNT, HV_COUNT_IBPB);
        power_on(p, 0); go(h, p);
        const uint64_t ibD = gc(HV_CALL_COUNT, HV_COUNT_IBPB);
        gsay("ibpb is issued when a guest is entered and again on return to kurono", ibB - ibA == 2 && ibC - ibB == 4 && ibD - ibC == 2);
    }
    gsay("both guests take turns on one cpu", go(h2, p2) == 10 && (power_on(p, 0), go(h, p) == 10) && (skip(p2), go(h2, p2) == 30) && (skip(p), go(h, p) == 30));
    gsay("a guest with a cpu does not go", no(gc(HV_CALL_VM_DESTROY, vm2)));
    gsay("the cpu goes, once", gc(HV_CALL_CPU_DESTROY, h2) == 0 && no(gc(HV_CALL_CPU_DESTROY, h2)));
    gsay("a freed cpu does not run", no(gc(HV_CALL_CPU_RUN, h2)) && no(gc(HV_CALL_CPU_READ, h2)) && no(gc(HV_CALL_CPU_PUT, h2)));
    power_on(p2, 0); const uint64_t h3 = gc(HV_CALL_CPU_CREATE, vm2, (uint64_t)&p2, 0x42);
    gsay("nor when its place is taken again", !no(h3) && h3 != h2 && no(gc(HV_CALL_CPU_RUN, h2)) && go(h3, p2) == 10);
    gsay("handles past the end", no(gc(HV_CALL_CPU_RUN, 48)) && no(gc(HV_CALL_CPU_RUN, 255)) && no(gc(HV_CALL_CPU_RUN, h | 1ull << 32)) && no(gc(HV_CALL_CPU_RUN, ~0ull)));

    if (cpus > 1) {
        // one guest cpu on two
        fill(0); power_on(p, 0x100); put(p, VF_TIMER, 0xFFFFFFFF);
        gc(HV_CALL_CPU_PUT, h); g_job_a = h; start_job(1, job_loop); wait_us(3000);
        bool ok = true; uint32_t nbusy = 0, nelse = 0;
        for (int i = 0; i < 20000; i++) { const uint64_t x = gc(HV_CALL_CPU_RUN, h); if (x == HV_RUN_BUSY) nbusy++; else if (x == HV_RUN_ELSEWHERE) nelse++; else if (!no(x)) ok = false; }
        gsay("a guest cpu that runs elsewhere does not run here too, and busy is its own answer", ok && g_job_b && nbusy > 0 && nelse > 0);
        gsay("nor is it destroyed or read from here", gc(HV_CALL_CPU_DESTROY, h) == HV_RUN_BUSY && gc(HV_CALL_CPU_READ, h, 0, 0, nullptr) != 0);
        // the page is taken away under a running guest; written only after the call came back
        bool stale = false; uint64_t worst = 0, sum = 0; int n = 0;
        for (int i = 0; i < 200 && !stale; i++) {
            const uint32_t was = cell(0, 0x2000); for (int k = 0; k < 2000 && cell(0, 0x2000) == was; k++) wait_us(10);
            const uint64_t a = now_tsc(); const uint64_t gone = gc(HV_CALL_VM_UNMAP, vm | 1ull << 32, 0x5000); const uint64_t b = now_tsc() - a;
            if (gone != 1) { gsay("unmap", false); break; }
            sum += b; n++; if (b > worst) worst = b;
            *(volatile uint32_t*)&g_mem[0][0x5000] = 0x4D4D4D4D; wait_us(50);
            if (cell(0, 0x2004)) stale = true;
            *(volatile uint32_t*)&g_mem[0][0x5000] = 0;
            mapped(vm, 1, 0x5000 | 7, ram + 0x5000);
        }
        gsay("no guest cpu sees a page after its unmap", !stale && n == 200); gnum("unmap under a running guest, us on average", sum / (n ? n : 1) / 3000); gnum("and at worst", worst / 3000);
        end_job();
        // a read of an idle vcpu must not tie it to the reading cpu
        {
            fill(0); power_on(p, 0x100); cell(0, 0x2000) = 0;
            uint64_t rd = gc(HV_CALL_CPU_READ, h);
            g_job_a = h; start_job(1, job_loop); wait_us(30000);
            const bool ran = cell(0, 0x2000) > 100;
            end_job();
            gsay("a read releases the vcpu for another cpu", rd == 0 && ran);
        }
        // the page changes while ring -1 reads it
        power_on(p, 0x100); start_job(1, job_flip);
        uint32_t ran = 0, ref = 0, bad = 0, failed = 0;
        for (int i = 0; i < 60000; i++) { const uint64_t x = gc(HV_CALL_CPU_RUN, h); if (x == 0) ran++; else if (x == HV_RUN_REFUSED) ref++; else if (x == HV_RUN_FAILED) failed++; else bad++; }
        end_job();
        gsay("a state page that changes all the time", !bad && !failed && ran > 0 && ref > 0 && gmsr(0xC0000082) == lstar && gmsr(0xC0000102) == 0x12345000); gnum("ran", ran); gnum("refused", ref); gnum("refused by the processor", failed);
        // changing the state page between stays reaches the guest's next stay
        {
            fill(0); power_on(p, 0); mapped(vm, 8, 7, ram);
            static const uint8_t c2[] = { 0x0F, 0xA2, 0xF4 };
            for (uint32_t i = 0; i < sizeof(c2); i++) g_mem[0][0x1300 + i] = c2[i];
            put(p, VF_RIP, 0x1300); put(p, VF_RSP, 0x7000);
            gsay("a changed guest state page is the state of the next stay", go(h, p) == 10 && p.x[VX_LEN] == 2 && p.f[VF_RIP] == 0x1300);
        }
        // two guests at the same time
        fill(0); fill(1); power_on(p, 0x100); power_on(p2, 0x100); mapped(vm, 1, 0x5000 | 7, ram + 0x5000);
        gc(HV_CALL_CPU_PUT, h3); g_job_a = h3; start_job(1, job_loop);
        for (int i = 0; i < 200; i++) gc(HV_CALL_CPU_RUN, h);
        end_job();
        gsay("two guests run at the same time, each in its own memory", cell(0, 0x2000) > 1000 && cell(1, 0x2000) > 1000 && !cell(0, 0x2004));
        // an nmi reaches a cpu while it runs a guest
        {
            fill(1); power_on(p2, 0x100); cell(1, 0x2000) = 0;
            const uint32_t nm0 = g_nmis;
            g_job_a = h3; start_job(1, job_loop); wait_us(5000);
            icr(1, 0x400);
            wait_us(100000);
            const bool got = g_nmis > nm0 && cell(1, 0x2000) > 0;
            end_job();
            gsay("an nmi reaches a cpu while it runs a guest", got);
        }
    }
    // any number at all
    static uint64_t s_made[4096]; uint32_t made = 0;
    { uint64_t x = 0x9E3779B97F4A7C15ull; auto rnd = [&] { x ^= x << 13; x ^= x >> 7; x ^= x << 17; return x; };
      const uint64_t some[] = { 0, 1, 7, 0xFFF, 4096, ram, ram2, own, code, h, h3, vm, vm2, vm | 1ull << 32, vm | 512ull << 32, vm2 | 512ull << 32, 0x200000 | 7, 0x5000 | 7, ~0ull, 1ull << 63, own + 0x200000, (uint64_t)&g_st[2], 0xFEE00000 };
      auto one = [&] { const uint64_t k = rnd(); return k % 5 ? some[(k >> 8) % (sizeof(some) / 8)] : rnd() >> (k >> 16 & 63); };
      for (int i = 0; i < 100000; i++) { const uint64_t nr = HV_CALL_VM_CAP + rnd() % 10, a = one(), b = one(), c = one(); if (nr == HV_CALL_CPU_CREATE && b != (uint64_t)&g_st[2] && b - ram > 0x3FFFFF) continue; if (nr == HV_CALL_CPU_RUN) power_on(p, rnd() & 0x180); const uint64_t v = gc(nr, a, b, c); if ((nr == HV_CALL_VM_CREATE || nr == HV_CALL_CPU_CREATE) && !no(v) && made < 4096) s_made[made++] = v; }
      const uint8_t* blob = _binary_hyper_bin_start; (void)blob;
      gsay("100000 calls with any numbers: it still answers", gc(HV_CALL_HELLO) >> 32 == HV_VERSION && gmsr(0xC0000082) == lstar); }
    // everything away again, also what the random calls made
    gnum("guests and cpus the random calls made", made);
    gc(HV_CALL_CPU_DESTROY, h); gc(HV_CALL_CPU_DESTROY, h3);
    for (uint32_t i = 0; i < made; i++) gc(HV_CALL_CPU_DESTROY, s_made[i]);
    gc(HV_CALL_VM_DESTROY, vm); gc(HV_CALL_VM_DESTROY, vm2);
    for (uint32_t i = 0; i < made; i++) gc(HV_CALL_VM_DESTROY, s_made[i]);
    gsay("no guest left", gc(HV_CALL_COUNT, HV_COUNT_GUESTS) == 0);
    gsay("and no page of theirs", gc(HV_CALL_COUNT, HV_COUNT_GUEST_PAGES) <= pages0 + 5);
    gsay("an old guest is not the new one in its place", (vm2 = gc(HV_CALL_VM_CREATE), !no(vm2) && vm2 != vm && no(mapped(vm, 1, 7, ram))));
    // until the room is empty: refused, not dead
    uint64_t k = 0; while (k < 20000 && !mapped(vm2, 1, (k << 21) | 7, ram)) k++;
    gsay("an empty room refuses", k > 1000 && k < 20000); gnum("tables until then", k);
    gsay("and gives everything back", !gc(HV_CALL_VM_DESTROY, vm2) && gc(HV_CALL_COUNT, HV_COUNT_GUEST_PAGES) <= pages0 + 5);
    gnum("mistakes", (uint64_t)g_gbad);
    if (die && cpus > 1) {      // kurono dies while a guest runs on another cpu: t=2 follows
        fill(0); vm = gc(HV_CALL_VM_CREATE); mapped(vm, 512, 7, ram); power_on(p, 0x100); h = gc(HV_CALL_CPU_CREATE, vm, (uint64_t)&p, 0x42);
        g_job_a = h; start_job(1, job_vmdie); wait_us(20000); gsay("a guest runs while kurono dies", cell(0, 0x2000) > 100);
    }
}

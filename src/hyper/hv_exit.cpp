#include "hv.h"
// what happens when a cpu comes up from kurono (DESIGN.md, "which exits exist").


static void com1(char ch) {
    for (uint32_t i = 0; i < 100000 && !(inb(0x3FD) & 0x20); i++) asm volatile("pause");
    outb(0x3F8, (uint8_t)ch);
}
static void puts_(const char* s) { while (*s) com1(*s++); }
static void hex(uint64_t v) { puts_(" 0x"); for (int i = 60; i >= 0; i -= 4) com1("0123456789abcdef"[(v >> i) & 15]); }

[[noreturn]] void hv_dead(const char* why, uint64_t a, uint64_t b) {
    puts_("\r\n[hyper] "); puts_(why); hex(a); hex(b);
    puts_("\r\n[hyper] rip"); hex(vmread(F_G_RIP)); puts_(" rsp"); hex(vmread(F_G_RSP)); puts_(" cr3"); hex(vmread(F_G_CR3));
    // the reason on the screen and in the next start's log, not just the serial port.
    uint32_t n = 0;
    auto put = [&](const char* t) { while (*t && n < sizeof(g_hv.note) - 1) g_hv.note[n++] = *t++; };
    auto hx = [&](uint64_t v) { char d[19]; d[0] = '0'; d[1] = 'x'; for (int i = 0; i < 16; i++) d[2 + i] = "0123456789abcdef"[(v >> (60 - i * 4)) & 15]; d[18] = 0; put(d); };
    put("hypervisor: "); put(why); put(" "); hx(a); put(" "); hx(b); g_hv.note[n] = 0;
    hv_kurono_died(this_cpu(), HV_DEATH_HYPER);
}

void hv_say(const char* what, uint64_t a, uint64_t b) { puts_("\r\n[hyper] "); puts_(what); hex(a); hex(b); puts_("\r\n"); }

[[noreturn]] void hv_reset() {
    puts_("\r\n[hyper] resetting the machine\r\n");
    outb(0xCF9, 0x02); outb(0xCF9, 0x06);
    outb(0x64, 0xFE);
    struct __attribute__((packed)) { uint16_t l; uint64_t b; } none = { 0, 0 };
    asm volatile("lidt %0; int3" :: "m"(none));
    for (;;) asm volatile("cli; hlt");
}

extern "C" [[noreturn]] void hv_resume_failed() { hv_dead("vmresume failed, error", vmread(F_INSTR_ERR), 0); }

void hv_idt_fill(uint64_t* idt) {
    for (uint32_t i = 0; i < 32; i++) {
        uint64_t h = hv_trap_stubs[i];
        idt[i * 2] = (h & 0xFFFF) | (0x08ull << 16) | (0x8Eull << 40) | ((h >> 16 & 0xFFFF) << 48);
        idt[i * 2 + 1] = h >> 32;
    }
}

static volatile bool g_tail[HV_MAX_CPUS];   // no vmcs writes left before the entry

static bool must_stop(const HvCpu* c) { uint32_t d = g_hv.dead; return d && d != c->index + 1 && !c->leaving; }

bool hv_stop_wanted(const HvCpu* c) {
    const uint32_t h = __atomic_load_n(&g_hv.hold, __ATOMIC_SEQ_CST);
    return must_stop(c) || c->nmi_pending || (h && h != c->index + 1);
}

static void try_nmi(HvCpu* c) {
    if (vmread(F_G_ACTIVITY) == 3) { c->nmi_pending = 0; return; }      // a cpu that waits for its SIPI takes none
    // a kurono that is just starting has no interrupt table: an nmi would kill it. it waits
    if (!(vmread(F_G_EFER) & EFER_LMA) || vmread(F_G_IDTR_LIM) < 47) return;
    uint64_t proc = vmread(F_PROC);
    if ((vmread(F_ENTRY_INTR) & INTR_VALID) || (vmread(F_G_INTERRUPTIBILITY) & 0xB)) {
        vmwrite(F_PROC, proc | PROC_NMI_WINDOW);        // come back as soon as it can take one
        return;
    }
    c->nmi_pending = 0;
    if (proc & PROC_NMI_WINDOW) vmwrite(F_PROC, proc & ~(uint64_t)PROC_NMI_WINDOW);
    vmwrite(F_ENTRY_INTR, INTR_VALID | INTR_NMI | 2);
}

// f: 16 registers, vector, error code, rip, cs, rflags, rsp, ss
extern "C" void hv_trap(uint64_t* f) {
    uint64_t vec = f[16], rip = f[18];
    if (vec == 2) {
        HvCpu* c = this_cpu();
        c->nmis++;
        if (c->in_guest) { vmwrite(F_G_TIMER, 0); c->in_guest = 2; }         // a guest is about to run: it comes back at once
        if (must_stop(c)) hv_park(c);
        // sent for a question: kurono never hears of it. right before the entry it waits here
        if (c->nmi_got != c->nmi_sent) { c->nmi_got++; if (g_tail[c->index] && hv_hold_here(c)) c->nmi_late = true; if (must_stop(c)) hv_park(c); return; }
        if (c->nmi_late) { c->nmi_late = false; return; }
        c->nmi_pending = 1;
        if (g_tail[c->index]) try_nmi(c);
        return;
    }
    if (rip == (uint64_t)hv_ex_rdmsr || rip == (uint64_t)hv_ex_wrmsr || rip == (uint64_t)hv_ex_xsetbv) {
        f[18] = (uint64_t)hv_ex_fail;
        return;
    }
    uint64_t at; asm volatile("mov %%cr2,%0" : "=r"(at));
    hv_say("trap inside, error code and cr2", f[17], at);
    hv_dead("trap inside, vector and rip", vec, rip);
}

static void advance() {
    uint64_t rip = vmread(F_G_RIP) + vmread(F_INSTR_LEN);
    if (!(vmread(F_G_EFER) & EFER_LMA)) rip &= 0xFFFFFFFF;
    vmwrite(F_G_RIP, rip);
    vmwrite(F_G_INTERRUPTIBILITY, vmread(F_G_INTERRUPTIBILITY) & ~3ull);
    if (vmread(F_G_RFLAGS) & 0x100) vmwrite(F_G_PEND_DBG, vmread(F_G_PEND_DBG) | (1u << 14));
}

static void inject(uint32_t vec, bool has_err, uint32_t err) {
    if (vmread(F_VECT_INFO) & INTR_VALID) { vec = 8; has_err = true; err = 0; }     // hit while delivering another one
    if ((vmread(F_ENTRY_INTR) & (INTR_VALID | 0x700)) == (INTR_VALID | INTR_NMI)) this_cpu()->nmi_pending = 1;    // one was queued already: later
    if (has_err) vmwrite(F_ENTRY_ERR, err);
    vmwrite(F_ENTRY_INTR, INTR_VALID | INTR_HWEXC | (has_err ? INTR_ERRCODE : 0) | vec);
}
static void inject_ud() { inject(6, false, 0); }
static void inject_gp() { inject(13, true, 0); }

void hv_advance() { advance(); }
// a call is the 3 byte VMCALL; nothing else of advance() is needed after it
static void advance_call() { vmwrite(F_G_RIP, vmread(F_G_RIP) + 3); }
void hv_bad_guest() { inject_gp(); }

static uint32_t guest_cpl() { return (uint32_t)(vmread(F_G_SS_AR) >> 5) & 3; }

static void flush_guest_tlb() {
    uint64_t desc[2] = { 1, 0 };
    asm volatile("invvpid %0,%1" :: "m"(desc), "r"(1ull) : "cc", "memory");
}

// hard evidence: keep the count, say it once per kind and cpu, refuse.
static void refused(HvCpu* c, const char* what, uint64_t v) {
    if (++c->refused > 20) return;
    puts_("\r\n[hyper] refused: "); puts_(what); hex(v); puts_(" from rip"); hex(vmread(F_G_RIP)); puts_("\r\n");
}

void hv_guest_reset(uint32_t cpu) { refused(this_cpu(), "a cpu inside a guest started over, cpu", cpu); }

static void do_cpuid(HvRegs* r) {
    uint32_t leaf = (uint32_t)r->r[RAX], a, b, c, d;
    cpuid(leaf, (uint32_t)r->r[RCX], &a, &b, &c, &d);
    if (leaf == 1) {
        c &= ~((1u << 5) | (1u << 27));
        if (vmread(F_G_CR4) & CR4_OSXSAVE) c |= 1u << 27;
        d &= ~(1u << 21); c &= ~((1u << 2) | (1u << 15));       // debug store, performance counters: their msrs are refused
    } else if (leaf == 0xA || leaf == 0x14) {
        a = b = c = d = 0;
    } else if (leaf == 7 && (uint32_t)r->r[RCX] == 0) {
        b &= ~(1u << 25);                                       // intel pt
        c &= ~(1u << 4);
        if (vmread(F_G_CR4) & CR4_PKE) c |= 1u << 4;
    }
    r->r[RAX] = a; r->r[RBX] = b; r->r[RCX] = c; r->r[RDX] = d;
    advance();
}

static bool is_mtrr(uint32_t m) {
    return (m >= MSR_MTRR_PHYS0 && m < MSR_MTRR_PHYS0 + 64) || m == MSR_MTRR_FIX64K || m == MSR_MTRR_FIX16K ||
           m == MSR_MTRR_FIX16K + 1 || (m >= MSR_MTRR_FIX4K && m < MSR_MTRR_FIX4K + 8) || m == MSR_MTRR_DEF;
}

// true: done (or ignored). what is not in here and not free in the bitmap is refused.
static bool write_msr(HvCpu* c, uint32_t m, uint64_t v) {
    if (is_mtrr(m)) { c->mtrr++; return true; }
    switch (m) {
        case 0x10: break;           // the guest may not set the clock: how the waits are measured
        case 0x3B: {                // tsc_adjust: only the boot's sanitize to zero is let through, once
            const uint64_t old = rdmsr(0x3B);
            if (v == old) return true;
            if (v != 0) break;
            return !hv_wrmsr_safe(m, v);
        }
        case 0x48: {                // speculation controls: ibrs and bhi stay on inside the hypervisor
            if (v & ~0x407ull) break;
            if (g_hv.spec_ibrs) v |= 1;
            if (g_hv.spec_bhi) v |= 1ull << 10;
            return !hv_wrmsr_safe(m, v);
        }
        case MSR_APIC_BASE: {       // on and x2 mode: yes, off: never once it is on, it cuts this cpu off. move it: no.
            uint64_t old = rdmsr(m);
            if ((v ^ old) & ~0xC00ull) break;
            if (old & (1u << 10)) {
                // leaving x2apic: the first write of the sequence clears both bits and is kept
                // off the hardware (the apic never goes off); the xapic write does the two
                // steps of the manual here, in one exit.
                if (!(v & (1u << 10))) {
                    if (!(v & (1u << 11))) return true;
                    if (hv_wrmsr_safe(m, old & ~0xC00ull)) return false;
                    return !hv_wrmsr_safe(m, v);
                }
                return !hv_wrmsr_safe(m, v);
            }
            if ((old & 0xC00ull) && !(v & 0xC00ull)) break;
            return !hv_wrmsr_safe(m, v);
        }
        case MSR_XSS:               // bit 8 would let xrstors load the trace registers
            if (v & ~0x1800ull) break;
            return !hv_wrmsr_safe(m, v);
        case MSR_EFER: {
            uint64_t old = vmread(F_G_EFER);
            if ((old & ~v) & EFER_NXE) break;
            if ((v & ~0xD01ull) || (((v ^ old) & EFER_LME) && (vmread(F_G_CR0) & CR0_PG))) return false;
            vmwrite(F_G_EFER, (v & ~EFER_LMA) | (old & EFER_LMA));
            return true;
        }
        case MSR_LSTAR: case MSR_SFMASK: {      // where system calls enter: set once per cpu, the same again is fine
            uint64_t old = rdmsr(m);
            if (old && old != v) break;
            if (hv_wrmsr_safe(m, v)) return false;
            const int k = m == MSR_LSTAR ? 0 : 2;
            c->keep_msr[k] = v; c->keep_ok[k] = true;
            return true;
        }
        case MSR_CSTAR: case MSR_SYSENTER_EIP:  // the other two ways in, kurono has none
            if (v) break;
            if (m == MSR_CSTAR) { if (hv_wrmsr_safe(m, v)) return false; c->keep_msr[1] = v; c->keep_ok[1] = true; return true; }
            vmwrite(F_G_SYSENTER_EIP, v);
            return true;
        default: break;
    }
    refused(c, "a write to msr", m);
    return false;
}

static void do_msr(HvCpu* c, HvRegs* r, bool write) {
    uint32_t m = (uint32_t)r->r[RCX];
    bool ok;
    if (write) ok = write_msr(c, m, (r->r[RDX] << 32) | (uint32_t)r->r[RAX]);
    else {
        uint64_t v = 1;                                     // feature control: locked, vt-x off
        ok = m == MSR_FEATURE_CONTROL || (!(m >= MSR_VMX_BASIC && m <= MSR_VMX_LAST) && !hv_rdmsr_safe(m, &v));
        if (ok) { r->r[RAX] = (uint32_t)v; r->r[RDX] = v >> 32; }
    }
    if (ok) advance(); else inject_gp();
}

static void do_cr(HvCpu* c, HvRegs* r) {
    uint64_t q = vmread(F_QUAL);
    uint32_t cr = q & 15, type = (q >> 4) & 3, reg = (q >> 8) & 15;
    if (type != 0 || (cr != 0 && cr != 4)) hv_dead("cr access", q, 0);
    uint64_t v = reg == 4 ? vmread(F_G_RSP) : r->r[reg];
    uint64_t efer = vmread(F_G_EFER);
    if (!(efer & EFER_LMA)) v &= 0xFFFFFFFF;
    if (cr == 4) {
        // vmxe is not there, as on a cpu without vt-x
        if ((v & CR4_VMXE) || (v & ~rdmsr(MSR_VMX_CR4_FIXED1))) { inject_gp(); return; }
        if (vmread(F_CR4_SHADOW) & ~v & CR4_STICKY) { refused(c, "cr4 without a protection", v); inject_gp(); return; }
        // what the cpu itself would refuse, or the next entry fails
        uint64_t was = vmread(F_CR4_SHADOW);
        bool lma = efer & EFER_LMA;
        if ((lma && !(v & CR4_PAE)) || (!lma && (v & CR4_PCIDE)) || ((v & CR4_CET) && !(vmread(F_G_CR0) & CR0_WP)) ||
            ((v & ~was & CR4_PCIDE) && (vmread(F_G_CR3) & 0xFFF))) { inject_gp(); return; }
        vmwrite(F_G_CR4, v | CR4_VMXE);
        vmwrite(F_CR4_SHADOW, v);
    } else {
        uint64_t old = vmread(F_G_CR0);
        if ((v >> 32) || ((v & CR0_PG) && !(v & 1))) { inject_gp(); return; }
        if (vmread(F_CR0_SHADOW) & ~v & CR0_STICKY) { refused(c, "cr0 without a protection", v); inject_gp(); return; }
        if ((v & CR0_PG) && (efer & EFER_LME) && !(vmread(F_G_CR4) & CR4_PAE)) { inject_gp(); return; }
        if (!(v & CR0_WP) && (vmread(F_G_CR4) & CR4_CET)) { inject_gp(); return; }
        if ((v ^ old) & CR0_PG) {
            uint64_t en = vmread(F_ENTRY_CTL);
            if (v & CR0_PG) { if (efer & EFER_LME) { efer |= EFER_LMA; en |= ENTRY_IA32E; } }
            else { efer &= ~EFER_LMA; en &= ~(uint64_t)ENTRY_IA32E; }
            vmwrite(F_G_EFER, efer); vmwrite(F_ENTRY_CTL, en);
        }
        vmwrite(F_G_CR0, v | CR0_NE);
        vmwrite(F_CR0_SHADOW, v);
    }
    flush_guest_tlb();
    advance();
}

// the state INIT leaves behind; the cpu then waits for a SIPI, still under us
void hv_guest_init_state(HvRegs* r) {
    for (int i = 0; i < 16; i++) r->r[i] = 0;
    r->r[RDX] = 0x600;
    vmwrite(F_G_CR0, (vmread(F_G_CR0) & 0x60000000) | 0x10 | CR0_NE);
    vmwrite(F_CR0_SHADOW, (vmread(F_CR0_SHADOW) & 0x60000000) | 0x10);
    vmwrite(F_G_CR3, 0);
    vmwrite(F_G_CR4, CR4_VMXE); vmwrite(F_CR4_SHADOW, 0);
    vmwrite(F_G_EFER, 0);
    vmwrite(F_ENTRY_CTL, vmread(F_ENTRY_CTL) & ~(uint64_t)ENTRY_IA32E);
    for (uint32_t i = 0; i < 6; i++) {
        vmwrite(F_G_ES_SEL + i * 2, 0); vmwrite(F_G_ES_BASE + i * 2, 0);
        vmwrite(F_G_ES_LIM + i * 2, 0xFFFF); vmwrite(F_G_ES_AR + i * 2, i == 1 ? 0x9B : 0x93);
    }
    vmwrite(F_G_LDTR_SEL, 0); vmwrite(F_G_LDTR_BASE, 0); vmwrite(F_G_LDTR_LIM, 0xFFFF); vmwrite(F_G_LDTR_AR, 0x82);
    vmwrite(F_G_TR_SEL, 0); vmwrite(F_G_TR_BASE, 0); vmwrite(F_G_TR_LIM, 0xFFFF); vmwrite(F_G_TR_AR, 0x8B);
    vmwrite(F_G_GDTR_BASE, 0); vmwrite(F_G_GDTR_LIM, 0xFFFF);
    vmwrite(F_G_IDTR_BASE, 0); vmwrite(F_G_IDTR_LIM, 0xFFFF);
    vmwrite(F_G_DR7, 0x400); vmwrite(F_G_DEBUGCTL, 0);
    vmwrite(F_G_RFLAGS, 2); vmwrite(F_G_RIP, 0xFFF0); vmwrite(F_G_RSP, 0);
    vmwrite(F_G_SYSENTER_CS, 0); vmwrite(F_G_SYSENTER_ESP, 0); vmwrite(F_G_SYSENTER_EIP, 0);
    vmwrite(F_G_INTERRUPTIBILITY, 0); vmwrite(F_G_PEND_DBG, 0); vmwrite(F_ENTRY_INTR, 0);
    vmwrite(F_G_ACTIVITY, 3);
    flush_guest_tlb();
}

static void do_sipi() {
    uint64_t vec = vmread(F_QUAL) & 0xFF;
    vmwrite(F_G_CS_SEL, vec << 8); vmwrite(F_G_CS_BASE, vec << 12);
    vmwrite(F_G_RIP, 0);
    vmwrite(F_G_ACTIVITY, 0);
    hv_flush_ept();         // the seals may be newer than what this cpu remembers
}

static void do_ept(HvCpu* c) {
    uint64_t gpa = vmread(F_GPA), q = vmread(F_QUAL);
    bool own = gpa - g_hv.phys < g_hv.bytes || gpa - HV_TRAMP < 4096;
    for (uint32_t i = 0; hv_dma_units() && i < g_hv.nunits; i++) if (gpa - g_hv.unit[i] < 4096) own = true;
    if (own) c->touches++;
    else {
        uint32_t s = HV_SEAL_CODE;
        while (s < HV_SEAL_CLOSE && gpa - g_hv.seal[s].pa >= g_hv.seal[s].len) s++;
        if (s == HV_SEAL_CLOSE) hv_dead("ept violation at", gpa, q);
        refused(c, s == HV_SEAL_CODE || s == HV_SEAL_BOOT ? "a write to kurono's code at" : s == HV_SEAL_CONST ? "kurono's constants changed or run at" : "a write to the idt at", gpa);
    }
    // back to kurono as a page fault it can report; "present", so that nobody tries to map it
    uint32_t err = 1 | ((q & 2) ? 2 : 0) | (guest_cpl() == 3 ? 4 : 0) | ((q & 4) ? 16 : 0);
    if (q & 0x80) { uint64_t la = vmread(F_LINEAR); asm volatile("mov %0,%%cr2" :: "r"(la)); }
    inject(14, true, err);
}

static uint64_t count_all(uint64_t what) {
    if (what >= HV_COUNT_CPU_BASE && what < HV_COUNT_CPU_BASE + (uint64_t)HV_MAX_CPUS * 0x100) {
        const uint64_t k = what - HV_COUNT_CPU_BASE;
        const uint32_t cpu = (uint32_t)(k >> 8), r = (uint32_t)(k & 0xFF);
        return cpu < HV_MAX_CPUS && g_hv.cpu[cpu] && r < X_MAX ? g_hv.cpu[cpu]->count[r] : 0;
    }
    if (what >= X_MAX && (what < HV_COUNT_CYCLES || what > HV_COUNT_BUFFERS)) return HV_BAD_CALL;
    if (what >= HV_COUNT_GUEST_EXITS) return hv_guest_count(what);
    if (what == HV_COUNT_DMA) return hv_dma_units();
    if (what == HV_COUNT_DMA_LEVELS) return hv_dma_levels();
    if (what == HV_COUNT_SILENCE) return g_hv.longest;
    if (what == HV_COUNT_OUTSIDE) return g_hv.outside;
    if (what == HV_COUNT_BACK) return g_hv.back;
    if (what == HV_COUNT_KIND) return g_hv.death.kind;
    if (what == HV_COUNT_CHOICE) return g_hv.choice;
    if (what == HV_COUNT_SPARES) return hv_spares();
    if (what == HV_COUNT_HAS) return hv_has();
    if (what == HV_COUNT_WATER) return g_hv.water[0] | (uint64_t)g_hv.water[1] << 16 | (uint64_t)g_hv.water[2] << 32 | (uint64_t)g_hv.water[3] << 48;
    if (what == HV_COUNT_SPEED) return g_hv.speed[0] | (uint64_t)g_hv.speed[1] << 16 | (uint64_t)g_hv.speed[2] << 32 | (uint64_t)g_hv.speed[3] << 48;
    if (what == HV_COUNT_FROZEN) return g_hv.frozen / (g_hv.tsc_ms ? g_hv.tsc_ms : 3000000);
    uint64_t n = 0;
    for (uint32_t i = 0; i < HV_MAX_CPUS; i++) {
        const HvCpu* c = g_hv.cpu[i];
        if (!c) continue;
        if (what < X_MAX) n += c->count[what];
        else if (what == HV_COUNT_CYCLES) n += c->cycles;
        else if (what == HV_COUNT_TOUCHES) n += c->touches;
        else if (what == HV_COUNT_MTRR) n += c->mtrr;
        else if (what == HV_COUNT_NMI) n += c->nmis;
        else if (what == HV_COUNT_REFUSED) n += c->refused;
    }
    return n;
}

static uint64_t add_note(uint64_t a, uint64_t b, uint64_t c) {
    uint32_t n = 0;
    while (g_hv.note[n]) n++;
    const uint64_t v[3] = { a, b, c };
    for (uint32_t i = 0; i < 24 && n < sizeof(g_hv.note) - 1; i++) {
        char ch = (char)(v[i / 8] >> (i % 8 * 8));
        if (!ch) break;
        g_hv.note[n++] = ch >= 32 && ch < 127 ? ch : ' ';
    }
    return 0;
}

static uint64_t set_screen(uint64_t pa, uint64_t wh, uint64_t pitch) {
    const uint32_t hz = pitch >> 32 & 0xFFFF, scale = (uint32_t)(pitch >> 48); pitch &= 0xFFFFFFFF;
    if (hz > 1000 || scale > 400) return HV_BAD_CALL;
    uint64_t w = wh >> 32, h = wh & 0xFFFFFFFF;
    if (w < 320 || w > 16384 || h < 200 || h > 16384 || (pa & 3) || (pitch & 3) || pitch < w * 4 || pitch > 0x40000) return HV_BAD_CALL;
    uint64_t len = pitch * h;
    if (pa >= HV_PHYS_TOP || len > HV_PHYS_TOP - pa || (pa < g_hv.phys + g_hv.bytes && pa + len > g_hv.phys)) return HV_BAD_CALL;
    // nor on what is sealed, the vt-d registers or the first megabyte: a tile is drawn there later, by
    // somebody who may write everywhere
    if (pa < 0x100000) return HV_BAD_CALL;
    for (uint32_t i = 0; i < g_hv.nunits; i++) if (pa < g_hv.unit[i] + 4096 && pa + len > g_hv.unit[i]) return HV_BAD_CALL;
    for (auto& x : g_hv.seal) if (x.len && pa < x.pa + x.len && pa + len > x.pa) return HV_BAD_CALL;
    if (__atomic_exchange_n(&g_hv.screen_busy, 1u, __ATOMIC_SEQ_CST)) return HV_BAD_CALL;
    g_hv.screen.phys = 0;
    g_hv.screen.w = (uint32_t)w; g_hv.screen.h = (uint32_t)h; g_hv.screen.pitch = (uint32_t)pitch;
    g_hv.screen.phys = pa; if (hz) g_hv.hz = hz; g_hv.scale = scale;
    __atomic_store_n(&g_hv.screen_busy, 0u, __ATOMIC_SEQ_CST);
    return 0;
}

// about once a second on the boot cpu, whatever brought it up here: a storm of other exits
// must not hold the watch up
static void every_second(HvCpu* c) {
    if (g_hv.seal[HV_SEAL_IDT].len && vmread(F_G_IDTR_BASE) != g_hv.idt_va) refused(c, "another interrupt table", vmread(F_G_IDTR_BASE));
    g_hv.seconds++;
    hv_keys_tick();
    if (!g_hv.armed || g_hv.off) return;
    if (++g_hv.quiet > g_hv.longest) g_hv.longest = g_hv.quiet;
    if (g_hv.quiet > g_hv.limit) hv_kurono_died(c, HV_DEATH_HANG);
}

static void do_call(HvCpu* c, HvRegs* r) {
    if (guest_cpl() != 0) { inject_ud(); return; }
    uint64_t out = HV_BAD_CALL;
    switch (r->r[RAX]) {
        case HV_CALL_HELLO: out = ((uint64_t)HV_VERSION << 32) | g_hv.cpus; break;
        case HV_CALL_COUNT: out = count_all(r->r[RBX]); break;
        case HV_CALL_ALIVE:
            g_hv.quiet = 0;
            g_hv.limit = r->r[RBX] > g_hv.hang_secs ? (r->r[RBX] > 120 ? 120 : (uint32_t)r->r[RBX]) : g_hv.hang_secs;
            g_hv.armed = 1; out = r->r[RBX] ? 0 : __atomic_exchange_n(&g_hv.painted, 0u, __ATOMIC_SEQ_CST); break;
        case HV_CALL_WHY:
            if (r->r[RBX] < 30) { out = 0; for (uint32_t i = 0; i < 8; i++) out |= (uint64_t)(uint8_t)g_hv.last_note[r->r[RBX] * 8 + i] << (i * 8); }
            break;
        case HV_CALL_GATHER:
            if (c->index == 0 && !__atomic_exchange_n(&g_hv.gathered, 1u, __ATOMIC_SEQ_CST)) { out = hv_gather(); hv_dma_on(); hv_flush_ept(); }
            break;
        case HV_CALL_LEAVE: g_hv.off = 1; out = 0; break;       // no loss: whoever can say this could also fake a heartbeat
        case HV_CALL_DMA_ASSIGN: out = hv_dma_assign(r->r[RBX], r->r[RCX]); break;
        case HV_CALL_DMA_MAP:    out = hv_dma_map(r->r[RBX], r->r[RCX], r->r[RDX]); break;
        case HV_CALL_DMA_UNMAP:  out = hv_dma_unmap(r->r[RBX], r->r[RCX]); break;
        case HV_CALL_DMA_CLOSE:  out = hv_dma_close(r->r[RBX]); break;
        case HV_CALL_DMA_FAULT:  { uint64_t at = 0; out = hv_dma_fault(&at); r->r[RDX] = at; break; }
        case HV_CALL_NOTE:  out = add_note(r->r[RBX], r->r[RCX], r->r[RDX]); break;
        case HV_CALL_DEAD:
            if (r->r[RBX]) hv_dead("test: the hypervisor stops itself", r->r[RBX], r->r[RCX]);      // test only
            hv_kurono_died(c, HV_DEATH_TOLD);
        case HV_CALL_SCREEN: out = set_screen(r->r[RBX], r->r[RCX], r->r[RDX]); break;
        case HV_CALL_PICTURE: out = hv_picture(r->r[RBX], r->r[RCX], r->r[RDX]); break;
        case HV_CALL_ROOM:  out = hv_room(r->r[RBX], r->r[RCX]); break;
        case HV_CALL_POWER: out = hv_power(r->r[RBX]); break;
        case HV_CALL_ASK:   out = hv_ask(c, r); break;
        case HV_CALL_RECORD: out = hv_record_call(r); break;
        case HV_CALL_PASSWORD: out = hv_password(c, r); break;
        case HV_CALL_SEAL:  out = hv_seal(r->r[RBX], r->r[RCX], r->r[RDX]); break;
        case HV_CALL_VM_CAP ... HV_CALL_CPU_READ: out = hv_guest_call(c, r); break;
        default: break;
    }
    r->r[RAX] = out;
    advance_call();
}

extern "C" void hv_exit(HvRegs* r, HvCpu* c) {
    uint64_t t0 = rdtsc();
    g_tail[c->index] = false; c->nmi_late = false;
    uint64_t full = vmread(F_REASON);
    uint32_t why = (uint32_t)full & 0xFFFF;
    if (full & (1u << 31)) hv_dead("kurono's state was refused, reason and qualification", full, vmread(F_QUAL));
    if (why < X_MAX) c->count[why]++;
    if ((why >= X_VMX_FIRST && why <= X_VMX_LAST) || why == X_INVEPT || why == X_INVVPID || why == X_GETSEC || why == X_SEAMCALL || why == X_TDCALL) inject_ud();
    else switch (why) {
        case X_CPUID: do_cpuid(r); break;
        case X_VMCALL: do_call(c, r); break;
        case X_TIMER: vmwrite(F_G_TIMER, g_hv.timer); break;
        case X_NMI: {
            const uint64_t ii = vmread(F_EXIT_INTR);
            if (((ii >> 8) & 7) == 2) {
#ifdef HV_TEST_LATE     // only run_mini.sh builds this
                for (const uint64_t t = rdtsc(); rdtsc() - t < 30000000; ) asm volatile("pause");
#endif
                asm volatile("int $2");     // through our own handler: its iret opens nmis again
                break;
            }
            // #DB, #AC, #MC are intercepted so a delivery loop comes out here and nmis and the
            // timer can get through; the guest still gets its exception back. an icebp (#DB
            // type 5) is handed back as type 5 with its length, as the processor delivered it.
            const uint32_t type = (uint32_t)(ii >> 8) & 7, vec = (uint32_t)ii & 0xFF;
            if (type == 3) { if (vec != 1 && vec != 17 && vec != 18) hv_dead("exception exit", ii, 0); }
            else if (type == 5) { if (vec != 1) hv_dead("exception exit", ii, 0); }
            else hv_dead("exception exit", ii, 0);
            // an event was on its way into kurono when the exception came: save its fields
            // before the exception's own go in, and put it back after it.
            const uint64_t cut = vmread(F_ENTRY_INTR);
            const uint32_t cut_err = (cut & INTR_VALID) ? (uint32_t)vmread(F_ENTRY_ERR) : 0;
            const uint32_t cut_len = (cut & INTR_VALID) ? (uint32_t)vmread(F_ENTRY_LEN) : 0;
            uint64_t inject = INTR_VALID | ((uint64_t)type << 8) | vec;
            if (ii & INTR_ERRCODE) {
                vmwrite(F_ENTRY_ERR, vmread(F_EXIT_INTR_ERR));
                inject |= INTR_ERRCODE;
            }
            if (type == 4 || type == 5 || type == 6) vmwrite(F_ENTRY_LEN, vmread(F_INSTR_LEN));
            if (vec == 1) {          // #db: the exit qualification carries the dr6 bits
                const uint64_t d6 = 0xFFFF0FF0ull | (vmread(F_QUAL) & 0x0001E00Full);
                asm volatile("mov %0, %%dr6" :: "r"(d6));
            }
            if (cut & INTR_VALID) { c->cut_event = cut; c->cut_err = cut_err; c->cut_len = cut_len; c->cut_valid = true; }
            vmwrite(F_ENTRY_INTR, inject);
            break;
        }
        case X_NMI_WINDOW: vmwrite(F_PROC, vmread(F_PROC) & ~(uint64_t)PROC_NMI_WINDOW); break;
        case X_CR: do_cr(c, r); break;
        case X_IO: hv_port(r); break;
        case X_RDMSR: do_msr(c, r, false); break;
        case X_WRMSR: do_msr(c, r, true); break;
        case X_EPT: do_ept(c); break;
        case X_INVD: asm volatile("wbinvd" ::: "memory"); advance(); break;
        case X_WBINVD: asm volatile("wbinvd" ::: "memory"); advance(); break;
        case X_MWAIT: case X_MONITOR: advance(); break;
        case X_RDPMC:
            // performance counters are hidden from the guest: a read is zero, never the host's.
            r->r[RAX] = 0; r->r[RDX] = 0;
            advance();
            break;
        case X_XSETBV: {
            // xcr0 = 1 (x87 only) is the architecture's; ring -1 turns sse state on around
            // its own floating point code itself (hv_draw.cpp Aside).
            const uint64_t v = (r->r[RDX] << 32) | (uint32_t)r->r[RAX];
            if ((uint32_t)r->r[RCX] != 0 || !(v & 1) || (v & ~7ull) || ((v & 4) && !(v & 2)) || hv_xsetbv_safe(0, v)) inject_gp();
            else advance();
            break;
        }
        case X_INIT:
            if (c->index == 0) hv_reset();      // some chipsets reset the machine this way
            // kurono starts each cpu once, and that INIT ends in "waiting". one that runs is not
            // started over: it would lose every protection that is to stay on.
            refused(c, "a running cpu started over, cpu", c->index);
            break;
        case X_SIPI:
            // the second of the pair hv_gather sent, come late: keep waiting for kurono's
            if ((vmread(F_QUAL) & 0xFF) == HV_TRAMP >> 12) break;
            for (int i = 0; i < 16; i++) r->r[i] = 0;
            do_sipi();
            c->waiting = 0;
            break;
        case X_TRIPLE:
            // an empty idt is how kurono asks for a reset when nothing else works
            if (!vmread(F_G_IDTR_LIM)) hv_dead("reset asked for on cpu", c->index, 0);
            hv_kurono_died(c, HV_DEATH_TRIPLE);
        default: hv_dead("exit nobody expected, reason and qualification", why, vmread(F_QUAL));
    }
    // put back an event the exception cut off, on the next exit
    if (c->cut_valid && why != X_NMI && !(vmread(F_ENTRY_INTR) & INTR_VALID)) {
        vmwrite(F_ENTRY_INTR, c->cut_event);
        if (c->cut_event & INTR_ERRCODE) vmwrite(F_ENTRY_ERR, c->cut_err);
        const uint32_t t = (uint32_t)(c->cut_event >> 8) & 7;
        if (t == 4 || t == 5 || t == 6) vmwrite(F_ENTRY_LEN, c->cut_len);
        c->cut_valid = false;
    }
    if (c->index == 0) {
        static uint64_t s_last;
        if (t0 - s_last > HV_TICK_TSC - HV_TICK_TSC / 16) { s_last = t0; every_second(c); }
    }
    c->cycles += rdtsc() - t0;
    if (g_hv.attention && !g_hv.hold) hv_attention(c);
    if (must_stop(c)) hv_park(c);
    g_tail[c->index] = true;
    asm volatile("" ::: "memory");
    hv_hold_here(c);
    if (must_stop(c)) hv_park(c);
    if (c->nmi_pending) try_nmi(c);
}

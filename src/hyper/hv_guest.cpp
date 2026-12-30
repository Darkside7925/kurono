#include "hv.h"
// guests beside kurono: it asks for one stay of one guest cpu, ring -1 does it and hands back why it
// ended. kurono's numbers are checked here and nowhere else; what they may be: GUESTS.md.

#define ADDR 0x000FFFFFFFFFF000ull
#define LARGE 0x80ull
#define WB   (6ull << 3)
#define GPA_TOP (1ull << 40)
#define CR0_CACHE (3ull << 29)          // cd and nw are the whole cpu's, not the guest's
// what a guest may switch on in cr4. missing: vmx, smx, key locker, cet, pks, uintr, fred, lam. a new feature is off until it stands here
#define CR4_GUEST 0x770FFFull
#define PIN_BASE  (1u | PIN_NMI | PIN_VNMI | PIN_TIMER)
#define PROC_WINDOW (1u << 2)
// interrupt window is kurono's to ask for; every port, hlt, cr8 and debug register comes here
#define PROC_BASE (PROC_TSC_OFFSET | PROC_MSR_BITMAP | PROC_SECONDARY | PROC_MWAIT | PROC_RDPMC | PROC_MONITOR | 1u << 7 | 1u << 19 | 1u << 20 | 1u << 23 | 1u << 24)
#define STAY_TSC  60000000ull           // the longest stay, about 20 ms: whoever waits for a cpu gets it

struct Vm { uint32_t gen; bool used; uint32_t cpus; uint64_t root; volatile uint64_t flush; uint64_t limbo; };
struct Vcpu {
    volatile uint32_t gen, busy; bool used, fresh; uint32_t vm, vector, last;       // last: 1 + the cpu it was on
    volatile uint32_t on, in, left;     // 1 + the cpu whose vmcs cache holds it; it runs there; how often it came out
    uint64_t page, vmcs, launched, rsp, tsc; uint32_t timer; bool timer_off;
};
static struct {
    volatile uint32_t lock;
    uint64_t free, next, used, bitmap, invept; uint32_t pin, proc, proc2, exit, entry;
    bool ready, ibpb, l1d_flush, md_clear, rdcl_safe, mds_safe, itlb_safe, bhi_safe;
    Vm vm[HV_VMS]; Vcpu cpu[HV_VCPUS];
} V;
struct Hold {
    Hold() { while (__atomic_exchange_n(&V.lock, 1u, __ATOMIC_ACQUIRE)) asm volatile("pause"); }
    ~Hold() { __atomic_store_n(&V.lock, 0u, __ATOMIC_RELEASE); }
};
static const uint32_t g_field[] = {
#define X(n, e) e,
    HV_FIELDS(X)
};
static const uint32_t g_why[] = { HV_EXIT_FIELDS(X) };
#undef X
static const uint32_t g_msr[6] = { MSR_KERNEL_GS, 0xC0000081, MSR_LSTAR, MSR_CSTAR, MSR_SFMASK, 0xC0000103 };

// ---- pages, only from the room kept for this at the start
static uint64_t page() {
    uint64_t pa = V.free;
    if (pa) V.free = *hv_table_va(pa);
    else { if (V.next >= g_hv.vm_len) return 0; pa = g_hv.phys + g_hv.vm_at + V.next; V.next += 4096; }
    uint64_t* p = hv_table_va(pa);
    for (uint32_t i = 0; i < 512; i++) p[i] = 0;
    V.used++;
    return pa;
}
static void give_back(uint64_t pa) { *hv_table_va(pa) = V.free; V.free = pa; V.used--; }

static bool ctl(uint32_t msr, uint32_t want, uint32_t like, uint32_t* out) {
    const uint64_t v = rdmsr(msr);
    *out = ((want | like) & (uint32_t)(v >> 32)) | (uint32_t)v;
    return (*out & want) == want;
}
static bool spec_probe() {
    static bool done = false, safe = false;
    if (done) return safe;                 // the answer must hold for every try, not only the first
    done = true;
    uint32_t a, b, c, d; cpuid(7, 0, &a, &b, &c, &d);
    uint64_t arch = (d & (1u << 29)) ? rdmsr(0x10A) : 0;
    if (g_hv.spec >= 1) arch &= ~((1ull << 0) | (1ull << 5) | (1ull << 6) | (1ull << 20));    // test: the cpu reports no safe bit
    V.rdcl_safe = (arch & 1) != 0; V.mds_safe = (arch & (1ull << 5)) != 0; V.itlb_safe = (arch & (1ull << 6)) != 0;
    V.bhi_safe = (arch & (1ull << 20)) != 0;
    V.ibpb = (d & (1u << 26)) != 0; V.l1d_flush = (d & (1u << 28)) != 0;
    V.md_clear = g_hv.spec == 2 ? false : (d & (1u << 10)) != 0;       // 2: test a cpu with no way to clear buffers
    safe = V.mds_safe || V.md_clear;       // no way to clear the cpu buffers: no guests
    return safe;
}
static bool ready() {
    if (V.ready) return true;
    if (!g_hv.vm_len || !spec_probe()) return false;
    const uint64_t cap = rdmsr(MSR_VMX_EPT_CAP);
    if (!ctl(MSR_VMX_TRUE_PIN, PIN_BASE, 0, &V.pin) || !ctl(MSR_VMX_TRUE_PROC, PROC_BASE, 0, &V.proc) ||
        !ctl(MSR_VMX_PROC2, PROC2_EPT | PROC2_VPID | PROC2_UNRESTR, PROC2_RDTSCP | PROC2_WBINVD | 1u << 10, &V.proc2) ||
        !ctl(MSR_VMX_TRUE_EXIT, EXIT_SAVE_DBG | EXIT_HOST64 | EXIT_LOAD_PAT | EXIT_SAVE_EFER | EXIT_LOAD_EFER, 0, &V.exit) ||
        !ctl(MSR_VMX_TRUE_ENTRY, ENTRY_LOAD_DBG | ENTRY_LOAD_PAT | ENTRY_LOAD_EFER, 0, &V.entry)) return false;
    V.invept = cap & (1ull << 25) ? 1 : 2;
    uint32_t a, b, c, d; cpuid(7, 0, &a, &b, &c, &d);
    if (!(V.bitmap = page())) return false;
    // everything exits but the bases, which the vmcs or the way in and out switches, and the read of the tsc
    uint8_t* m = (uint8_t*)hv_table_va(V.bitmap);
    for (uint32_t i = 0; i < 4096; i++) m[i] = 0xFF;
    auto free_ = [&](uint32_t at, uint32_t n) { n &= 0x1FFF; m[at + (n >> 3)] &= (uint8_t)~(1u << (n & 7)); };
    for (uint32_t n = 0x100; n < 0x103; n++) { free_(0x400, n); free_(0xC00, n); }
    free_(0, 0x10);
    if (d & (1u << 26)) free_(0x800, 0x49);     // a command, no state
    for (Vm& v : V.vm) if (!v.root && !(v.root = page())) return false;     // one for good each: a stale translation is named by its root
    return V.ready = true;
}

// ---- handles: index | generation << 8
static uint64_t name(uint32_t i, uint32_t gen) { return i | (uint64_t)(gen & 0xFFFFFF) << 8; }
static Vm* vm_of(uint64_t h) {
    const uint32_t i = h & 0xFF;
    return i < HV_VMS && V.vm[i].used && name(i, V.vm[i].gen) == h ? &V.vm[i] : nullptr;
}
// a vcpu for this cpu alone until let_go: a second one that asks gets busy, not "no such"
static Vcpu* take(uint64_t h, bool* busy = nullptr) {
    if (busy) *busy = false;
    const uint32_t i = h & 0xFF;
    if (h >> 32 || i >= HV_VCPUS) return nullptr;
    if (__atomic_exchange_n(&V.cpu[i].busy, 1u, __ATOMIC_ACQUIRE)) { if (busy) *busy = true; return nullptr; }
    if (V.cpu[i].used && name(i, V.cpu[i].gen) == h) return &V.cpu[i];
    __atomic_store_n(&V.cpu[i].busy, 0u, __ATOMIC_RELEASE);
    return nullptr;
}
static void let_go(Vcpu* v) { __atomic_store_n(&v->busy, 0u, __ATOMIC_RELEASE); }

static void load(uint64_t vmcs) { asm volatile("vmptrld %0" :: "m"(vmcs) : "cc", "memory"); }
static void clear(uint64_t vmcs) { asm volatile("vmclear %0" :: "m"(vmcs) : "cc", "memory"); }
static uint64_t eptp(const Vm& m) { return m.root | (3u << 3) | 6; }

// ---- a guest's memory
// nobody is in the guest with an old translation and nobody goes in with one. a cpu in there gets kurono's
// interrupt; if kurono keeps that out, the end of its stay ends the wait
static void flush(Vm& m) {
    __atomic_add_fetch(&m.flush, 1ull, __ATOMIC_SEQ_CST);
    for (Vcpu& v : V.cpu) {
        if (!v.used || &V.vm[v.vm] != &m) continue;
        const uint32_t seen = __atomic_load_n(&v.left, __ATOMIC_SEQ_CST), on = v.on;
        if (!__atomic_load_n(&v.in, __ATOMIC_SEQ_CST)) continue;
        if (on && g_hv.cpu[on - 1]) hv_ipi_to(g_hv.cpu[on - 1]->apic, v.vector);
        const uint64_t t = rdtsc();
        while (__atomic_load_n(&v.in, __ATOMIC_SEQ_CST) && __atomic_load_n(&v.left, __ATOMIC_SEQ_CST) == seen) {
            asm volatile("pause");
            if (rdtsc() - t > STAY_TSC * 200 && !g_hv.hold && !g_hv.dead) hv_dead("a cpu does not come out of a guest", on, 0);
        }
    }
    while (m.limbo) { const uint64_t p = m.limbo; m.limbo = *hv_table_va(p); give_back(p); }
}
// the entry over gpa: at 2 mb when there is a large one, or none and nothing shall be made
static uint64_t* entry(Vm& m, uint64_t gpa, bool make, bool large, uint32_t* size) {
    uint64_t* t = hv_table_va(m.root);
    for (uint32_t s = 39; ; s -= 9) {
        uint64_t* e = &t[(gpa >> s) & 511];
        *size = s == 21 ? 512 : 1;
        if (s == 12 || (s == 21 && (*e & LARGE || (large && !*e)))) return e;
        if (!*e) { const uint64_t p = make ? page() : 0; if (!p) return nullptr; *e = p | 7; }
        t = hv_table_va(*e & ADDR);
    }
}
static bool in_ram(uint64_t pa, uint64_t len) {
    for (uint32_t i = 0; i < g_hv.nram; i++) if (pa >= g_hv.ram[i].base && pa < g_hv.ram[i].end && len <= g_hv.ram[i].end - pa) return true;
    return false;
}
static bool lendable(uint64_t pa, uint64_t n) {
    const uint64_t len = n << 12;
    if (pa >= g_hv.mem_top || len > g_hv.mem_top - pa || pa < 0x100000 || hv_ours(pa, len) || !in_ram(pa, len)) return false;
    // ordinary memory only: a device, the interrupt controllers too, answers to kurono alone
    for (uint64_t at = pa; at < pa + len; at += 4096) {
        if (hv_memory_type(at & ~0x1FFFFFull, 0x200000) == 6) { at |= 0x1FF000; continue; }
        if (hv_memory_type(at, 4096) != 6) return false;
    }
    return true;
}
static uint64_t map(uint64_t what, uint64_t gpa, uint64_t pa) {
    const uint64_t n = what >> 32, want = gpa & 0xFFF, rights = want & 7; gpa &= ~0xFFFull;
    if (!n || n > HV_VM_PAGES || (want & ~(HV_MAP_LARGE | 7u)) || !(rights & 1) || (pa & 0xFFF) || gpa >= GPA_TOP - (n << 12) || !lendable(pa, n)) return HV_BAD_CALL;
    if ((want & HV_MAP_LARGE) && (n != 512 || ((gpa | pa) & 0x1FFFFF))) return HV_BAD_CALL;     // the size kurono asked for, or no
    Hold h;
    Vm* m = vm_of(what & 0xFFFFFFFF);
    if (!m) return HV_BAD_CALL;
    bool large = (want & HV_MAP_LARGE) != 0;
    if (large && (rights & 4) && !V.itlb_safe) large = false;      // no executable 2 mb pages where a page size change can be a machine check
    const uint64_t bits = rights | WB;
    for (int put = 0; put < 2; put++)           // look first, so that a refusal leaves nothing half done
        for (uint64_t i = 0; i < n; ) {
            uint32_t size;
            uint64_t* e = entry(*m, gpa + (i << 12), true, large, &size);
            if (!e) return HV_BAD_CALL;
            const uint64_t at = pa + (i << 12);
            const uint64_t want = size == 512 ? ((*e & LARGE) ? ((at & ~0x1FFFFFull) | bits | LARGE) : (at | bits | LARGE)) : (at | bits);
            if (*e && (*e != want || (size == 512 && ((gpa + (i << 12)) ^ at) & 0x1FFFFF))) return HV_BAD_CALL;
            if (put) __atomic_store_n(e, want, __ATOMIC_SEQ_CST);
            i += size == 512 ? 512 - (((gpa >> 12) + i) & 511) : 1;
        }
    return 0;
}
static uint64_t unmap(uint64_t what, uint64_t gpa) {
    const uint64_t n = what >> 32, more = gpa & 0xFFF; gpa &= ~0xFFFull;
    if (n > HV_VM_PAGES || more > 1 || gpa >= GPA_TOP - (n << 12)) return HV_BAD_CALL;
    Hold h;
    Vm* m = vm_of(what & 0xFFFFFFFF);
    if (!m) return HV_BAD_CALL;
    uint64_t gone = 0;
    for (uint64_t i = 0; i < n; ) {             // a part of a large page: not taken apart, refused before anything changes
        uint32_t size; const uint64_t at = (gpa >> 12) + i;
        const uint64_t* e = entry(*m, at << 12, false, true, &size);
        if (e && size == 512 && *e && ((at & 511) || n - i < 512)) return HV_BAD_CALL;
        i += !e || size == 512 ? 512 - (at & 511) : 1;
    }
    for (uint64_t i = 0; i < n; ) {
        uint32_t size; const uint64_t at = (gpa >> 12) + i;
        uint64_t* e = entry(*m, at << 12, false, true, &size);
        if (e && *e) { __atomic_store_n(e, 0ull, __ATOMIC_SEQ_CST); gone += size; }
        const uint64_t step = !e || size == 512 ? 512 - (at & 511) : 1;
        i += step;
        if (!e || size == 512 || (((at + 1) & 511) && i < n)) continue;
        // the last look at this table: an empty one goes, so that a large page fits again
        uint64_t* t = (uint64_t*)((uint64_t)e & ~0xFFFull); uint32_t k = 0;
        while (k < 512 && !t[k]) k++;
        if (k < 512) continue;
        uint64_t* up = hv_table_va(m->root);
        for (uint32_t s = 39; s > 21; s -= 9) up = hv_table_va(up[(at << 12 >> s) & 511] & ADDR);
        __atomic_store_n(&up[(at >> 9) & 511], 0ull, __ATOMIC_SEQ_CST);
        const uint64_t pa = g_hv.phys + ((uint64_t)t - HV_VA);
        *t = m->limbo; m->limbo = pa;           // a cpu may still walk it until the flush: this link has no rights, so it leads nowhere
    }
    if (!more) flush(*m);
    return gone;
}
static void drop(uint64_t t, uint32_t s) {
    uint64_t* p = hv_table_va(t);
    for (uint32_t i = 0; i < 512; i++) if (p[i]) { if (s > 12 && !(p[i] & LARGE)) { drop(p[i] & ADDR, s - 9); give_back(p[i] & ADDR); } p[i] = 0; }
}

// ---- a guest cpu
static uint64_t cpu_create(uint64_t vm, uint64_t pa, uint64_t vector) {
    if ((pa & 0xFFF) || pa >= HV_PHYS_TOP || !lendable(pa, 1) || vector < 32 || vector > 255) return HV_BAD_CALL;
    Hold h;
    Vm* m = vm_of(vm);
    if (!m) return HV_BAD_CALL;
    for (uint32_t i = 0; i < HV_VCPUS; i++) {
        Vcpu& v = V.cpu[i];
        if (v.used || __atomic_exchange_n(&v.busy, 1u, __ATOMIC_ACQUIRE)) continue;
        v.vmcs = page();
        if (v.vmcs) {
            *(uint32_t*)hv_table_va(v.vmcs) = (uint32_t)rdmsr(MSR_VMX_BASIC) & 0x7FFFFFFF;
            clear(v.vmcs);
            v.gen++; v.vm = (uint32_t)(m - V.vm); v.vector = (uint32_t)vector; v.page = pa;
            v.on = v.in = v.last = 0; v.fresh = true; v.launched = v.rsp = 0;
            m->cpus++;
            __atomic_store_n(&v.used, true, __ATOMIC_SEQ_CST);
        }
        let_go(&v);
        return v.vmcs ? name(i, v.gen) : HV_BAD_CALL;
    }
    return HV_BAD_CALL;
}
// off this cpu: its state is in memory then and another one may load it
static void put(HvCpu* c, Vcpu* v) {
    clear(v->vmcs);
    v->launched = 0; v->rsp = 0;
    if (c->vcpu == (uint32_t)(v - V.cpu) + 1) c->vcpu = 0;
    __atomic_store_n(&v->on, 0u, __ATOMIC_SEQ_CST);
}
static void put_other(HvCpu* c, const Vcpu* keep) {
    if (!c->vcpu || &V.cpu[c->vcpu - 1] == keep) return;
    Vcpu* o = &V.cpu[c->vcpu - 1];
    while (__atomic_exchange_n(&o->busy, 1u, __ATOMIC_ACQUIRE)) asm volatile("pause");      // only for a look: it is on this cpu
    put(c, o);
    let_go(o);
}
static uint64_t cpu_destroy(HvCpu* c, uint64_t h) {
    Hold l;
    bool busy = false;
    Vcpu* v = take(h, &busy);
    if (!v) return busy ? HV_RUN_BUSY : HV_BAD_CALL;
    if (v->on && v->on != c->index + 1) { let_go(v); return HV_RUN_BUSY; }
    if (v->on) { put(c, v); load(c->vmcs_pa); }
    v->used = false; v->gen++;
    V.vm[v->vm].cpus--;
    give_back(v->vmcs);
    let_go(v);
    return 0;
}

static void get_fields(HvVcpu* p, uint64_t which) {
    for (uint64_t w = which; w; w &= w - 1) { const uint32_t i = (uint32_t)__builtin_ctzll(w); p->f[i] = vmread(g_field[i]); }
}
// the values kurono gave last, or that a guest cannot change without coming out
#define KEPT (VF_BIT(CR0_MASK) | VF_BIT(CR4_MASK) | VF_BIT(CR0_SHADOW) | VF_BIT(CR4_SHADOW) | VF_BIT(PROC) | VF_BIT(ENTRY_INTR) | VF_BIT(ENTRY_ERR) | \
              VF_BIT(ENTRY_LEN) | VF_BIT(TIMER) | VF_BIT(TSC_OFFSET) | VF_BIT(ACTIVITY))
#define ALL_FIELDS ((1ull << VF_COUNT) - 1)

// its vmcs becomes this cpu's. everything that is not kurono's to say is written here
static void bring(HvCpu* c, Vcpu* v) {
    put_other(c, v);
    const uint64_t pat = v->fresh ? vmread(F_G_PAT) : 0;     // kurono's: its vmcs is still the current one
    c->vcpu = (uint32_t)(v - V.cpu) + 1;    // before the load: an nmi in between leaves it for leave to clear
    load(v->vmcs);
    if (v->on) return;
    v->on = c->index + 1;
    hv_host_state(c);
    vmwrite(F_H_RIP, (uint64_t)hv_guest_exit);
    v->rsp = 0;
    if (v->fresh) {
        v->fresh = false;
        for (uint32_t i = 0; i < VF_COUNT; i++) if (i != VF_PROC && i != VF_ENTRY_CTL) vmwrite(g_field[i], 0);
        vmwrite(F_PIN, V.pin); vmwrite(F_PROC, V.proc); vmwrite(F_PROC2, V.proc2); vmwrite(F_EXIT_CTL, V.exit); vmwrite(F_ENTRY_CTL, V.entry);
        vmwrite(F_EXC_BITMAP, EXC_INTERCEPT); vmwrite(F_PF_MASK, 0); vmwrite(F_PF_MATCH, 0); vmwrite(F_CR3_TARGETS, 0);
        vmwrite(F_EXIT_ST_N, 0); vmwrite(F_EXIT_LD_N, 0); vmwrite(F_ENTRY_LD_N, 0);
        vmwrite(0x4020, 128); vmwrite(0x4022, 4096);        // a cpu that spins on a lock comes out
        vmwrite(F_MSR_BITMAP, V.bitmap);
        vmwrite(F_LINK, ~0ull); vmwrite(F_G_DEBUGCTL, 0); vmwrite(F_G_PAT, pat);
        vmwrite(F_EPTP, eptp(V.vm[v->vm]));
        vmwrite(F_VPID, 2 + (uint64_t)(v - V.cpu));
        vmwrite(F_CR0_MASK, CR0_NE | CR0_CACHE); vmwrite(F_CR4_MASK, ~CR4_GUEST);
        v->tsc = 0; v->timer = 0; v->timer_off = true;
    }
}
static void forget_linear(const Vcpu* v) {
    uint64_t d[2] = { 2 + (uint64_t)(v - V.cpu), 0 };
    asm volatile("invvpid %0,%1" :: "m"(d), "r"(1ull) : "cc", "memory");
}

// kurono's values as they may stand in the vmcs; false = refused. what makes no sense but harms only the
// guest is left to the processor, which says no at the entry
static bool allowed(uint32_t i, uint64_t* v) {
    switch (i) {
        case VF_CR0: if (*v >> 32) return false; *v = (*v & ~CR0_CACHE) | CR0_NE; return true;
        case VF_CR4: if (*v & ~(CR4_GUEST | CR4_VMXE)) return false; *v |= CR4_VMXE; return true;
        case VF_CR0_MASK: *v |= CR0_NE | CR0_CACHE; return true;
        case VF_CR4_MASK: *v |= ~CR4_GUEST; return true;
        case VF_EFER: return !(*v & ~0xD01ull);
        // "blocked by nmi" is the guest's own here (virtual nmis). asleep until SIPI: no nmi would reach that cpu
        case VF_ACTIVITY: return *v <= 1;
        case VF_INTERRUPTIBILITY: return !(*v & ~0xBull);
        case VF_ENTRY_INTR: { const uint32_t t = (*v >> 8) & 7; return !(*v >> 31) || (!(*v >> 32) && t != 1 && t != 7); }
        case VF_ENTRY_LEN: return *v <= 15;
        case VF_PROC: *v = V.proc | (*v & PROC_WINDOW); return true;
        case VF_ENTRY_CTL: *v = V.entry | (*v & ENTRY_IA32E); return true;
        default: return true;
    }
}

static void swap_out(HvCpu* c, uint64_t* gs) {
    if (!c->swapped) return;
    if (gs) *gs = rdmsr(MSR_KERNEL_GS);
    for (uint32_t i = 0; i < 6; i++) if (c->own_msr[i] != ~0ull) wrmsr(g_msr[i], c->own_msr[i]);
    c->swapped = false;
}
static bool swap_in(HvCpu* c, const uint64_t* m) {
    const uint32_t n = V.proc2 & PROC2_RDTSCP ? 6 : 5;
    for (uint32_t i = 0; i < 6; i++) c->own_msr[i] = ~0ull;
    c->swapped = true;
    for (uint32_t i = 0; i < n; i++) {
        // lstAR, cstar and sfmask are fixed once set by kurono: remember them instead of reading every stay
        const int keep = i >= 2 && i <= 4 ? (int)i - 2 : -1;
        uint64_t own;
        if (keep >= 0 && c->keep_ok[keep]) own = c->keep_msr[keep];
        else {
            own = rdmsr(g_msr[i]);
            if (keep >= 0) { c->keep_msr[keep] = own; c->keep_ok[keep] = true; }
        }
        if (i && own == m[i]) continue;
        c->own_msr[i] = own;
        if (hv_wrmsr_safe(g_msr[i], m[i])) return false;       // not an address, not a mask
    }
    return true;
}

// the caches and buffers the cpu may not keep clear itself, cleared at both sides of a stay.
static void spec_flush(HvCpu* c) {
    if (!V.rdcl_safe) {
        if (V.l1d_flush) wrmsr(0x10B, 1); else asm volatile("wbinvd" ::: "memory");
        c->l1d_flushes++;
    }
    if (!V.mds_safe) {
        static const uint16_t mds_sel = 0x10;
        asm volatile("verw %0" :: "m"(mds_sel) : "memory");
        c->buffers++;
    }
}
static void spec_change(HvCpu* c, uint64_t tag) {
    if (c->spec_tag == tag) return;
    if (V.ibpb) { wrmsr(0x49, 1); c->ibpbs++; }
    c->spec_tag = tag;
}

// the guest's vmcs is loaded and stays loaded; kurono's comes back in hv_guest_call
static uint64_t run(HvCpu* c, Vcpu* v, bool forget, uint64_t* second) {
    HvVcpu* p = (HvVcpu*)hv_phys(v->page);
    // one read of kurono's page, everything after it is about this copy: it can change the page meanwhile
    struct { uint64_t r[16], cr2, msr[6], f[64]; } in;
    const volatile HvVcpu* q = p;
    uint64_t dirty = q->dirty;
    if (dirty & ~ALL_FIELDS) { *second = 64; return HV_RUN_REFUSED; }
    for (uint32_t i = 0; i < 16; i++) in.r[i] = q->r[i];
    in.cr2 = q->cr2;
    for (uint32_t i = 0; i < 6; i++) in.msr[i] = q->msr[i];
    for (uint64_t w = dirty; w; w &= w - 1) {
        const uint32_t i = (uint32_t)__builtin_ctzll(w);
        in.f[i] = q->f[i];
        if (!allowed(i, &in.f[i])) { *second = i; return HV_RUN_REFUSED; }
    }
    const bool moved = v->last != c->index + 1;
    bring(c, v);
    v->last = c->index + 1;
    for (uint64_t w = dirty & ~(VF_BIT(TIMER) | VF_BIT(TSC_OFFSET)); w; w &= w - 1) { const uint32_t i = (uint32_t)__builtin_ctzll(w); vmwrite(g_field[i], in.f[i]); }
    p->dirty = 0;
    // time: kurono's own offset is below the guest's too (it stood still during a question)
    static uint32_t s_rate = 0; if (!s_rate) s_rate = 32 + (rdmsr(MSR_VMX_MISC) & 31);
    const uint32_t most = (uint32_t)(STAY_TSC >> (s_rate - 32));
    const uint64_t off = c->tsc + (dirty & VF_BIT(TSC_OFFSET) ? in.f[VF_TSC_OFFSET] : q->f[VF_TSC_OFFSET]);
    if (off != v->tsc || moved) vmwrite(F_TSC_OFFSET, v->tsc = off);
    if (dirty & VF_BIT(TIMER)) { v->timer = in.f[VF_TIMER] < most ? (uint32_t)in.f[VF_TIMER] : most; v->timer_off = true; }
    if (v->timer_off) { vmwrite(F_G_TIMER, v->timer); v->timer_off = false; }
    if (moved || forget) forget_linear(v);

    uint64_t own_cr2; asm volatile("mov %%cr2,%0" : "=r"(own_cr2));
    uint64_t out = HV_RUN_EXIT;
    bool ran = false; int bad = 0;
    if (!swap_in(c, in.msr)) { swap_out(c, nullptr); *second = 65; return HV_RUN_REFUSED; }
    asm volatile("mov %0,%%cr2" :: "r"(in.cr2));
    // from here an nmi sets the timer to zero, so a guest that is entered all the same comes out before its first step
    __atomic_store_n(&v->in, 1u, __ATOMIC_SEQ_CST);
    c->in_guest = 1; asm volatile("" ::: "memory");
    Vm& m = V.vm[v->vm];
    const uint64_t gen = __atomic_load_n(&m.flush, __ATOMIC_SEQ_CST);
    if (c->seen[v->vm] != gen) {
        uint64_t d[2] = { eptp(m), 0 };
        asm volatile("invept %0,%1" :: "m"(d), "r"(V.invept) : "cc", "memory");
        c->seen[v->vm] = gen;
    }
    uint64_t t = 0;
    if (!hv_stop_wanted(c)) {
        spec_change(c, (uint64_t)V.vm[v->vm].gen << 32 | (uint64_t)v->gen << 16 | (uint64_t)(v - V.cpu));
        spec_flush(c);
        t = rdtsc();
        bad = hv_guest_enter(in.r, !v->launched, &v->rsp);
        t = rdtsc() - t;
        spec_flush(c);
        if (V.ibpb) { wrmsr(0x49, 1); c->ibpbs++; }      // nothing of the guest's flow reaches kurono
        c->spec_tag = 0;                                // and the next guest gets its own clear again
        ran = true;
    }
    if (c->in_guest == 2) v->timer_off = true;
    c->in_guest = 0; asm volatile("" ::: "memory");
    __atomic_add_fetch(&v->left, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&v->in, 0u, __ATOMIC_SEQ_CST);
    if (ran) { asm volatile("mov %%cr2,%0" : "=r"(in.cr2)); }
    asm volatile("mov %0,%%cr2" :: "r"(own_cr2));
    swap_out(c, &in.msr[0]);
    c->cycles -= t;
    if (bad) { *second = vmread(F_INSTR_ERR); return HV_RUN_FAILED; }

    uint64_t x[VX_COUNT] = {}, valid = KEPT;
    if (ran) {
        c->guest_exits++;
        x[VX_REASON] = vmread(F_REASON);
        const uint32_t why = (uint32_t)x[VX_REASON] & 0xFFFF;
        const bool entered = !(x[VX_REASON] >> 31 & 1);
        if (entered) { v->launched = 1; p->f[VF_ENTRY_INTR] = 0; }
        if (why == X_NMI) {
            x[VX_INTR] = vmread(F_EXIT_INTR);
            x[VX_QUAL] = vmread(F_QUAL);             // the dr6 bits of a #db
            if ((x[VX_INTR] >> 8 & 7) == 2) { asm volatile("int $2"); x[VX_REASON] = 1; }       // ring -1's or kurono's: it gets its own on the way back
            else x[VX_INTR_ERR] = vmread(g_why[VX_INTR_ERR]);
        } else if (why == X_INIT && entered) {
            if (c->index == 0) hv_reset();
            hv_guest_reset(c->index); x[VX_REASON] = 1;
        }
        const uint32_t w = (uint32_t)x[VX_REASON] & 0xFFFF;
        if (w > 7) x[VX_QUAL] = vmread(F_QUAL);
        if (w > 7 && w != X_TIMER && w != X_EPT) { x[VX_LEN] = vmread(F_INSTR_LEN); }
        if (w == X_NMI) x[VX_LEN] = vmread(F_INSTR_LEN);
        if (w == X_EPT || w == X_EPT_MISCONFIG) x[VX_GPA] = vmread(F_GPA);
        if (w == 46 || w == 47) x[VX_INFO] = vmread(g_why[VX_INFO]);
        x[VX_VECT] = vmread(F_VECT_INFO);
        if (x[VX_VECT] >> 31 & 1) x[VX_LEN] = vmread(F_INSTR_LEN);
        if ((x[VX_VECT] >> 31 & 1) && (x[VX_VECT] >> 11 & 1)) x[VX_VECT_ERR] = vmread(g_why[VX_VECT_ERR]);
        uint64_t hot = VF_BIT(RIP) | VF_BIT(RFLAGS) | VF_BIT(INTERRUPTIBILITY);
        if (w == X_EPT) hot |= VF_BIT(CR0) | VF_BIT(CR3) | VF_BIT(CR4) | VF_BIT(EFER) | VF_BIT(CS_BASE) | VF_BIT(CS_AR);
        else if (w == X_CR) hot |= VF_BIT(CR0) | VF_BIT(CR3) | VF_BIT(CR4) | VF_BIT(EFER) | VF_BIT(ENTRY_CTL) | VF_BIT(RSP);
        else if (w == X_CPUID) hot |= VF_BIT(CR4);
        get_fields(p, hot);
        valid |= hot;
        for (uint32_t i = 0; i < 16; i++) p->r[i] = in.r[i];
        p->cr2 = in.cr2;
        p->msr[0] = in.msr[0];
        for (uint32_t i = 0; i < VX_COUNT; i++) p->x[i] = x[i];
        p->valid = valid;
    } else {
        p->x[VX_REASON] = 1; p->x[VX_VECT] = 0;         // as if an interrupt had come: nothing of the guest changed
    }
    return out;
}

void hv_guest_leave(HvCpu* c) {
    c->in_guest = 0;
    swap_out(c, nullptr);
    if (c->vcpu) { clear(V.cpu[c->vcpu - 1].vmcs); c->vcpu = 0; }
    load(c->vmcs_pa);
}
void hv_guest_fresh() {
    V.lock = 0; V.free = V.next = V.used = 0; V.ready = false;
    for (Vcpu& v : V.cpu) { if (v.used) v.gen++; v.used = false; v.busy = v.on = v.in = 0; }
    for (HvCpu* c : g_hv.cpu) if (c) { c->keep_ok[0] = c->keep_ok[1] = c->keep_ok[2] = false; c->cut_valid = false; }
    for (Vm& m : V.vm) { if (m.used) m.gen++; m.used = false; m.cpus = 0; m.root = m.limbo = 0; m.flush++; }
}
uint64_t hv_guest_count(uint64_t what) {
    uint64_t n = 0;
    if (what == HV_COUNT_GUEST_PAGES) return V.used;
    if (what == HV_COUNT_SPEC) spec_probe();
    if (what == HV_COUNT_SPEC) return (V.rdcl_safe ? 1u : 0u) | (V.mds_safe ? 2u : 0u) | (V.itlb_safe ? 4u : 0u) |
        (V.ibpb ? 8u : 0u) | (V.l1d_flush ? 16u : 0u) | (V.md_clear ? 32u : 0u) | (g_hv.spec_ibrs ? 64u : 0u) | (V.bhi_safe ? 128u : 0u);
    if (what == HV_COUNT_GUEST_EXITS) { for (HvCpu* c : g_hv.cpu) if (c) n += c->guest_exits; return n; }
    if (what == HV_COUNT_L1D || what == HV_COUNT_IBPB || what == HV_COUNT_BUFFERS) {
        for (HvCpu* c : g_hv.cpu) if (c) n += what == HV_COUNT_L1D ? c->l1d_flushes : what == HV_COUNT_IBPB ? c->ibpbs : c->buffers;
        return n;
    }
    for (const Vm& m : V.vm) n += m.used;
    for (const Vcpu& v : V.cpu) n += (uint64_t)v.used << 32;
    return n;
}

uint64_t hv_guest_call(HvCpu* c, HvRegs* r) {
    const uint64_t a = r->r[RBX], b = r->r[RCX], d = r->r[RDX];
    // not before the seals are closed: what is a guest's then could be sealed too late
    if (!g_hv.closed) return HV_BAD_CALL;
    if (r->r[RAX] == HV_CALL_VM_CAP) return a >= MSR_VMX_BASIC && a <= MSR_VMX_TRUE_ENTRY && g_hv.vm_len ? rdmsr((uint32_t)a) : HV_BAD_CALL;
    switch (r->r[RAX]) {
        case HV_CALL_VM_CREATE: {
            Hold h;
            if (!ready()) return HV_BAD_CALL;
            for (uint32_t i = 0; i < HV_VMS; i++) if (!V.vm[i].used) { V.vm[i].used = true; V.vm[i].gen++; V.vm[i].cpus = 0; return name(i, V.vm[i].gen); }
            return HV_BAD_CALL;
        }
        case HV_CALL_VM_DESTROY: {
            Hold h;
            Vm* m = vm_of(a);
            if (!m || m->cpus) return HV_BAD_CALL;
            flush(*m);                          // nobody is in there: this only makes every cpu forget it before the next one
            drop(m->root, 39);
            m->used = false; m->gen++;
            return 0;
        }
        case HV_CALL_CPU_CREATE: return cpu_create(a, b, d);
        case HV_CALL_CPU_DESTROY: return cpu_destroy(c, a);
        case HV_CALL_VM_MAP: return map(a, b, d);
        case HV_CALL_VM_UNMAP: return unmap(a, b);
        default: break;
    }
    bool busy = false;
    Vcpu* v = b > 1 ? nullptr : take(a, &busy);
    if (!v) return busy ? HV_RUN_BUSY : HV_BAD_CALL;
    uint64_t out = 0, second = 0;
    if (v->on && v->on != c->index + 1) out = r->r[RAX] == HV_CALL_CPU_RUN ? HV_RUN_ELSEWHERE : HV_RUN_BUSY;
    else if (r->r[RAX] == HV_CALL_CPU_RUN) { out = run(c, v, b, &second); r->r[RDX] = second; }
    else if (r->r[RAX] == HV_CALL_CPU_PUT) { if (v->on) put(c, v); }
    else {
        HvVcpu* p = (HvVcpu*)hv_phys(v->page);
        const uint64_t dirty = *(volatile uint64_t*)&p->dirty;
        const bool tied = v->on == c->index + 1;
        bring(c, v);
        get_fields(p, ALL_FIELDS & ~KEPT & ~dirty);
        p->valid = ALL_FIELDS;
        if (!tied) { load(c->vmcs_pa); put(c, v); }    // a read does not keep a cpu for the vcpu it only looked at
    }
    if (r->r[RAX] != HV_CALL_CPU_PUT) load(c->vmcs_pa);
    let_go(v);
    return out;
}

#include "hv.h"
#include "ept.h"
// how a cpu goes under the hypervisor. hv_join runs on kurono's stack and page tables
// with interrupts off; after vmlaunch that cpu is a guest and only comes back through
// hv_exit_entry.

HvShared g_hv;
static uint64_t  g_idt[64] __attribute__((aligned(16)));
static uint64_t* g_pt[48];          // host page tables of the region, 4 kb steps
static HvMtrr    g_mtrr;

static uint64_t take_pages(uint32_t n, uint64_t** va) {
    *va = nullptr;
    uint64_t off = __atomic_fetch_add(&g_hv.next_page, (uint64_t)n << 12, __ATOMIC_SEQ_CST);
    if (off + ((uint64_t)n << 12) > g_hv.top) return 0;
    *va = (uint64_t*)(HV_VA + off);
    return g_hv.phys + off;
}
static uint64_t take_page(uint64_t** va) { return take_pages(1, va); }
int hv_memory_type(uint64_t pa, uint64_t len) { return hv_mtrr_type(g_mtrr, pa, len); }
uint64_t hv_take_page(uint64_t** va) { return take_pages(1, va); }

static bool host_tables() {
    uint64_t *l4, *l3, *l2;
    uint64_t p4 = take_page(&l4), p3 = take_page(&l3), p2 = take_page(&l2);
    if (!p4 || !p3 || !p2) return false;
    l4[511] = p3 | 3;
    l3[510] = p2 | 3;
    const uint64_t nx = 1ull << 63;
    for (uint32_t i = 0; i < (g_hv.bytes >> 21); i++) {
        uint64_t p1 = take_page(&g_pt[i]);
        if (!p1) return false;
        l2[i] = p1 | 3;
        for (uint32_t k = 0; k < 512; k++) {
            uint64_t off = ((uint64_t)i * 512 + k) << 12, va = HV_VA + off;
            uint64_t bits = va < (uint64_t)hv_text_end ? 1 : va < (uint64_t)hv_rodata_end ? (1 | nx) : (3 | nx);
            g_pt[i][k] = (g_hv.phys + off) | bits;
        }
    }
    uint64_t *a3, *b3;
    uint64_t pa3 = take_page(&a3), pb3 = take_page(&b3);
    if (!pa3 || !pb3) return false;
    for (uint64_t i = 0; i < 512; i++) { a3[i] = (i << 30) | 0x83 | nx; b3[i] = (i << 30) | 0x8B | nx; }   // pwt = pat 1 = write-combining
    l4[256] = pa3 | 3;
    l4[257] = pb3 | 3;
    g_hv.host_cr3 = p4;
    return true;
}

static void unmap_host(const void* va) {
    uint64_t pg = ((uint64_t)va - HV_VA) >> 12;
    g_pt[pg >> 9][pg & 511] = 0;
}

static void read_mtrrs() {
    uint32_t a, b, c, d;
    cpuid(0x80000008, 0, &a, &b, &c, &d);
    g_mtrr.phys_mask = (1ull << (a & 0xFF)) - 1;
    uint64_t cap = rdmsr(MSR_MTRRCAP);
    g_mtrr.def = rdmsr(MSR_MTRR_DEF);
    if (!(cap & (1u << 8))) g_mtrr.def &= ~(1ull << 10);
    if (g_mtrr.def & (1u << 10)) {
        g_mtrr.fix[0] = rdmsr(MSR_MTRR_FIX64K);
        for (uint32_t i = 0; i < 2; i++) g_mtrr.fix[1 + i] = rdmsr(MSR_MTRR_FIX16K + i);
        for (uint32_t i = 0; i < 8; i++) g_mtrr.fix[3 + i] = rdmsr(MSR_MTRR_FIX4K + i);
    }
    g_mtrr.n = (uint32_t)(cap & 0xFF);
    if (g_mtrr.n > 32) g_mtrr.n = 32;
    for (uint32_t i = 0; i < g_mtrr.n; i++) {
        g_mtrr.base[i] = rdmsr(MSR_MTRR_PHYS0 + i * 2);
        g_mtrr.mask[i] = rdmsr(MSR_MTRR_PHYS0 + i * 2 + 1);
    }
}

// reads go through, except the vt-x ones. writes are refused unless listed: some msrs make
// the cpu write memory by itself, past every page table (intel pt, the debug store, a moved
// apic page), and nobody can name them all for cpus to come. the first list costs nothing,
// the second exits and is looked at in do_msr.
static const uint32_t g_free_writes[] = {
    0x49, 0xE1, 0x10B, 0x122,                           // ibpb, umwait, tsx
    0x199, 0x1B0, 0x770, 0x774, 0x6E0, MSR_PAT,         // speed and power hints, tsc deadline
    MSR_SYSENTER_CS, MSR_SYSENTER_ESP,
    0xC0000081, MSR_FS_BASE, MSR_GS_BASE, MSR_KERNEL_GS, 0xC0000103,
};
bool hv_msr_looked_at(uint32_t m) {
    return m == MSR_APIC_BASE || m == MSR_XSS || m == MSR_EFER || m == MSR_LSTAR || m == MSR_CSTAR || m == MSR_SFMASK || m == MSR_SYSENTER_EIP;
}
static bool msr_bitmap() {
    uint64_t* va;
    g_hv.msr_bitmap = take_page(&va);
    if (!g_hv.msr_bitmap) return false;
    uint8_t* rd = (uint8_t*)va;
    uint8_t* wr = rd + 0x800;
    auto set = [](uint8_t* m, uint32_t n) { m[n >> 3] |= (uint8_t)(1u << (n & 7)); };
    set(rd, MSR_FEATURE_CONTROL);
    for (uint32_t m = MSR_VMX_BASIC; m <= MSR_VMX_LAST; m++) set(rd, m);
    for (uint32_t i = 0; i < 0x800; i++) wr[i] = 0xFF;
    auto free_ = [&](uint32_t n) { uint8_t* b = n >= 0xC0000000 ? wr + 0x400 : wr; n &= 0x1FFF; b[n >> 3] &= (uint8_t)~(1u << (n & 7)); };
    for (uint32_t n : g_free_writes) free_(n);
    for (uint32_t n = 0x800; n < 0x900; n++) free_(n);  // the apic in x2 mode
    return true;
}

static const uint8_t* keep(const uint8_t* src, uint64_t len) {
    uint64_t* va;
    if (!take_pages((uint32_t)((len + 4095) >> 12), &va)) return nullptr;
    for (uint64_t i = 0; i < len; i++) ((uint8_t*)va)[i] = src[i];
    return (const uint8_t*)va;
}

static void keep_image(const HvBoot* b) {
    HvImage& m = g_hv.image;
    if (!b->data_len || b->data_len > HV_MAX_DATA || !b->mbi_len || b->mbi_len > HV_MAX_MBI || b->mbi_digit >= b->mbi_len) return;
    const uint64_t r[3][2] = { { b->data_phys, b->data_len }, { b->mbi_phys, b->mbi_len }, { b->zero_phys, b->zero_len } };
    for (auto& x : r) if (x[0] >= (1ull << 32) || x[1] > (1ull << 24) || (x[0] < b->phys + b->bytes && x[0] + x[1] > b->phys)) return;
    if (b->entry_phys >= (1ull << 32)) return;
    m.data = keep(b->data, b->data_len);
    m.mbi = keep(b->mbi, b->mbi_len);
    if (!m.data || !m.mbi) return;
    m.data_phys = b->data_phys; m.mbi_phys = b->mbi_phys; m.mbi_digit = b->mbi_digit;
    m.zero_phys = b->zero_phys; m.zero_len = b->zero_len; m.entry_phys = b->entry_phys;
    m.data_len = (uint32_t)b->data_len; m.mbi_len = (uint32_t)b->mbi_len;       // these two say that it is complete
}

static int init_once(const HvBoot* b) {
    if (b->magic != HV_MAGIC || b->bytes_struct != sizeof(HvBoot) || (b->phys & 0x1FFFFF) || b->phys >= HV_PHYS_TOP || b->hang_secs < 2 || b->hang_secs > 120 || (b->pic_room && b->pic_room != HV_PIC_BYTES) || (b->ask_room && (b->ask_room < HV_ASK_BYTES || b->ask_room > HV_ASK_MOST || (b->ask_room & 0x1FFFFF))) || (b->vm_room && b->vm_room != HV_VM_BYTES) || (b->bytes - b->pic_room - b->ask_room - b->vm_room != HV_BYTES && b->bytes - b->pic_room - b->ask_room - b->vm_room != HV_BYTES + HV_DMA_BYTES) || b->nunits > HV_MAX_UNITS) return HVE_BOOT;
    g_hv.phys = b->phys;
    g_hv.bytes = b->bytes;
    g_hv.pic_room = b->pic_room;
    g_hv.ask_room = b->ask_room;
    g_hv.top = b->bytes - b->pic_room - b->ask_room - b->vm_room;       // pages, questions, guests, pictures
    g_hv.vm_at = g_hv.top + b->ask_room;
    g_hv.vm_len = b->vm_room;
    if (b->nranges > HV_MAX_RAM) return HVE_BOOT;
    for (uint32_t i = 0; i < b->nranges; i++) {
        if (b->ram[i].end <= b->ram[i].base || b->ram[i].end > HV_PHYS_TOP) return HVE_BOOT;
        g_hv.ram[i] = b->ram[i];
    }
    g_hv.nram = b->nranges;
    if (b->npm1 > HV_MAX_PM1) return HVE_BOOT;
    for (uint32_t i = 0; i < b->npm1; i++) { g_hv.pm1_port[i] = b->pm1_port[i]; g_hv.pm1_off[i] = b->pm1_off[i] & 7; }
    g_hv.npm1 = b->npm1;
    g_hv.hang_secs = g_hv.limit = b->hang_secs;
    g_hv.spec = b->spec;
    { uint32_t a7, b7, c7, d7; cpuid(7, 0, &a7, &b7, &c7, &d7); g_hv.spec_ibrs = (d7 & (1u << 26)) != 0;
      uint64_t arch = (d7 & (1u << 29)) ? rdmsr(0x10A) : 0;
      if (b->spec == 1 || b->spec == 3) arch &= ~(1ull << 20);       // test: pretend BHI is not reported safe
      if (b->spec == 3) arch |= 1ull << 15;      // test: bit 15 says safe while BHI_NO (bit 20) says affected
      g_hv.spec_bhi = !(arch & (1ull << 20)); }
    g_hv.timer = (uint32_t)(HV_TICK_TSC >> (rdmsr(MSR_VMX_MISC) & 31));
    g_hv.next_page = (uint64_t)hv_image_end - HV_VA;
    if (!host_tables() || !msr_bitmap()) return HVE_MEM;
    hv_idt_fill(g_idt);
    read_mtrrs();
    uint64_t top = g_mtrr.phys_mask + 1;
    // memory encryption can take address bits as key numbers: the same memory would show up
    // again above, ours too
    uint32_t a, bx, cx, d;
    cpuid(7, 0, &a, &bx, &cx, &d);
    if (cx & (1u << 13)) { uint64_t t = rdmsr(MSR_TME_ACTIVATE); if (t & 2) top >>= (t >> 32) & 15; }
    if (top > (1ull << 46)) top = 1ull << 46;
    g_hv.mem_top = top;
    uint64_t root = hv_ept_build(g_mtrr, top, g_hv.phys, g_hv.bytes, take_page);
    if (!root) return HVE_MEM;
    keep_image(b);
    for (uint32_t i = 0; i < b->nunits; i++) {
        uint64_t u = b->unit[i];
        if ((u & 0xFFF) || !u || u >= HV_PHYS_TOP || (u >= b->phys && u < b->phys + b->bytes)) return HVE_BOOT;
        g_hv.unit[i] = u;
    }
    g_hv.nunits = b->nunits;
    uint64_t *ia, *ib;
    if (!(g_hv.io_a = take_page(&ia)) || !(g_hv.io_b = take_page(&ib))) return HVE_MEM;
    hv_record_start(b);
    // the old keyboard controller, only where its keyboard answers: then Ctrl+Alt+Del is ours
    g_hv.keys = g_hv.ask_room && hv_keys_on();
    if (g_hv.keys) ((uint8_t*)ia)[0x60 / 8] = 0x11;
    // pm1 control ports are watched from the start: only a write that asks for off gets through
    for (uint32_t k = 0; k < g_hv.npm1; k++) for (uint32_t o = 0; o < 4; o++) {
        const uint32_t port = (uint32_t)g_hv.pm1_port[k] + o;
        uint8_t* m = port < 0x8000 ? (uint8_t*)ia : (uint8_t*)ib;
        const uint32_t n = port & 0x7FFF;
        m[n >> 3] |= (uint8_t)(1u << (n & 7));
    }
    g_hv.eptp = root | (3u << 3) | 6;       // 4 levels, tables read write-back
    return HVE_OK;
}

uint64_t* hv_table_va(uint64_t pa) { return (uint64_t*)(HV_VA + pa - g_hv.phys); }

void hv_flush_ept() {
    uint64_t desc[2] = { 0, 0 };
    asm volatile("invept %0,%1" :: "m"(desc), "r"(2ull) : "cc", "memory");
}

// only while the boot cpu is alone under it, at the first start or after another one: no other cpu holds old translations then,
// and nobody can use this call later to break kurono. the items are only written down;
// the close puts them all into the ept at once, with one flush.
uint64_t hv_seal(uint64_t what, uint64_t pa, uint64_t len) {
    if (g_hv.closed || !g_hv.cpu[0] || hv_others_running(g_hv.cpu[0], true)) return HV_BAD_CALL;
    if (what != HV_SEAL_CLOSE) {
        if (what < HV_SEAL_CODE || what >= HV_SEAL_CLOSE || g_hv.seal[what].len) return HV_BAD_CALL;
        if ((pa | len) & 0xFFF || !len || len > (1ull << 30) || pa > (1ull << 40)) return HV_BAD_CALL;
        if (pa < g_hv.phys + g_hv.bytes && pa + len > g_hv.phys) return HV_BAD_CALL;
        g_hv.seal[what].pa = pa;
        g_hv.seal[what].len = len;
        if (what == HV_SEAL_IDT) g_hv.idt_va = vmread(F_G_IDTR_BASE);
        return 0;
    }
    g_hv.closed = true;
    bool ok = true;
    for (uint32_t i = HV_SEAL_CODE; i < HV_SEAL_CLOSE; i++) {
        if (!g_hv.seal[i].len || g_hv.seal[i].done) continue;
        g_hv.seal[i].done = true;
        if (!hv_ept_protect(g_hv.eptp & ~0xFFFull, g_hv.seal[i].pa, g_hv.seal[i].len,
                            i == HV_SEAL_CODE || i == HV_SEAL_BOOT ? 5 : 1, take_page, hv_table_va)) ok = false;
    }
    // the way in for a cpu that wakes late: nobody may change it
    if (!g_hv.back && !hv_ept_protect(g_hv.eptp & ~0xFFFull, HV_TRAMP, 4096, 1, hv_take_page, hv_table_va)) ok = false;
    hv_flush_ept();
    hv_dma_ept_changed();
    return ok ? 0 : HV_BAD_CALL;
}

// want: must be there. like: taken when the cpu has it. never: must not be forced on.
void hv_guest_init_state(HvRegs* r);
static bool ctl(uint32_t msr, uint32_t want, uint32_t like, uint32_t never, uint32_t* out) {
    uint64_t v = rdmsr(msr);
    uint32_t x = ((want | like) & (uint32_t)(v >> 32)) | (uint32_t)v;
    *out = x;
    return (x & want) == want && !(x & never);
}

struct __attribute__((packed)) Dtr { uint16_t lim; uint64_t base; };

static void guest_seg(uint32_t i, uint16_t sel) {
    uint32_t lar = 0, lim = 0; uint8_t ok = 0;
    asm volatile("lar %2,%0; setz %1" : "=r"(lar), "=qm"(ok) : "r"((uint32_t)sel) : "cc");
    bool use = ok && (sel & ~3u);
    if (use) asm volatile("lsl %1,%0" : "=r"(lim) : "r"((uint32_t)sel) : "cc");
    vmwrite(F_G_ES_SEL + i * 2, sel);
    vmwrite(F_G_ES_LIM + i * 2, lim);
    vmwrite(F_G_ES_AR + i * 2, use ? (((lar >> 8) & 0xF0FF) | 1) : 0x10000);
    vmwrite(F_G_ES_BASE + i * 2, 0);
}

static void guest_segs() {
    uint16_t es, cs, ss, ds, fs, gs, ldt, tr;
    asm volatile("mov %%es,%0; mov %%cs,%1; mov %%ss,%2; mov %%ds,%3" : "=r"(es), "=r"(cs), "=r"(ss), "=r"(ds));
    asm volatile("mov %%fs,%0; mov %%gs,%1; sldt %2; str %3" : "=r"(fs), "=r"(gs), "=r"(ldt), "=r"(tr));
    guest_seg(0, es); guest_seg(1, cs); guest_seg(2, ss); guest_seg(3, ds); guest_seg(4, fs); guest_seg(5, gs);
    vmwrite(F_G_FS_BASE, rdmsr(MSR_FS_BASE));
    vmwrite(F_G_GS_BASE, rdmsr(MSR_GS_BASE));
    Dtr g, i;
    asm volatile("sgdt %0; sidt %1" : "=m"(g), "=m"(i));
    vmwrite(F_G_GDTR_BASE, g.base); vmwrite(F_G_GDTR_LIM, g.lim);
    vmwrite(F_G_IDTR_BASE, i.base); vmwrite(F_G_IDTR_LIM, i.lim);
    (void)ldt;                                      // kurono has none
    vmwrite(F_G_LDTR_SEL, 0); vmwrite(F_G_LDTR_BASE, 0); vmwrite(F_G_LDTR_LIM, 0); vmwrite(F_G_LDTR_AR, 0x10000);
    // the vmcs wants a busy tss even where none is loaded yet (a cpu fresh from SIPI)
    uint64_t tb = 0, tl = 0x67;
    if (tr & ~7u) {
        const uint32_t* d = (const uint32_t*)(g.base + (tr & ~7u));
        tb = (d[0] >> 16) | ((d[1] & 0xFFull) << 16) | (d[1] & 0xFF000000ull) | ((uint64_t)d[2] << 32);
        tl = (d[0] & 0xFFFF) | (d[1] & 0xF0000);
        if (d[1] & (1u << 23)) tl = (tl << 12) | 0xFFF;
    }
    vmwrite(F_G_TR_SEL, tr); vmwrite(F_G_TR_BASE, tb); vmwrite(F_G_TR_LIM, tl);
    vmwrite(F_G_TR_AR, tl > 0xFFFFF ? 0x808B : 0x8B);
}

static void guest_state(uint64_t cr0, uint64_t cr4, uint64_t rip, uint64_t rsp) {
    vmwrite(F_G_CR0, cr0 | CR0_NE);   vmwrite(F_CR0_SHADOW, cr0);  vmwrite(F_CR0_MASK, CR0_NE | CR0_STICKY);
    vmwrite(F_G_CR4, cr4 | CR4_VMXE); vmwrite(F_CR4_SHADOW, cr4);  vmwrite(F_CR4_MASK, CR4_VMXE | CR4_STICKY);
    vmwrite(F_G_CR3, read_cr3());
    uint64_t dr7; asm volatile("mov %%dr7,%0" : "=r"(dr7));
    vmwrite(F_G_DR7, dr7);
    vmwrite(F_G_DEBUGCTL, rdmsr(MSR_DEBUGCTL));
    vmwrite(F_G_PAT, rdmsr(MSR_PAT));
    vmwrite(F_G_EFER, rdmsr(MSR_EFER));
    vmwrite(F_G_SYSENTER_CS, rdmsr(MSR_SYSENTER_CS));
    vmwrite(F_G_SYSENTER_ESP, rdmsr(MSR_SYSENTER_ESP));
    vmwrite(F_G_SYSENTER_EIP, rdmsr(MSR_SYSENTER_EIP));
    vmwrite(F_G_RIP, rip); vmwrite(F_G_RSP, rsp); vmwrite(F_G_RFLAGS, 2);
    vmwrite(F_G_INTERRUPTIBILITY, 0); vmwrite(F_G_ACTIVITY, 0); vmwrite(F_G_PEND_DBG, 0);
    vmwrite(F_LINK, ~0ull);
}

void hv_host_state(HvCpu* c) {
    uint64_t t = (uint64_t)c->tss;
    c->gdt[1] = 0x00209B0000000000ull;              // 0x08 code
    c->gdt[2] = 0x0000930000000000ull;              // 0x10 data
    c->gdt[3] = 103 | ((t & 0xFFFFFF) << 16) | (0x8Bull << 40) | ((t >> 24 & 0xFF) << 56);
    c->gdt[4] = t >> 32;
    uint32_t a, b, cx, d;
    cpuid(1, 0, &a, &b, &cx, &d);
    vmwrite(F_H_CR0, 0x80010033ull);
    vmwrite(F_H_CR3, g_hv.host_cr3);
    vmwrite(F_H_CR4, CR4_PAE | CR4_VMXE | CR4_MCE | ((cx & (1u << 26)) ? CR4_OSXSAVE : 0));
    vmwrite(F_H_EFER, EFER_LME | EFER_LMA | (1u << 11));
    vmwrite(F_H_PAT, 0x0007040600070106ull);
    vmwrite(F_H_CS_SEL, 0x08); vmwrite(F_H_SS_SEL, 0x10); vmwrite(F_H_DS_SEL, 0x10); vmwrite(F_H_ES_SEL, 0x10);
    vmwrite(F_H_FS_SEL, 0); vmwrite(F_H_GS_SEL, 0); vmwrite(F_H_TR_SEL, 0x18);
    vmwrite(F_H_FS_BASE, 0); vmwrite(F_H_GS_BASE, (uint64_t)c);
    vmwrite(F_H_TR_BASE, t);
    vmwrite(F_H_GDTR_BASE, (uint64_t)c->gdt);
    vmwrite(F_H_IDTR_BASE, (uint64_t)g_idt);
    vmwrite(F_H_SYSENTER_CS, 0); vmwrite(F_H_SYSENTER_ESP, 0); vmwrite(F_H_SYSENTER_EIP, 0);
    vmwrite(F_H_RSP, (uint64_t)c);
    vmwrite(F_H_RIP, (uint64_t)hv_exit_entry);
}

struct Ctls { uint32_t pin, proc, proc2, ex, en; };

// can this cpu do it, and with which switches
static int probe(Ctls& k) {
    uint32_t a, bx, cx, d, max, b7, c7, b1;
    cpuid(0, 0, &max, &bx, &cx, &d);
    cpuid(1, 0, &a, &b1, &cx, &d);
    if (!(cx & (1u << 5)) || max < 0xD) return HVE_NO_VMX;
    uint64_t fc = rdmsr(MSR_FEATURE_CONTROL);
    if ((fc & 1) && !(fc & 4)) return HVE_LOCKED;
    if (!(rdmsr(MSR_VMX_BASIC) & (1ull << 55))) return HVE_CTLS;
    // what the cpu offers to kurono must be allowed below us as well
    uint32_t need2 = PROC2_EPT | PROC2_UNRESTR | PROC2_VPID;
    cpuid(7, 0, &a, &b7, &c7, &d);
    if (b7 & (1u << 10)) need2 |= PROC2_INVPCID;
    if (c7 & (1u << 5)) need2 |= PROC2_USER_WAIT;
    cpuid(0xD, 1, &a, &bx, &cx, &d);
    if (a & (1u << 3)) need2 |= PROC2_XSAVES;
    cpuid(0x80000001, 0, &a, &bx, &cx, &d);
    if (d & (1u << 27)) need2 |= PROC2_RDTSCP;
    if (!(d & (1u << 26))) return HVE_EPT;
    // cr3 exits (bits 15, 16) forced on would cost an exit per task switch
    if (!ctl(MSR_VMX_TRUE_PIN, PIN_NMI | PIN_VNMI | PIN_TIMER, 0, 0, &k.pin) ||
        !ctl(MSR_VMX_TRUE_PROC, PROC_MSR_BITMAP | PROC_IO_BITMAPS | PROC_TSC_OFFSET | PROC_SECONDARY | PROC_MWAIT | PROC_RDPMC | PROC_MONITOR, 0, (1u << 15) | (1u << 16), &k.proc) ||
        !ctl(MSR_VMX_PROC2, need2, PROC2_WBINVD, 0, &k.proc2) ||
        !ctl(MSR_VMX_TRUE_EXIT, EXIT_SAVE_DBG | EXIT_HOST64 | EXIT_SAVE_PAT | EXIT_LOAD_PAT | EXIT_SAVE_EFER | EXIT_LOAD_EFER | EXIT_SAVE_TIMER, 0, 0, &k.ex) ||
        !ctl(MSR_VMX_TRUE_ENTRY, ENTRY_LOAD_DBG | ENTRY_IA32E | ENTRY_LOAD_PAT | ENTRY_LOAD_EFER, 0, 0, &k.en))
        return HVE_CTLS;
    uint64_t cap = rdmsr(MSR_VMX_EPT_CAP);
    const uint64_t need = (1ull << 6) | (1ull << 14) | (1ull << 16) | (1ull << 17);
    const uint64_t inv = (1ull << 20) | (1ull << 26) | (1ull << 32) | (1ull << 41) | (1ull << 42);
    if ((cap & need) != need || (cap & inv) != inv) return HVE_EPT;
    return HVE_OK;
}

// tracing and counters off for good: their msrs cannot be written from kurono any more
static void quiet_cpu() {
    uint32_t a, b, c, d;
    cpuid(7, 0, &a, &b, &c, &d);
    if ((b & (1u << 25)) && (rdmsr(MSR_RTIT_CTL) & 1)) wrmsr(MSR_RTIT_CTL, 0);
    cpuid(0xA, 0, &a, &b, &c, &d);
    if ((a & 0xFF) >= 2) wrmsr(MSR_PERF_GLOBAL, 0);
}

// vmxon page, vmcs page, 4 pages of stack, the HvCpu page
static HvCpu* new_cpu() {
    uint32_t index = __atomic_fetch_add(&g_hv.slots, 1u, __ATOMIC_SEQ_CST);
    uint64_t* area;
    uint64_t pa = index < HV_MAX_CPUS ? take_pages(7, &area) : 0;
    if (!pa) return nullptr;
    HvCpu* c = (HvCpu*)((uint8_t*)area + 6 * 4096);
    c->self = c;
    c->index = index;
    c->vmxon_pa = pa;
    c->vmcs_pa = pa + 4096;
    uint32_t a, b, x; cpuid(0xB, 0, &a, &b, &x, &c->apic);
    *(uint32_t*)area = *(uint32_t*)((uint8_t*)area + 4096) = (uint32_t)rdmsr(MSR_VMX_BASIC) & 0x7FFFFFFF;
    return c;
}

// everything up to the launch; rip 0 = a cpu that shall wait for its SIPI
static int prepare(HvCpu* c, Ctls& k, uint64_t rip, uint64_t rsp) {
    uint64_t fc = rdmsr(MSR_FEATURE_CONTROL);
    if (!(fc & 1)) wrmsr(MSR_FEATURE_CONTROL, fc | 5);
    quiet_cpu();
    uint64_t cr0 = read_cr0(), cr4 = read_cr4();
    write_cr0(cr0 | CR0_NE);
    write_cr4(cr4 | CR4_VMXE);
    uint8_t bad;
    asm volatile("vmxon %1; setna %0" : "=qm"(bad) : "m"(c->vmxon_pa) : "cc", "memory");
    if (bad) { write_cr4(cr4); write_cr0(cr0); return HVE_VMXON; }
    asm volatile("vmclear %1; setna %0" : "=qm"(bad) : "m"(c->vmcs_pa) : "cc", "memory");
    if (!bad) asm volatile("vmptrld %1; setna %0" : "=qm"(bad) : "m"(c->vmcs_pa) : "cc", "memory");
    if (bad) return HVE_VMCS;
    uint64_t desc[2] = { 0, 0 };
    hv_flush_ept();
    asm volatile("invvpid %0,%1" :: "m"(desc), "r"(2ull) : "cc", "memory");
    vmwrite(F_G_TIMER, g_hv.timer);     // every cpu comes out on the timer, also one with interrupts off
    vmwrite(F_PIN, k.pin); vmwrite(F_PROC, k.proc); vmwrite(F_PROC2, k.proc2);
    vmwrite(F_EXIT_CTL, k.ex); vmwrite(F_ENTRY_CTL, k.en);
    vmwrite(F_EXC_BITMAP, EXC_INTERCEPT); vmwrite(F_PF_MASK, 0); vmwrite(F_PF_MATCH, 0); vmwrite(F_CR3_TARGETS, 0);
    vmwrite(F_EXIT_ST_N, 0); vmwrite(F_EXIT_LD_N, 0); vmwrite(F_ENTRY_LD_N, 0); vmwrite(F_ENTRY_INTR, 0);
    vmwrite(F_MSR_BITMAP, g_hv.msr_bitmap);
    vmwrite(F_IO_A, g_hv.io_a); vmwrite(F_IO_B, g_hv.io_b); vmwrite(F_TSC_OFFSET, c->tsc = g_hv.tsc_off);
    vmwrite(F_EPTP, g_hv.eptp);
    vmwrite(F_VPID, 1);
    if (k.proc2 & PROC2_XSAVES) vmwrite(F_XSS_BITMAP, 0);
    hv_host_state(c);
    c->spec_tag = ~0ull;
    if (g_hv.spec_ibrs) { uint64_t sp = rdmsr(0x48); if (!(sp & 1) || (g_hv.spec_bhi && !(sp & (1ull << 10)))) { sp |= 1; if (g_hv.spec_bhi) sp |= 1ull << 10; hv_wrmsr_safe(0x48, sp); } }   // ibrs and bhi inside the hypervisor
    guest_state(cr0, cr4, rip, rsp);
    if (rip) guest_segs();
    else { HvRegs none; hv_guest_init_state(&none); }     // its registers are cleared at the SIPI; ours lie on this very stack
    const uint8_t* area = (const uint8_t*)c - 6 * 4096;
    unmap_host(area); unmap_host(area + 4096);      // nobody writes there again; also the guard below the stack
    g_hv.cpu[c->index] = c;
    __atomic_fetch_add(&g_hv.cpus, 1u, __ATOMIC_SEQ_CST);
    return HVE_OK;
}

// the boot cpu, called by load.cpp
extern "C" int hv_join(const HvBoot* b, uint64_t rip, uint64_t rsp) {
    Ctls k;
    int err = probe(k);
    if (!err) err = init_once(b);
    if (err) return err;
    HvCpu* c = new_cpu();
    if (!c) return HVE_MEM;
    uint64_t cr0 = read_cr0(), cr4 = read_cr4();
    err = prepare(c, k, rip, rsp);
    if (err == HVE_VMXON) return err;
    if (!err) {
        asm volatile("vmlaunch" ::: "cc", "memory");
        err = HVE_LAUNCH + (int)vmread(F_INSTR_ERR);
    }
    asm volatile("vmxoff" ::: "cc");
    write_cr4(cr4); write_cr0(cr0);
    return err;
}

void hv_load_idt() {
    struct __attribute__((packed)) { uint16_t l; uint64_t b; } d = { 511, (uint64_t)g_idt };
    asm volatile("lidt %0" :: "m"(d));
}

extern "C" HvCpu* hv_ap_alloc() {
    HvCpu* c = new_cpu();
    if (!c) __atomic_fetch_add(&g_hv.outside, 1u, __ATOMIC_SEQ_CST);
    return c;
}

// every other cpu, on its own stack: goes under it as a cpu that waits for its SIPI, the
// way it was found. kurono starts it later as always.
extern "C" [[noreturn]] void hv_ap_join(HvCpu* c) {
    Ctls k;
    wrmsr(MSR_GS_BASE, (uint64_t)c);
    int err = probe(k);
    if (!err) {
        // whoever ran before kurono may have left its system call entries here
        wrmsr(MSR_LSTAR, 0); wrmsr(MSR_CSTAR, 0); wrmsr(MSR_SFMASK, 0); wrmsr(MSR_SYSENTER_EIP, 0);
        c->waiting = 1;
        err = prepare(c, k, 0, 0);
        if (!err) {
            wrmsr(MSR_GS_BASE, 0);
            asm volatile("vmlaunch" ::: "cc", "memory");
            __atomic_fetch_sub(&g_hv.cpus, 1u, __ATOMIC_SEQ_CST);
            g_hv.cpu[c->index] = nullptr;
        }
    }
    // in vmx root an INIT does nothing, so it stays here for good; without vmxon it is outside
    __atomic_fetch_add(&g_hv.outside, 1u, __ATOMIC_SEQ_CST);
    for (;;) asm volatile("cli; hlt");
}

uint32_t hv_gather() {
    uint64_t *l4, *l3;
    uint64_t p4 = take_page(&l4), p3 = take_page(&l3);
    if (!p4 || !p3 || (p4 >> 32)) return 0;
    const uint64_t* own = hv_table_va(g_hv.host_cr3);
    for (uint32_t i = 256; i < 512; i++) l4[i] = own[i];
    l3[0] = 0x83;                               // the first gb, where the trampoline runs
    l4[0] = p3 | 3;
    hv_ap_cr3 = g_hv.host_cr3;
    uint8_t* low = (uint8_t*)hv_phys(HV_TRAMP);
    const uint32_t n = (uint32_t)(hv_tramp_end - hv_tramp);
    for (uint32_t i = 0; i < n; i++) low[i] = hv_tramp[i];
    *(uint64_t*)(low + (hv_tramp_cr3 - hv_tramp)) = p4;
    hv_ipi_others(0xC4500);                     // INIT
    hv_wait_ms(10);
    for (uint32_t i = 0; i < 2; i++) { hv_ipi_others(0xC4600 | (HV_TRAMP >> 12)); hv_wait_ms(1); }
    // a cpu may need a while from a deep sleep: until nobody new came for 100 ms
    for (uint32_t still = 0, last = 0, t = 0; still < 100 && t < 3000; t++) {
        uint32_t now = g_hv.slots + g_hv.cpus + g_hv.outside;
        still = now == last && g_hv.slots == g_hv.cpus + g_hv.outside ? still + 1 : 0;
        last = now;
        hv_wait_ms(1);
    }
    return g_hv.cpus;
}

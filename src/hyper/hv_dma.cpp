#include "hv.h"
#include "ept.h"
// devices: every vt-d unit belongs to the hypervisor. a device sees memory through the
// same tables as kurono (the ept), so our memory is not there and sealed memory cannot be
// written. a driver container's device gets a table of its own, filled by calls; kurono
// never touches a table or a register.

#define R_CAP    0x08
#define R_ECAP   0x10
#define R_GCMD   0x18
#define R_GSTS   0x1C
#define R_RTADDR 0x20
#define R_FSTS   0x34
#define R_FECTL  0x38
#define R_PMEN   0x64
#define R_IQT    0x88
#define R_IQA    0x90
#define G_TE     (1u << 31)
#define G_SRTP   (1u << 30)
#define G_QIE    (1u << 26)
#define ADDR     0x000FFFFFFFFFF000ull

struct Unit { volatile uint8_t* r; uint64_t cap, ecap; uint64_t* queue; uint64_t queue_pa; uint32_t tail; };
static struct {
    uint32_t n, levels;             // units on; 4 or 3
    bool     flush;                 // a unit reads tables past the caches
    uint64_t pool, free;            // offsets into our memory: first page for tables, list of free ones
    uint64_t next, end;
    uint64_t root_pa, *root, all_ctx;       // the context page every bus starts with
    uint64_t dom[HV_DOMAINS];               // physical address of the top table
    uint32_t users[HV_DOMAINS];
    Unit     u[8];
    volatile uint32_t lock;
    volatile uint32_t done;         // the units write here when a flush is through
} D;

static uint32_t rd32(const Unit& u, uint32_t o) { return *(volatile uint32_t*)(u.r + o); }
static uint64_t rd64(const Unit& u, uint32_t o) { return *(volatile uint64_t*)(u.r + o); }
static void wr32(const Unit& u, uint32_t o, uint32_t v) { *(volatile uint32_t*)(u.r + o) = v; }
static void wr64(const Unit& u, uint32_t o, uint64_t v) { *(volatile uint64_t*)(u.r + o) = v; }

struct Hold {
    Hold() { while (__atomic_exchange_n(&D.lock, 1u, __ATOMIC_ACQUIRE)) asm volatile("pause"); }
    ~Hold() { __atomic_store_n(&D.lock, 0u, __ATOMIC_RELEASE); }
};

static void put(uint64_t* p, uint64_t v) {
    __atomic_store_n(p, v, __ATOMIC_SEQ_CST);
    if (D.flush) asm volatile("clflush %0; mfence" : "+m"(*p));
}

static uint64_t page() {
    uint64_t off = D.free;
    if (off) D.free = *(uint64_t*)(HV_VA + off);
    else { if (D.next + 4096 > D.end) return 0; off = D.next; D.next += 4096; }
    uint64_t* p = (uint64_t*)(HV_VA + off);
    for (uint32_t i = 0; i < 512; i++) p[i] = 0;
    if (D.flush) for (uint32_t i = 0; i < 512; i += 8) asm volatile("clflush %0" : "+m"(p[i]));
    return g_hv.phys + off;
}
static void give_back(uint64_t pa) { uint64_t off = pa - g_hv.phys; *(uint64_t*)(HV_VA + off) = D.free; D.free = off; }

static bool wait32(const Unit& u, uint32_t o, uint32_t bit, bool on) {
    for (uint32_t t = 0; t < 1000; t++) { if (((rd32(u, o) & bit) != 0) == on) return true; hv_wait_ms(1); }
    return false;
}
static bool command(const Unit& u, uint32_t set, uint32_t clear) {
    wr32(u, R_GCMD, ((rd32(u, R_GSTS) & 0x96FFFFFF) & ~clear) | set);
    return wait32(u, R_GSTS, set ? set : clear, set != 0);
}

static void submit(Unit& u, uint64_t lo, uint64_t hi) {
    u.queue[u.tail * 2] = lo; u.queue[u.tail * 2 + 1] = hi;
    if (D.flush) asm volatile("clflush %0; mfence" : "+m"(u.queue[u.tail * 2]));
    u.tail = (u.tail + 1) & 255;
}
// one flush on every unit, and back only when it is through
static void flush(uint64_t a, uint64_t b) {
    for (uint32_t i = 0; i < D.n; i++) {
        Unit& u = D.u[i];
        D.done = 0;
        if (a) submit(u, a, 0);
        submit(u, b, 0);
        submit(u, 5 | (1u << 5) | (1ull << 32), hv_pa((const void*)&D.done));
        wr64(u, R_IQT, (uint64_t)u.tail << 4);
        uint64_t t = rdtsc();
        while (!D.done) {
            if (rdtsc() - t > 3000000000ull) hv_dead("a vt-d unit does not answer", i, rd32(u, R_FSTS));
            asm volatile("pause");
        }
    }
}
#define ALL_CTX  0x11ull
#define ALL_TLB  (0x12ull | (3u << 6))
static void flush_domain(uint32_t d) { flush(0, 0x22ull | (3u << 6) | ((uint64_t)d << 16)); }

static uint64_t top_of(uint32_t d) {
    if (d == HV_DMA_ALL) return D.levels == 4 ? g_hv.eptp & ADDR : *hv_table_va(g_hv.eptp & ADDR) & ADDR;
    if (!D.dom[d]) D.dom[d] = page();
    return D.dom[d];
}

// the first state, also after kurono died: every device sees what kurono sees
static bool tables_fresh() {
    D.free = 0; D.next = D.pool;
    for (uint32_t i = 0; i < HV_DOMAINS; i++) { D.dom[i] = 0; D.users[i] = 0; }
    D.all_ctx = page();
    if (!D.all_ctx) return false;
    uint64_t* c = hv_table_va(D.all_ctx);
    for (uint32_t i = 0; i < 256; i++) { put(&c[i * 2 + 1], (D.levels - 2) | (HV_DMA_ALL << 8)); put(&c[i * 2], top_of(HV_DMA_ALL) | 1); }
    for (uint32_t i = 0; i < 256; i++) put(&D.root[i * 2], D.all_ctx | 1);
    return true;
}

// once, by the boot cpu. 0 = this pc gives no protection from devices.
uint32_t hv_dma_on() {
    if (!g_hv.nunits) return 0;
    D.levels = 4;
    for (uint32_t i = 0; i < g_hv.nunits; i++) {
        Unit& u = D.u[i];
        u.r = (volatile uint8_t*)hv_phys(g_hv.unit[i]);
        u.cap = rd64(u, R_CAP); u.ecap = rd64(u, R_ECAP);
        if (!u.cap || u.cap == ~0ull) { hv_say("a vt-d unit does not answer, devices are not kept out", g_hv.unit[i], 0); return 0; }
        // the ept is used as it is: 1 gb and 2 mb pages, and a queue for the flushes
        if (((u.cap >> 34) & 3) != 3 || !(u.ecap & 2)) { hv_say("a vt-d unit is too old, devices are not kept out", u.cap, u.ecap); return 0; }
        if (!((u.cap >> 8) & 4)) { if (!((u.cap >> 8) & 2)) return 0; D.levels = 3; }
        if (!(u.ecap & 1)) D.flush = true;
    }
    D.pool = __atomic_fetch_add(&g_hv.next_page, (uint64_t)HV_DMA_BYTES, __ATOMIC_SEQ_CST);
    D.end = D.pool + HV_DMA_BYTES;
    if (D.end > g_hv.top || !(D.root_pa = hv_take_page(&D.root))) return 0;
    for (uint32_t i = 0; i < g_hv.nunits; i++) if (!(D.u[i].queue_pa = hv_take_page(&D.u[i].queue))) return 0;
    if (!tables_fresh()) return 0;
    if (D.flush) asm volatile("wbinvd" ::: "memory");
    for (uint32_t i = 0; i < g_hv.nunits; i++) {
        Unit& u = D.u[i];
        // the firmware may have left it on: its queue goes, translation changes over in one step
        if ((rd32(u, R_GSTS) & G_QIE) && !command(u, 0, G_QIE)) hv_dead("a vt-d queue does not stop", g_hv.unit[i], 0);
        wr32(u, R_FECTL, 1u << 31);
        wr64(u, R_RTADDR, D.root_pa);
        if (!command(u, G_SRTP, 0)) hv_dead("a vt-d unit does not take its tables", g_hv.unit[i], 0);
        wr64(u, R_IQT, 0);
        wr64(u, R_IQA, u.queue_pa);
        u.tail = 0;
        if (!command(u, G_QIE, 0)) hv_dead("a vt-d queue does not start", g_hv.unit[i], 0);
    }
    D.n = g_hv.nunits;
    flush(ALL_CTX, ALL_TLB);
    for (uint32_t i = 0; i < D.n; i++) {
        if (!command(D.u[i], G_TE, 0)) hv_dead("a vt-d unit does not switch on", g_hv.unit[i], 0);
        if (rd32(D.u[i], R_PMEN) & (1u << 31)) wr32(D.u[i], R_PMEN, 0);
        // nobody but us sees its registers from here on
        if (!hv_ept_protect(g_hv.eptp & ~0xFFFull, g_hv.unit[i], 4096, 0, hv_take_page, hv_table_va)) return 0;
    }
    hv_dma_ept_changed();
    return D.n;
}

uint32_t hv_dma_units() { return D.n; }
uint32_t hv_dma_levels() { return D.n ? D.levels : 0; }

void hv_dma_ept_changed() {
    if (!D.n) return;
    Hold h;
    if (D.flush) asm volatile("wbinvd" ::: "memory");
    flush(ALL_CTX, ALL_TLB);
}

// all devices have lost the bus; whatever domains there were are forgotten
void hv_dma_fresh() {
    if (!D.n) return;
    D.lock = 0;
    for (uint32_t i = 0; i < 256; i++) put(&D.root[i * 2], 0);
    flush(ALL_CTX, ALL_TLB);
    if (!tables_fresh()) hv_dead("no page for the device tables", 0, 0);
    flush(ALL_CTX, ALL_TLB);
}

static uint64_t* context(uint32_t rid, bool own) {
    uint64_t* r = &D.root[(rid >> 8) * 2];
    if (own && (*r & ADDR) == D.all_ctx) {
        uint64_t pa = page();
        if (!pa) return nullptr;
        uint64_t* n = hv_table_va(pa);
        const uint64_t* o = hv_table_va(D.all_ctx);
        for (uint32_t i = 0; i < 512; i++) put(&n[i], o[i]);
        put(r, pa | 1);
    }
    return hv_table_va(*r & ADDR) + (rid & 0xFF) * 2;
}

// device rid now belongs to d (0 = reaches nothing). d = HV_DMA_ASK only answers.
uint64_t hv_dma_assign(uint64_t rid, uint64_t d) {
    if (!D.n || rid > 0xFFFF) return HV_BAD_CALL;
    Hold h;
    uint64_t* c = context((uint32_t)rid, d != HV_DMA_ASK);
    if (!c) return HV_BAD_CALL;
    uint32_t old = (c[0] & 1) ? (uint32_t)(c[1] >> 8) & 0xFFFF : 0;
    if (d == HV_DMA_ASK) return old;
    if (d >= HV_DOMAINS) return HV_BAD_CALL;
    uint64_t top = d ? top_of((uint32_t)d) : 0;
    if (d && !top) return HV_BAD_CALL;
    // off, flushed, then on: a unit must never see half an entry
    put(&c[0], 0);
    flush(ALL_CTX, ALL_TLB);
    if (old > HV_DMA_ALL) D.users[old]--;
    if (d) {
        put(&c[1], (D.levels - 2) | (d << 8));
        put(&c[0], top | 1);
        flush(ALL_CTX, ALL_TLB);
        if (d > HV_DMA_ALL) D.users[d]++;
    }
    return 0;
}

bool hv_ours(uint64_t pa, uint64_t len) {
    auto hit = [&](uint64_t b, uint64_t n) { return n && pa < b + n && pa + len > b; };
    if (hit(g_hv.phys, g_hv.bytes) || hit(HV_TRAMP, 4096)) return true;
    for (uint32_t i = HV_SEAL_CODE; i < HV_SEAL_CLOSE; i++) if (hit(g_hv.seal[i].pa, g_hv.seal[i].len)) return true;
    for (uint32_t i = 0; i < g_hv.nunits; i++) if (hit(g_hv.unit[i], 4096)) return true;
    return false;
}

static uint64_t* leaf(uint32_t d, uint64_t iova, bool make) {
    uint64_t t = make ? top_of(d) : D.dom[d];
    if (!t) return nullptr;
    for (uint32_t s = 12 + 9 * (D.levels - 1); ; s -= 9) {
        uint64_t* e = hv_table_va(t) + ((iova >> s) & 511);
        if (s == 12) return e;
        if (!(*e & 3)) {
            uint64_t n = make ? page() : 0;
            if (!n) return nullptr;
            put(e, n | 3);
        }
        t = *e & ADDR;
    }
}

// what: domain | rights << 8 (1 read, 2 write) | pages << 16. all of it or nothing.
uint64_t hv_dma_map(uint64_t what, uint64_t iova, uint64_t pa) {
    uint32_t d = what & 0xFF, prot = (what >> 8) & 3;
    uint64_t n = what >> 16, len = n << 12;
    if (!D.n || d <= HV_DMA_ALL || d >= HV_DOMAINS || !prot || !n || n > HV_DMA_RUN || ((iova | pa) & 0xFFF)) return HV_BAD_CALL;
    if (iova >= (1ull << (12 + 9 * D.levels)) - len || pa >= (1ull << 46) || hv_ours(pa, len)) return HV_BAD_CALL;
    Hold h;
    // the tables first, so that a full pool leaves nothing half done
    for (uint64_t i = 0; i < n; i++) if (!leaf(d, iova + (i << 12), true)) return HV_BAD_CALL;
    for (uint64_t i = 0; i < n; i++) put(leaf(d, iova + (i << 12), false), (pa + (i << 12)) | prot);
    flush_domain(d);
    return 0;
}

uint64_t hv_dma_unmap(uint64_t what, uint64_t iova) {
    uint32_t d = what & 0xFF;
    uint64_t n = what >> 16, gone = 0;
    if (!D.n || d <= HV_DMA_ALL || d >= HV_DOMAINS || !n || n > HV_DMA_RUN || (iova & 0xFFF)) return HV_BAD_CALL;
    if (iova >= (1ull << (12 + 9 * D.levels)) - (n << 12)) return HV_BAD_CALL;
    Hold h;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t* e = leaf(d, iova + (i << 12), false);
        if (e && (*e & 3)) { put(e, 0); gone++; }
    }
    flush_domain(d);
    return gone;
}

static void drop(uint64_t t, uint32_t level) {
    if (level > 1) { uint64_t* p = hv_table_va(t); for (uint32_t i = 0; i < 512; i++) if (p[i] & 3) drop(p[i] & ADDR, level - 1); }
    give_back(t);
}

uint64_t hv_dma_close(uint64_t d) {
    if (!D.n || d <= HV_DMA_ALL || d >= HV_DOMAINS) return HV_BAD_CALL;
    Hold h;
    if (D.users[d]) return HV_BAD_CALL;         // a device still walks these tables
    if (D.dom[d]) { flush_domain((uint32_t)d); drop(D.dom[d], D.levels); D.dom[d] = 0; }
    return 0;
}

// the next thing a device was refused: 1 << 63 | reason << 32 | device, address in *addr; 0 = none
uint64_t hv_dma_fault(uint64_t* addr) {
    if (!D.n) return 0;
    Hold h;
    for (uint32_t i = 0; i < D.n; i++) {
        Unit& u = D.u[i];
        uint32_t sts = rd32(u, R_FSTS);
        if (!(sts & 2)) { if (sts & 1) wr32(u, R_FSTS, 1); continue; }
        uint32_t n = (uint32_t)((u.cap >> 40) & 0xFF) + 1, k = (sts >> 8) & 0xFF;
        uint32_t o = (uint32_t)((u.cap >> 24) & 0x3FF) * 16 + (k < n ? k : 0) * 16;
        uint32_t hi = rd32(u, o + 12);
        if (!(hi & (1u << 31))) continue;
        *addr = rd64(u, o) & ~0xFFFull;
        uint32_t rid = rd32(u, o + 8) & 0xFFFF;
        wr32(u, o + 12, 1u << 31);
        if (sts & 1) wr32(u, R_FSTS, 1);
        return (1ull << 63) | ((uint64_t)(hi & 0xFF) << 32) | rid;
    }
    return 0;
}

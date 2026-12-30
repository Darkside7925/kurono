#include "hot.h"
// the keeper: puts one of two kernels in place and starts it. a program of its own (keeper.ld),
// carried inside the kernel as data and copied out of it, so a broken new kernel cannot
// break it. general registers only, nothing of kurono is called.

extern "C" {
[[noreturn]] void keeper_jump(uint64_t entry, uint64_t mbi, uint32_t magic, uint32_t mark);
int keeper_vmxoff();
extern uint8_t keeper_ud[], keeper_ud_to[];
[[noreturn]] void keeper_main(HotState* s);
[[noreturn]] void keeper_again(HotState* s, uint64_t cr3);
void keeper_trap(HotState* s, uint64_t* f);
}

static inline uint64_t rdmsr(uint32_t m) { uint32_t a, d; asm volatile("rdmsr" : "=a"(a), "=d"(d) : "c"(m)); return ((uint64_t)d << 32) | a; }
static inline void wrmsr(uint32_t m, uint64_t v) { asm volatile("wrmsr" :: "c"(m), "a"((uint32_t)v), "d"((uint32_t)(v >> 32))); }
static inline uint64_t rdtsc() { uint32_t a, d; asm volatile("rdtsc" : "=a"(a), "=d"(d)); return ((uint64_t)d << 32) | a; }
static inline void outb(uint16_t p, uint8_t v) { asm volatile("outb %0,%1" :: "a"(v), "Nd"(p)); }
static inline uint8_t inb(uint16_t p) { uint8_t v; asm volatile("inb %1,%0" : "=a"(v) : "Nd"(p)); return v; }
static inline void outl(uint16_t p, uint32_t v) { asm volatile("outl %0,%1" :: "a"(v), "Nd"(p)); }
static inline uint32_t inl(uint16_t p) { uint32_t v; asm volatile("inl %1,%0" : "=a"(v) : "Nd"(p)); return v; }

static uint64_t g_ms = 3000000;
static void wait_ms(uint32_t ms) { uint64_t t = rdtsc(); while (rdtsc() - t < g_ms * ms) asm volatile("pause"); }

static void put(char c) {
    for (uint32_t i = 0; i < 20000 && !(inb(0x3FD) & 0x20); i++) asm volatile("pause");
    outb(0x3F8, (uint8_t)c);
}
static void say(const char* a, uint64_t v, bool num) {
    const char* p = "[keeper] ";
    while (*p) put(*p++);
    while (*a) put(*a++);
    if (num) for (int i = 60; i >= 0; i -= 4) { uint32_t d = (uint32_t)(v >> i) & 15; put((char)(d < 10 ? '0' + d : 'A' + d - 10)); }
    put('\r'); put('\n');
}

[[noreturn]] static void reset_pc() {
    say("resetting the pc: the start files on the disk were not touched", 0, false);
    for (;;) {
        outb(0xCF9, 0x02); wait_ms(1); outb(0xCF9, 0x06); wait_ms(200);
        outb(0x64, 0xFE); wait_ms(200);
        struct __attribute__((packed)) { uint16_t l; uint64_t b; } none = { 0, 0 };
        asm volatile("lidt %0; int3" :: "m"(none));
    }
}

// the interrupt controller of this cpu
static uint32_t apic_read(uint32_t reg) {
    uint64_t b = rdmsr(0x1B);
    if ((b & 0xC00) == 0xC00) return (uint32_t)rdmsr(0x800 + (reg >> 4));
    return ((volatile uint32_t*)(b & 0x000FFFFFFFFFF000ull))[reg / 4];
}
static void apic_write(uint32_t reg, uint32_t v) {
    uint64_t b = rdmsr(0x1B);
    if ((b & 0xC00) == 0xC00) wrmsr(0x800 + (reg >> 4), v);
    else ((volatile uint32_t*)(b & 0x000FFFFFFFFFF000ull))[reg / 4] = v;
}
static void stop_cpus() {
    if (!(rdmsr(0x1B) & 0x800)) return;
    if ((rdmsr(0x1B) & 0xC00) == 0xC00) wrmsr(0x830, 0xC4500);           // INIT to all but this one
    else {
        apic_write(0x310, 0); apic_write(0x300, 0xC4500);
        for (uint32_t i = 0; i < 100 && (apic_read(0x300) & 0x1000); i++) wait_ms(1);
    }
    wait_ms(10);
}
static void quiet_apic() {
    if (!(rdmsr(0x1B) & 0x800)) return;
    apic_write(0x320, 0x10000);                                          // timer, heat, counters, errors
    apic_write(0x380, 0);
    apic_write(0x330, 0x10000); apic_write(0x340, 0x10000); apic_write(0x370, 0x10000);
    apic_write(0x80, 0);
    // what was being served would block everything below it for good
    for (uint32_t n = 0; n < 256; n++) {
        uint32_t any = 0;
        for (uint32_t r = 0x100; r <= 0x170; r += 0x10) any |= apic_read(r);
        if (!any) break;
        apic_write(0xB0, 0);
    }
}
static void quiet_board(HotState* s) {
    outb(0x21, 0xFF); outb(0xA1, 0xFF);
    for (uint32_t k = 0; k < s->nioapic && k < 8; k++) {
        volatile uint32_t* io = (volatile uint32_t*)s->ioapic[k];
        io[0] = 1;
        uint32_t v = io[4];
        if (v == 0 || v == 0xFFFFFFFF) continue;
        for (uint32_t i = 0; i <= ((v >> 16) & 0xFF); i++) { io[0] = 0x10 + i * 2; io[4] = 0x10000; }
    }
    if (!s->hpet) return;
    volatile uint64_t* h = (volatile uint64_t*)s->hpet;
    h[0x10 / 8] = h[0x10 / 8] & ~2ull;                                   // no legacy route
    for (uint32_t i = 0; i <= ((h[0] >> 8) & 31); i++) h[(0x100 + 0x20 * i) / 8] = h[(0x100 + 0x20 * i) / 8] & ~4ull;
}

static uint32_t pci_read(uint32_t bdf, uint32_t reg) { outl(0xCF8, 0x80000000u | (bdf << 8) | (reg & 0xFC)); return inl(0xCFC); }
static void pci_write(uint32_t bdf, uint32_t reg, uint32_t v) { outl(0xCF8, 0x80000000u | (bdf << 8) | (reg & 0xFC)); outl(0xCFC, v); }

struct Card { uint32_t bdf, cap, ctl, regs[16]; };
static Card g_card[64];

static bool holds_picture(HotState* s, uint32_t bdf) {
    for (uint32_t i = 0; i < 6; i++) {
        uint32_t v = pci_read(bdf, 0x10 + i * 4);
        if (v & 1) continue;
        uint64_t base = v & ~15u;
        if ((v & 6) == 4 && i < 5) base |= (uint64_t)pci_read(bdf, 0x14 + i++ * 4) << 32;
        if (base && s->fb >= base && s->fb - base < (256u << 20)) return true;
    }
    return false;
}

// a chip that shows its picture out of the pc's own memory (the laptop's intel graphics do) has it in no
// window of its own: when no display card owns up to the picture, all of them keep the bus
static bool g_owned = false;
static void find_picture(HotState* s) {
    for (uint32_t bus = 0; bus <= (s->last_bus & 255) && s->fb; bus++) for (uint32_t dev = 0; dev < 32; dev++) for (uint32_t fn = 0; fn < 8; fn++) {
        uint32_t bdf = (bus << 8) | (dev << 3) | fn;
        if ((pci_read(bdf, 0) & 0xFFFF) == 0xFFFF) { if (!fn) break; continue; }
        if ((pci_read(bdf, 0x08) >> 24) == 0x03 && holds_picture(s, bdf)) { g_owned = true; return; }
        if (!fn && !(pci_read(bdf, 0x0C) & 0x800000)) break;
    }
}
static bool shows_picture(HotState* s, uint32_t bdf) { return !g_owned || holds_picture(s, bdf); }

// no card may write into memory that is about to be used again: every one loses the bus and its
// message interrupts; those that can are reset, so that old rings are gone before a driver gives
// the bus back. bridges only pass things on, the picture's card keeps it, other display cards
// are only stopped.
static uint32_t stop_cards(HotState* s) {
    uint32_t n = 0, resets = 0;
    g_owned = false;
    find_picture(s);
    for (uint32_t bus = 0; bus <= (s->last_bus & 255); bus++) for (uint32_t dev = 0; dev < 32; dev++) for (uint32_t fn = 0; fn < 8; fn++) {
        uint32_t bdf = (bus << 8) | (dev << 3) | fn;
        if ((pci_read(bdf, 0) & 0xFFFF) == 0xFFFF) { if (!fn) break; continue; }
        uint32_t head = (pci_read(bdf, 0x0C) >> 16) & 0xFF, cls = pci_read(bdf, 0x08) >> 24, cmd = pci_read(bdf, 0x04);
        if ((head & 0x7F) == 0 && cls != 0x06 && (cls != 0x03 || !shows_picture(s, bdf))) {
            pci_write(bdf, 0x04, cmd & 0xFBFB);         // no bus, line interrupts allowed as after a reset
            (void)pci_read(bdf, 0x04);
            if (cmd & 4) n++;
            uint32_t at = (cmd & (1u << 20)) ? pci_read(bdf, 0x34) & 0xFC : 0;
            for (uint32_t i = 0; at && i < 48; i++) {
                uint32_t v = pci_read(bdf, at);
                if ((v & 0xFF) == 0x05) pci_write(bdf, at, v & ~(1u << 16));
                if ((v & 0xFF) == 0x11) pci_write(bdf, at, v & ~(1u << 31));
                if ((v & 0xFF) == 0x10 && cls != 0x03 && (cmd & 4) && (pci_read(bdf, at + 4) & (1u << 28)) && resets < 64) {
                    Card& c = g_card[resets++];
                    c.bdf = bdf; c.cap = at;
                    for (uint32_t k = 0; k < 16; k++) c.regs[k] = pci_read(bdf, k * 4);
                }
                at = (v >> 8) & 0xFC;
            }
        }
        if (!fn && !(head & 0x80)) break;
    }
    wait_ms(100);                                       // what was under way arrives
    for (uint32_t i = 0; i < resets; i++) {
        g_card[i].ctl = pci_read(g_card[i].bdf, g_card[i].cap + 8) & 0x7FFF;
        pci_write(g_card[i].bdf, g_card[i].cap + 8, g_card[i].ctl | 0x8000);
    }
    if (resets) wait_ms(150);
    for (uint32_t i = 0; i < resets; i++) {
        for (uint32_t t = 0; t < 1000 && (pci_read(g_card[i].bdf, 0) & 0xFFFF) == 0xFFFF; t++) wait_ms(1);
        for (uint32_t k = 15; k >= 3; k--) if (k != 13 && k != 14 && k != 11) pci_write(g_card[i].bdf, k * 4, g_card[i].regs[k]);
        pci_write(g_card[i].bdf, g_card[i].cap + 8, g_card[i].ctl);
        pci_write(g_card[i].bdf, 0x04, g_card[i].regs[1] & 0xFFFB);
    }
    return n | (resets << 16);
}

// translation, interrupt remapping and the queue off, one at a time as the manual wants it
static void stop_vtd(HotState* s) {
    for (uint32_t k = 0; k < s->nvtd && k < 8; k++) {
        volatile uint32_t* u = (volatile uint32_t*)s->vtd[k];
        uint32_t ver = u[0];
        if (ver == 0 || ver == 0xFFFFFFFF || (ver & 0xF0) > 0x70) continue;
        for (uint32_t step = 0; step < 3; step++) {
            uint32_t bit = step == 0 ? 1u << 31 : step == 1 ? 1u << 25 : 1u << 26;
            uint32_t on = u[0x1C / 4] & 0x96FFFFFF;
            if (!(on & bit)) continue;
            u[0x18 / 4] = on & ~bit;
            for (uint32_t t = 0; t < 1000 && (u[0x1C / 4] & bit); t++) wait_ms(1);
            if (u[0x1C / 4] & bit) say("a vt-d unit does not switch off ", s->vtd[k], true);
        }
    }
}

static uint64_t image_sum(const HotImage& m) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (uint32_t i = 0; i < m.nseg && i < 6; i++) h = hot_sum((const uint64_t*)m.seg[i].src, m.seg[i].filesz, h);
    return h;
}
static void copy(uint64_t d, uint64_t s, uint64_t n) { asm volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) :: "memory"); }
static void zero(uint64_t d, uint64_t n) { asm volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(0) : "memory"); }

static void text(char* d, uint32_t max, const char* a) { uint32_t i = 0; for (; a[i] && i + 1 < max; i++) d[i] = a[i]; d[i] = 0; }

// an nmi for cpu 0 when the time is up: a timer of the board, nothing the new kernel does is
// needed for it
static void set_alarm(HotState* s, uint32_t ms) {
    if (!s->hpet || s->alarm < 0) return;
    volatile uint64_t* h = (volatile uint64_t*)s->hpet;
    const uint64_t fs = h[0] >> 32, ticks = (uint64_t)ms * 1000000000ull / (fs / 1000 ? fs / 1000 : 1);
    volatile uint64_t* t = (volatile uint64_t*)(s->hpet + 0x100 + 0x20 * (uint32_t)s->alarm);
    t[0] = t[0] & ~0x10Eull;                            // off, edge, one shot, all its bits
    t[2] = ((0xFEE00000ull | ((uint64_t)s->bsp_apic << 12)) << 32) | 0x400;   // delivered as an nmi
    h[0x10 / 8] = h[0x10 / 8] | 1;
    uint64_t at = h[0xF0 / 8] + ticks;
    t[1] = s->alarm64 ? at : (at & 0xFFFFFFFFull);
    t[0] = t[0] | (1ull << 14) | 4;
}

void keeper_main(HotState* s) {
    s->in_keeper = 1;
    if (s->tsc_ms) g_ms = s->tsc_ms;
    if (s->tco) asm volatile("outw %0,%1" :: "a"((uint16_t)1), "Nd"((uint16_t)s->tco));   // the chipset's watchdog starts over
    s->t_jump = rdtsc();
    say(s->phase == HOT_GO ? "starting the new kernel" : "starting the old kernel again", 0, false);
    uint64_t cr4; asm volatile("mov %%cr4,%0" : "=r"(cr4));
    if (cr4 & (1u << 13)) (void)keeper_vmxoff();        // a cpu in there ignores INIT
    stop_cpus();
    quiet_board(s);
    uint32_t n = stop_cards(s);
    stop_vtd(s);
    quiet_apic();
    say("cards that had the bus, resets in the upper half: ", n, true);

    uint32_t to = s->next & 1;
    const HotImage* m = &s->img[to];
    if (!m->valid || image_sum(*m) != m->sum) {
        say("the image in memory is damaged, number ", to, true);
        if (s->phase != HOT_GO) reset_pc();
        s->cause = HOT_C_IMAGE; s->phase = HOT_BACK;
        text(s->reason, sizeof(s->reason), "the copy of the new kernel in memory was damaged before it started");
        to ^= 1; s->next = to; m = &s->img[to];
        if (!m->valid || image_sum(*m) != m->sum) reset_pc();
    }
    for (uint32_t i = 0; i < m->nseg && i < 6; i++) {
        copy(m->seg[i].dst, m->seg[i].src, m->seg[i].filesz);
        zero(m->seg[i].dst + m->seg[i].filesz, m->seg[i].memsz - m->seg[i].filesz);
    }
    s->running = to;
    if (s->phase == HOT_GO) {
        s->phase = HOT_TRIAL;
        s->deadline = rdtsc() + g_ms * s->trial_ms;
        set_alarm(s, s->trial_ms + 300);                // the timer tick of the kernel comes first when it can
    } else s->deadline = 0;

    // the state a loader leaves
    asm volatile("mov %0,%%dr7" :: "r"(0x400ull));
    asm volatile("mov %0,%%cr3" :: "r"(s->phys + HOT_OFF_PML4));
    asm volatile("mov %0,%%cr4" :: "r"(0x20ull));
    asm volatile("mov %0,%%cr0" :: "r"(0x80000033ull));
    asm volatile("mov %0,%%cr8" :: "r"(0ull));
    wrmsr(0xC0000080, (rdmsr(0xC0000080) & 0x800) | 0x500);
    wrmsr(0x277, 0x0007040600070406ull);
    asm volatile("wbinvd");
    s->in_keeper = 0;
    keeper_jump(m->entry, m->mbi, 0x36D76289, HOT_EDX);
}

// f: vector, then (error,) rip, cs, flags, rsp, ss
void keeper_trap(HotState* s, uint64_t* f) {
    const uint64_t v = f[0];
    const bool err = v == 8 || (v >= 10 && v <= 14) || v == 17 || v == 21 || v == 29 || v == 30;
    uint64_t* r = f + (err ? 2 : 1);
    if (v == 6 && r[0] == (uint64_t)keeper_ud) { r[0] = (uint64_t)keeper_ud_to; return; }
    if (v == 2) {
        if (s->in_keeper || s->phase != HOT_TRIAL || rdtsc() < s->deadline) return;
        s->cause = HOT_C_ALARM;
        text(s->reason, sizeof(s->reason), "it hung before it had set up its own interrupts");
    } else {
        uint64_t cr2; asm volatile("mov %%cr2,%0" : "=r"(cr2));
        s->fault[0] = v; s->fault[1] = err ? f[1] : 0; s->fault[2] = r[0]; s->fault[3] = r[1]; s->fault[4] = r[3]; s->fault[5] = cr2;
        say("a fault, number ", v, true); say("  at ", r[0], true); say("  address ", cr2, true);
        if (s->in_keeper || s->phase != HOT_TRIAL) reset_pc();
        s->cause = HOT_C_EARLY_FAULT;
        text(s->reason, sizeof(s->reason), "a processor fault before it had set up its own fault handling");
    }
    s->phase = HOT_BACK; s->next = s->running ^ 1; s->backs++; s->t_back = rdtsc();
    keeper_again(s, s->phys + HOT_OFF_PML4);
}

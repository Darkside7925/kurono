#include "hv.h"
#include "ept.h"
// kurono comes back: same memory, same image, a clean copy of what it had changed.

static uint32_t apic_read(uint32_t reg) {
    uint64_t b = rdmsr(0x1B);
    if ((b & 0xC00) == 0xC00) return (uint32_t)rdmsr(0x800 + (reg >> 4));
    return ((volatile uint32_t*)hv_phys(b & 0x000FFFFFFFFFF000ull))[reg / 4];
}
static void apic_write(uint32_t reg, uint32_t v) {
    uint64_t b = rdmsr(0x1B);
    if ((b & 0xC00) == 0xC00) wrmsr(0x800 + (reg >> 4), v);
    else ((volatile uint32_t*)hv_phys(b & 0x000FFFFFFFFFF000ull))[reg / 4] = v;
}
// interrupts that were being served when it died would block all lower ones for good
static void quiet_apic() {
    if (!(rdmsr(0x1B) & 0x800)) return;
    apic_write(0x320, 0x10000);                     // its timer
    for (uint32_t n = 0; n < 256; n++) {
        uint32_t any = 0;
        for (uint32_t r = 0x100; r <= 0x170; r += 0x10) any |= apic_read(r);
        if (!any) break;
        apic_write(0xB0, 0);
    }
}

static uint32_t pci_read(uint32_t bdf, uint32_t reg) { outl(0xCF8, 0x80000000u | (bdf << 8) | reg); return inl(0xCFC); }
static void pci_write(uint32_t bdf, uint32_t reg, uint32_t v) { outl(0xCF8, 0x80000000u | (bdf << 8) | reg); outl(0xCFC, v); }

// no device may write into the memory kurono is about to use again. every one loses the
// bus; those that can are reset as well (function level reset), so that old rings are gone
// before a driver gives the bus back. bridges only pass things on, and a display must keep
// its picture.
struct Dev { uint32_t bdf, cap, regs[16]; };
static Dev g_dev[64];

// the one display our last words and kurono's first ones go to
static bool shows_picture(uint32_t bdf) {
    if (!g_hv.screen.phys) return true;
    for (uint32_t i = 0; i < 6; i++) {
        uint32_t v = pci_read(bdf, 0x10 + i * 4);
        if (v & 1) continue;
        uint64_t base = v & ~15u;
        if ((v & 6) == 4 && i < 5) base |= (uint64_t)pci_read(bdf, 0x14 + i++ * 4) << 32;
        // the size of a bar cannot be asked without moving it; a picture lies near its start
        if (base && g_hv.screen.phys >= base && g_hv.screen.phys - base < (256u << 20)) return true;
    }
    return false;
}

uint32_t hv_stop_devices() {
    uint32_t n = 0, resets = 0;
    for (uint32_t bus = 0; bus < 256; bus++) for (uint32_t dev = 0; dev < 32; dev++) for (uint32_t fn = 0; fn < 8; fn++) {
        uint32_t bdf = (bus << 8) | (dev << 3) | fn;
        if ((pci_read(bdf, 0) & 0xFFFF) == 0xFFFF) { if (!fn) break; continue; }
        uint32_t head = (pci_read(bdf, 0x0C) >> 16) & 0xFF, cls = pci_read(bdf, 0x08) >> 24, cmd = pci_read(bdf, 0x04);
        if ((head & 0x7F) == 0 && (cls != 0x03 || !shows_picture(bdf))) {
            pci_write(bdf, 0x04, cmd & 0xFFFB);         // status bits: written 0 = kept
            (void)pci_read(bdf, 0x04);
            if (cmd & 4) n++;
            uint32_t at = (cmd & (1u << 20)) ? pci_read(bdf, 0x34) & 0xFC : 0;
            for (uint32_t i = 0; at && i < 48; i++) {
                uint32_t v = pci_read(bdf, at);
                if ((v & 0xFF) == 0x10) {
                    if ((cmd & 4) && (pci_read(bdf, at + 4) & (1u << 28)) && resets < 64) {
                        Dev& d = g_dev[resets++];
                        d.bdf = bdf; d.cap = at;
                        for (uint32_t k = 0; k < 16; k++) d.regs[k] = pci_read(bdf, k * 4);
                    }
                    break;
                }
                at = (v >> 8) & 0xFC;
            }
        }
        if (!fn && !(head & 0x80)) break;
    }
    hv_wait_ms(100);                                    // what was under way arrives
    static uint32_t s_ctl[64];
    for (uint32_t i = 0; i < resets; i++) {
        s_ctl[i] = pci_read(g_dev[i].bdf, g_dev[i].cap + 8) & 0x7FFF;
        pci_write(g_dev[i].bdf, g_dev[i].cap + 8, s_ctl[i] | 0x8000);
    }
    if (resets) hv_wait_ms(150);
    for (uint32_t i = 0; i < resets; i++) {
        for (uint32_t t = 0; t < 1000 && (pci_read(g_dev[i].bdf, 0) & 0xFFFF) == 0xFFFF; t++) hv_wait_ms(1);
        for (uint32_t k = 15; k >= 3; k--) if (k != 13 && k != 14 && k != 11) pci_write(g_dev[i].bdf, k * 4, g_dev[i].regs[k]);
        pci_write(g_dev[i].bdf, g_dev[i].cap + 8, s_ctl[i]);
        pci_write(g_dev[i].bdf, 0x04, g_dev[i].regs[1] & 0xFFFB);
    }
    return n | (resets << 16);
}

// a vt-d unit we could not take over: kurono's tables lie in memory that is used again. translation, interrupt remapping and
// the queue off, one at a time as the manual wants it.
static void stop_iommus() {
    static const uint32_t off[] = { 1u << 31, 1u << 25, 1u << 26 };
    for (uint32_t k = 0; k < g_hv.nunits; k++) {
        const uint64_t pa = g_hv.unit[k];
        volatile uint32_t* u = (volatile uint32_t*)hv_phys(pa);
        uint32_t ver = u[0];
        if (ver == 0 || ver == 0xFFFFFFFF || (ver & 0xF0) > 0x70) continue;
        for (uint32_t bit : off) {
            uint32_t on = u[0x1C / 4] & 0x96FFFFFF;
            if (!(on & bit)) continue;
            u[0x18 / 4] = on & ~bit;
            for (uint32_t t = 0; t < 1000 && (u[0x1C / 4] & bit); t++) hv_wait_ms(1);
            if (u[0x1C / 4] & bit) hv_say("a vt-d unit does not switch off", pa, u[0x1C / 4]);
        }
    }
}

// the interrupt controller of the board: whatever kurono had it send, nmis too, ends here.
// at the one address every pc has; kurono sets it up again itself.
static void quiet_ioapic() {
    volatile uint32_t* io = (volatile uint32_t*)hv_phys(0xFEC00000);
    io[0] = 1;
    uint32_t v = io[4];
    if (v == 0 || v == 0xFFFFFFFF) return;
    for (uint32_t i = 0; i <= ((v >> 16) & 0xFF); i++) { io[0] = 0x10 + i * 2; io[4] = 0x10000; }
}

static bool image_ok() { return g_hv.image.data_len && g_hv.image.mbi_len; }

// three times in ten minutes, then the screen stays
bool hv_may_come_back() {
    if (!image_ok()) return false;
    uint32_t n = g_hv.back;
    return n < 3 || g_hv.seconds - g_hv.back_at[(n - 3) % 3] > 600;
}

// the stop came as an nmi, maybe twice: open the gate here, while a further one is only
// counted and not yet kurono's
static void let_nmis_out(HvCpu* c) { c->leaving = 1; asm volatile("int $2" ::: "memory"); }

[[noreturn]] static void wait_for_sipi(HvCpu* c) {
    HvRegs* r = (HvRegs*)((uint8_t*)c - sizeof(HvRegs));
    let_nmis_out(c);
    quiet_apic();
    hv_guest_init_state(r);
    c->nmi_pending = 0;
    c->parked = 0;
    c->leaving = 0;
    __atomic_store_n(&c->waiting, 1u, __ATOMIC_SEQ_CST);
    hv_go(c);
}

[[noreturn]] void hv_come_back(HvCpu* c) {
    hv_guest_leave(c);
    if (c->index != 0) wait_for_sipi(c);
    for (uint32_t t = 0; t < 5000 && hv_others_running(c, true); t++) hv_wait_ms(1);
    if (hv_others_running(c, true)) hv_dead("a cpu did not let go", hv_others_running(c, true), 0);
    const HvImage& m = g_hv.image;
    let_nmis_out(c);
    quiet_ioapic();
    uint32_t stopped = hv_stop_devices();
    if (hv_dma_units()) hv_dma_fresh(); else stop_iommus();
    // a cpu may have been stopped in the middle of something of ours: no lock stays shut
    hv_keys_fresh(); g_hv.hold = g_hv.attention = g_hv.screen_busy = g_hv.password_busy = 0;
    quiet_apic();
    hv_guest_fresh();

    // the interrupt table lies in memory it clears at its start
    if (g_hv.seal[HV_SEAL_IDT].len) {
        if (!hv_ept_protect(g_hv.eptp & ~0xFFFull, g_hv.seal[HV_SEAL_IDT].pa, g_hv.seal[HV_SEAL_IDT].len, 7, hv_take_page, hv_table_va)) hv_dead("out of table pages", 0, 0);
        g_hv.seal[HV_SEAL_IDT].len = 0;
        g_hv.seal[HV_SEAL_IDT].done = false;
        hv_flush_ept();
        hv_dma_ept_changed();
    }
    for (uint32_t i = 0; i < m.data_len; i++) ((uint8_t*)hv_phys(m.data_phys))[i] = m.data[i];
    for (uint64_t i = 0; i < m.zero_len; i++) ((uint8_t*)hv_phys(m.zero_phys))[i] = 0;
    g_hv.back_at[g_hv.back % 3] = g_hv.seconds;
    g_hv.back++;
    for (uint32_t i = 0; i < m.mbi_len; i++) ((uint8_t*)hv_phys(m.mbi_phys))[i] = m.mbi[i];
    ((uint8_t*)hv_phys(m.mbi_phys))[m.mbi_digit] = (uint8_t)('0' + (g_hv.back > 9 ? 9 : g_hv.back));

    for (uint32_t i = 0; i < sizeof(g_hv.note); i++) { g_hv.last_note[i] = g_hv.note[i]; g_hv.note[i] = 0; }
    g_hv.closed = false; g_hv.off = 0;
    g_hv.armed = 1; g_hv.quiet = 0; g_hv.limit = HV_BOOT_SECS;      // a start may take longer than a pause
    hv_say("kurono starts again, times and devices (resets in the upper half)", g_hv.back, stopped);

    // as a multiboot2 loader leaves it: 32 bit, flat, no paging
    HvRegs* r = (HvRegs*)((uint8_t*)c - sizeof(HvRegs));
    hv_guest_init_state(r);
    vmwrite(F_G_CR0, 0x11 | CR0_NE); vmwrite(F_CR0_SHADOW, 0x11);
    for (uint32_t i = 0; i < 6; i++) {
        vmwrite(F_G_ES_SEL + i * 2, i == 1 ? 0x08 : 0x10); vmwrite(F_G_ES_LIM + i * 2, 0xFFFFFFFF);
        vmwrite(F_G_ES_AR + i * 2, i == 1 ? 0xC09B : 0xC093);
    }
    vmwrite(F_G_RIP, m.entry_phys);
    vmwrite(F_G_ACTIVITY, 0);
    vmwrite(F_G_TIMER, g_hv.timer);
    r->r[RAX] = 0x36D76289; r->r[RBX] = m.mbi_phys; r->r[RDX] = 0;
    c->nmi_pending = 0; c->parked = 0; c->leaving = 0;
    __atomic_store_n(&g_hv.phase, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_hv.dead, 0u, __ATOMIC_SEQ_CST);
    hv_go(c);
}

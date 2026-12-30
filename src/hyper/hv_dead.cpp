#include "hv.h"
#include "../ui/vga_font.h"     // glyph data only
// kurono is dead: stop every cpu, keep what is known, show it.

static uint32_t apic_mode() { return (uint32_t)rdmsr(0x1B) & 0xC00; }

// cmd: the low half of the command register, addressed to all but me (0xC0000)
void hv_ipi_others(uint32_t cmd) {
    if (apic_mode() == 0xC00) { wrmsr(0x830, cmd); return; }
    volatile uint32_t* apic = (volatile uint32_t*)hv_phys(rdmsr(0x1B) & 0x000FFFFFFFFFF000ull);
    for (uint32_t i = 0; i < 1000000 && (apic[0x300 / 4] & (1u << 12)); i++) asm volatile("pause");
    apic[0x300 / 4] = cmd;
}

// rough on purpose (a 3 ghz clock is assumed): needs no calibration and no port, which is slow in a vm
void hv_wait_ms(uint32_t ms) { uint64_t t = rdtsc(); while (rdtsc() - t < ms * 3000000ull) asm volatile("pause"); }

uint32_t hv_others_running(const HvCpu* me, bool parked_too) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < HV_MAX_CPUS; i++) {
        const HvCpu* c = g_hv.cpu[i];
        if (c && c != me && !c->waiting && (parked_too || !c->parked)) n++;
    }
    return n;
}

struct Pen { volatile uint32_t* fb; uint32_t w, h, pitch, x, y, scale; };

static void draw(Pen& p, const char* s, uint32_t color) {
    for (; *s; s++) {
        if (*s == '\n' || p.x + 9 * p.scale > p.w) { p.x = p.w / 12; p.y += 20 * p.scale; if (*s == '\n') continue; }
        const unsigned char* g = vga_font_8x16[(uint8_t)*s];
        for (uint32_t y = 0; y < 16 * p.scale; y++) {
            if (p.y + y >= p.h) return;
            volatile uint32_t* row = p.fb + (uint64_t)(p.y + y) * (p.pitch / 4) + p.x;
            for (uint32_t x = 0; x < 8 * p.scale; x++) if (g[y / p.scale] & (0x80 >> (x / p.scale))) row[x] = color;
        }
        p.x += 8 * p.scale;
    }
}
static void draw_num(Pen& p, uint64_t v, uint32_t color, bool hex) {
    char b[24]; uint32_t k = 23, base = hex ? 16 : 10;
    b[k] = 0;
    do { b[--k] = "0123456789abcdef"[v % base]; v /= base; } while (v);
    if (hex) { b[--k] = 'x'; b[--k] = '0'; }
    draw(p, b + k, color);
}

static void screen(const HvDeath& d, bool back) {
    const HvScreen& s = g_hv.screen;
    if (!s.phys || s.pitch / 4 < s.w || (s.phys < g_hv.phys + g_hv.bytes && s.phys + (uint64_t)s.pitch * s.h > g_hv.phys)) return;
    Pen p = { (volatile uint32_t*)(HV_FB_VA + s.phys), s.w, s.h, s.pitch, s.w / 12, s.h / 5, s.w >= 1900 ? 2u : 1u };
    for (uint32_t y = 0; y < s.h; y++) {
        volatile uint32_t* row = p.fb + (uint64_t)y * (s.pitch / 4);
        for (uint32_t x = 0; x < s.w; x++) row[x] = 0x101014;
    }
    const uint32_t white = 0xF0F0F0, grey = 0x9A9AA2;
    draw(p, "Kurono has stopped.\n\n", white);
    draw(p, d.kind == HV_DEATH_TRIPLE ? "The processor could not go on (triple fault).\n"
          : d.kind == HV_DEATH_HANG   ? "It stopped answering.\n"
          : d.kind == HV_DEATH_HYPER  ? "The hypervisor stopped.\n"
                                      : "It ran into an error it could not continue from.\n", white);
    if (g_hv.note[0]) { draw(p, g_hv.note, white); draw(p, "\n", white); }
    draw(p, "\nprocessor ", grey); draw_num(p, d.cpu, grey, false);
    draw(p, "   rip ", grey); draw_num(p, d.rip, grey, true);
    draw(p, "   rsp ", grey); draw_num(p, d.rsp, grey, true);
    draw(p, "\ncr2 ", grey); draw_num(p, d.cr2, grey, true);
    draw(p, "   cr3 ", grey); draw_num(p, d.cr3, grey, true);
    draw(p, "   processors that did not stop: ", grey); draw_num(p, d.lost, grey, false);
    if (back) draw(p, "\n\nIt starts again now. Nobody has to do anything.\n", white);
    else {
        if (g_hv.back) draw(p, "\n\nIt was started again several times and did not hold.", white);
        draw(p, "\n\nPress a key to restart the computer. It restarts by itself in a minute.\n", white);
    }
}

// one fixed interrupt. kurono may stand between the two halves of its own command: the first is put back
void hv_ipi_to(uint32_t apic, uint32_t vector) {
    if (apic_mode() == 0xC00) { wrmsr(0x830, (uint64_t)apic << 32 | vector); return; }
    if (apic_mode() != 0x800) return;
    volatile uint32_t* a = (volatile uint32_t*)hv_phys(rdmsr(0x1B) & 0x000FFFFFFFFFF000ull);
    auto idle = [&] { for (uint32_t i = 0; i < 1000000 && (a[0x300 / 4] & (1u << 12)); i++) asm volatile("pause"); };
    const uint32_t was = a[0x310 / 4];
    idle(); a[0x310 / 4] = apic << 24; a[0x300 / 4] = vector; idle();
    a[0x310 / 4] = was;
}

[[noreturn]] void hv_park(HvCpu* c) {
    hv_guest_leave(c);
    c->parked = 1;
    while (!g_hv.phase) { hv_lend_a_hand(); asm volatile("pause"); }
    hv_come_back(c);
}

[[noreturn]] void hv_kurono_died(HvCpu* c, uint32_t kind) {
    // the first cpu here leads and all others stop. its number stands in "dead", so an
    // nmi that hits the leader itself does not stop it as well.
    uint32_t none = 0;
    if (!__atomic_compare_exchange_n(&g_hv.dead, &none, c->index + 1, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) hv_park(c);
    HvDeath& d = g_hv.death;
    d.kind = kind; d.cpu = c->index;
    d.rip = vmread(F_G_RIP); d.rsp = vmread(F_G_RSP); d.cr3 = vmread(F_G_CR3);
    asm volatile("mov %%cr2,%0" : "=r"(d.cr2));
    for (uint32_t t = 0; t < 20 && hv_others_running(c, false); t++) { hv_ipi_others(0xC4400); hv_wait_ms(50); }
    d.lost = hv_others_running(c, false);
    hv_say("kurono died, kind and cpu", kind, c->index);
    hv_say("rip and rsp", d.rip, d.rsp);
    hv_say("cr2 and cr3", d.cr2, d.cr3);
    hv_say("cpus stopped, not stopped", g_hv.cpus - 1 - d.lost, d.lost);
    if (g_hv.note[0]) hv_say(g_hv.note, 0, 0);
    const bool back = !d.lost && hv_may_come_back();
    if (g_hv.choices && kind != HV_DEATH_HYPER) hv_ask(c, back);
    screen(d, back);
    if (back) {
        hv_wait_ms(kind == HV_DEATH_HYPER ? 30000 : 3000);           // long enough to read the first line
        __atomic_store_n(&g_hv.phase, 1u, __ATOMIC_SEQ_CST);
        hv_come_back(c);
    }
    // a pc without the old keyboard controller answers 0xff for ever
    for (uint32_t i = 0; i < 256 && (inb(0x64) & 1); i++) (void)inb(0x60);
    const bool keys = inb(0x64) != 0xFF;
    for (uint32_t t = 0; t < 6000; t++) {
        if (keys && (inb(0x64) & 0x21) == 1 && !(inb(0x60) & 0x80)) break;              // a key went down
        hv_wait_ms(10);
    }
    hv_reset();
}

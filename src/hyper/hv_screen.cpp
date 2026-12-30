#include "hv.h"
#include "../faultscreen/player.h"
// the screen after kurono died: the place it handed over at its start, four choices, keys
// from the old keyboard controller. kurono is stopped and so are its devices, so its memory
// can hold the unpacked pictures; only the packed file lies in the memory kept here. when a
// picture fails in any way the plain screen takes over, and the choices work all the same.

static struct {
    FsPlayer* p;
    FsTarget  out, draw;                    // the screen; where a frame is made first
    uint8_t*  works; uint32_t nworks;
    volatile uint32_t on, row, inside, slots, broke;
    volatile uint64_t off_by;               // the machine is off at this time, drawn or not
    uint64_t  t0;
    HvCpu*    lead; bool back, pictures;
} G;
alignas(16) static uint8_t g_plain[FS_MIN];
static char g_text[640];

static uint32_t now() { return (uint32_t)((rdtsc() - G.t0) / (g_hv.tsc_ms ? g_hv.tsc_ms : 3000000)); }

// once each, before any program of kurono's runs
uint64_t hv_picture(uint64_t pa, uint64_t len, uint64_t tsc_ms) {
    if (g_hv.choices || len > g_hv.pic_room || pa >= HV_PHYS_TOP || len > HV_PHYS_TOP - pa || (pa < g_hv.phys + g_hv.bytes && pa + len > g_hv.phys)) return HV_BAD_CALL;
    uint8_t* to = (uint8_t*)hv_phys(g_hv.phys + g_hv.bytes - g_hv.pic_room); const uint8_t* from = (const uint8_t*)hv_phys(pa);
    for (uint64_t i = 0; i < len; i++) to[i] = from[i];
    g_hv.pic_len = (uint32_t)len;
    g_hv.still = (uint32_t)(tsc_ms >> 63); tsc_ms &= ~0ull >> 1;
    if (tsc_ms >= 100000 && tsc_ms <= 20000000) g_hv.tsc_ms = tsc_ms;
    g_hv.choices = 1;
    return 0;
}
uint64_t hv_room(uint64_t pa, uint64_t len) {
    if (g_hv.room_len || (pa & 4095) || pa < 0x100000 || pa >= HV_PHYS_TOP || len > (256u << 20) || len > HV_PHYS_TOP - pa || hv_ours(pa, len)) return HV_BAD_CALL;
    g_hv.room = pa; g_hv.room_len = len;
    return 0;
}
uint64_t hv_power(uint64_t v) {
    if (g_hv.power) return HV_BAD_CALL;
    g_hv.power = v | (1ull << 63);
    return 0;
}

static inline void outw(uint16_t p, uint16_t v) { asm volatile("outw %0,%1" :: "a"(v), "Nd"(p)); }
[[noreturn]] static void power_off() {
    const uint64_t w = g_hv.power;
    hv_say("switching the machine off", w, 0);
    if (w) {
        outw((uint16_t)w, (uint16_t)((((w >> 32) & 7) << 10) | 0x2000));
        if ((uint16_t)(w >> 16)) outw((uint16_t)(w >> 16), (uint16_t)((((w >> 40) & 7) << 10) | 0x2000));
    }
    hv_wait_ms(1500);
    hv_reset();                             // it does not go off this way: at least kurono is not left half dead
}

static void rows(uint8_t* work) {
    for (;;) {
        const uint32_t y = __atomic_fetch_add(&G.row, 24u, __ATOMIC_ACQ_REL);
        if (y >= G.draw.h) return;
        fs_rows(G.p, &G.draw, y, y + 24, work);
    }
}
// every stopped cpu, again and again
void hv_lend_a_hand() {
    const uint64_t by = G.off_by;
    if (by && rdtsc() > by) power_off();
    if (!G.on) return;
    __atomic_add_fetch(&G.inside, 1u, __ATOMIC_SEQ_CST);
    const uint32_t each = (fs_work() + 63) & ~63u;
    if (__atomic_load_n(&G.on, __ATOMIC_SEQ_CST)) for (uint32_t i = 1; i < G.nworks; i++) {
        if (__atomic_fetch_or(&G.slots, 1u << i, __ATOMIC_ACQ_REL) & (1u << i)) continue;
        rows(G.works + (uint64_t)i * each);
        __atomic_fetch_and(&G.slots, ~(1u << i), __ATOMIC_ACQ_REL);
        break;
    }
    __atomic_sub_fetch(&G.inside, 1u, __ATOMIC_SEQ_CST);
}

static bool open_pictures() {
    const HvScreen& s = g_hv.screen;
    const void* file = hv_phys(g_hv.phys + g_hv.bytes - g_hv.pic_room);
    const uint64_t back = (uint64_t)s.w * s.h * 4, each = (fs_work() + 63) & ~63u;
    const uint32_t need = fs_need(file, g_hv.pic_len);     // 0 as well when its hash is wrong
    const uint64_t a = (need + 4095ull) & ~4095ull, b = (back + 4095) & ~4095ull;
    if (!need || a + b + each > g_hv.room_len) { hv_say("no pictures: needed, there is", need ? a + b + each : 0, g_hv.room_len); return false; }
    uint8_t* room = (uint8_t*)hv_phys(g_hv.room);
    G.p = fs_init(room, need, file, g_hv.pic_len, g_hv.still, now());
    if (!G.p || fs_is_plain(G.p)) return false;
    G.draw = { room + a, s.w, s.h, s.w * 4, 4, 16, 8, 0 };
    G.works = room + a + b;
    const uint64_t n = (g_hv.room_len - a - b) / each;
    G.nworks = n > 16 ? 16 : (uint32_t)n;
    return true;
}

// false: a helper did not come back
static bool frame() {
    const uint32_t t = now();
    if (!G.pictures) { fs_frame(G.p, &G.out, t); return true; }
    fs_begin(G.p, t);
    __atomic_store_n(&G.row, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&G.on, 1u, __ATOMIC_SEQ_CST);
    rows(G.works);
    __atomic_store_n(&G.on, 0u, __ATOMIC_SEQ_CST);
    for (uint32_t k = 0; __atomic_load_n(&G.inside, __ATOMIC_SEQ_CST); k++) { if (k > 1000 || G.broke) return false; hv_wait_ms(1); }
    fs_end(G.p, &G.draw, t);
    for (uint32_t y = 0; y < G.out.h; y++) {
        volatile uint32_t* d = (volatile uint32_t*)((uint8_t*)G.out.pixels + (uint64_t)y * G.out.stride); const uint32_t* s = (const uint32_t*)G.draw.pixels + (uint64_t)y * G.out.w;
        for (uint32_t x = 0; x < G.out.w; x++) d[x] = s[x];
    }
    return true;
}

static void add(const char* s) { uint32_t n = 0; while (g_text[n]) n++; while (*s && n + 1 < sizeof(g_text)) g_text[n++] = *s++; g_text[n] = 0; }
static void add_num(uint64_t v, uint32_t base) {
    char b[24]; uint32_t k = 23; b[k] = 0;
    do { b[--k] = "0123456789abcdef"[v % base]; v /= base; } while (v);
    add(b + k);
}

[[noreturn]] static void act(FsAct a) {
    HvCpu* c = G.lead;
    hv_say("chosen", a, G.back);
    G.on = 0;
    if (a == FS_OFF) power_off();
    // it cannot be started from here (a cpu did not stop, or it died again and again): a
    // restart of the machine does what both of them mean
    if (!G.back) hv_reset();
    g_hv.choice = a;
    __atomic_store_n(&g_hv.phase, 1u, __ATOMIC_SEQ_CST);
    hv_come_back(c);
}

[[noreturn]] static void ask() {
    FsAct due = FS_NONE; uint32_t due_at = 0; bool touched = false, e0 = false, fresh = true;
    // a pc without the old keyboard controller answers 0xff for ever
    for (uint32_t i = 0; i < 256 && (inb(0x64) & 1); i++) (void)inb(0x60);
    const bool keys = inb(0x64) != 0xFF; const uint32_t opened = now();
    for (;;) {
        for (uint32_t i = 0; keys && i < 16 && (inb(0x64) & 1); i++) {
            const bool mouse = inb(0x64) & 0x20; const uint8_t k = inb(0x60);
            if (mouse) continue;
            if (k == 0xE0) { e0 = true; continue; }
            const bool ext = e0; e0 = false;
            if (k & 0x80) continue;
            touched = fresh = true;
            if (k == 0x48 || k == 0x4B) fs_key(G.p, FS_UP, now());
            else if (k == 0x50 || k == 0x4D) fs_key(G.p, FS_DOWN, now());
            else if (k == 0x1C || (k == 0x39 && !ext)) fs_key(G.p, FS_ENTER, now());
            else if (k == 0x01) fs_key(G.p, FS_BACK, now());
        }
        if (!touched && now() - opened > 30000) { touched = fresh = true; hv_say("no key: going on", 0, 0); fs_key(G.p, FS_ENTER, now()); }
        if (FsAct a = fs_due(G.p, now())) {
            due = a; due_at = now();
            if (a == FS_OFF) G.off_by = rdtsc() + (uint64_t)(3000 - FS_REGRET) * (g_hv.tsc_ms ? g_hv.tsc_ms : 3000000);
        }
        // straight onto the screen the plain one would flicker: only when something changed
        if (G.pictures || fresh || due) if (!frame()) { G.pictures = false; hv_draw_broke(); }
        fresh = false;
        if ((due == FS_OFF || due == FS_RESTORE) && fs_over(G.p, now())) act(due);
        if (due == FS_REBUILD && now() - due_at > 900) act(due);        // the light is out; kurono goes on with the lamps
        if (due == FS_WHAT) due = FS_NONE;
        if (!G.pictures) hv_wait_ms(10);
    }
}

// a fault in here, or a helper that is lost, while a picture is drawn: the plain screen,
// from the start, on the stack it happened on.
void hv_draw_broke() {
    if (!G.lead || G.broke > 1) return;
    HvCpu* me = this_cpu();
    const bool lead = me == G.lead;
    G.on = 0;
    G.broke = lead ? 2 : 1;
    if (!lead) for (;;) { if (g_hv.phase) return; if (G.off_by && rdtsc() > G.off_by) power_off(); asm volatile("pause"); }
    hv_say("drawing failed: the plain screen", 0, 0);
    if (G.off_by) power_off();
    G.pictures = false;
    G.p = fs_init(g_plain, sizeof(g_plain), 0, 0, true, now());
    fs_details(G.p, g_text);
    ask();
}

[[noreturn]] void hv_ask(HvCpu* c, bool back) {
    const HvScreen& s = g_hv.screen; const HvDeath& d = g_hv.death;
    G.lead = c; G.back = back; G.t0 = rdtsc(); G.on = G.inside = G.slots = G.broke = 0; G.off_by = 0; G.pictures = false;
    const bool seen = s.phys && s.pitch / 4 >= s.w && !(s.phys < g_hv.phys + g_hv.bytes && s.phys + (uint64_t)s.pitch * s.h > g_hv.phys);
    if (!seen) { hv_say("no screen: starting again", 0, 0); act(FS_RESTORE); }
    G.out = { (void*)(HV_FB_VA + s.phys), s.w, s.h, s.pitch, 4, 16, 8, 0 };
    g_text[0] = 0;
    // the facts, one to a line; the smallest surface holds eight lines of 26 letters
    add(d.kind == HV_DEATH_TRIPLE ? "Triple fault" : d.kind == HV_DEATH_HANG ? "No response" : "Panic");
    add("\nCPU "); add_num(d.cpu, 10);
    add("\nRIP "); add_num(d.rip, 16);
    add("\nRSP "); add_num(d.rsp, 16);
    add("\nCR2 "); add_num(d.cr2, 16);
    add("\nCR3 "); add_num(d.cr3, 16);
    add("\nCPUs not stopped "); add_num(d.lost, 10);
    hv_stop_devices();                  // from here on nobody else writes to kurono's memory
    G.pictures = open_pictures();
    if (!G.pictures) { G.p = fs_init(g_plain, sizeof(g_plain), 0, 0, true, now()); hv_say("the plain screen", g_hv.pic_len, 0); }
    else hv_say("the pictures are open, ms and helpers", now(), G.nworks);
    fs_details(G.p, g_text);
    ask();
}

#include "ask.h"
#include "ask_font.h"
// letters and boxes, the ground of the tiles, and who draws. whole numbers only.

HvArea g_area;
static int pt(int v) { return v * g_area.pct / 100; }

static uint32_t root(uint32_t v) {
    uint32_t r = 0;
    for (uint32_t b = 1u << 30; b; b >>= 2) { if (v >= r + b) { v -= r + b; r = (r >> 1) + b; } else r >>= 1; }
    return r;
}
int hv_edge(int x, int y, int x0, int y0, int w, int h, int r) {
    const int dx = x < x0 + r ? x0 + r - x : x > x0 + w - 1 - r ? x - (x0 + w - 1 - r) : 0;
    const int dy = y < y0 + r ? y0 + r - y : y > y0 + h - 1 - r ? y - (y0 + h - 1 - r) : 0;
    if (!dx && !dy) return -r * 16;
    if (!dx || !dy) return (dx + dy - r) * 16;
    return (int)root((uint32_t)((dx * dx + dy * dy) * 256)) - r * 16;
}

// the two files with floating point work behind this: kurono's registers are still in the cpu
struct Aside {
    alignas(16) uint8_t keep[512];
    uint64_t xcr0; bool sx;
    Aside() {
        if (!(read_cr4() & (1u << 9))) write_cr4(read_cr4() | (1u << 9));
        sx = (read_cr4() & (1u << 18)) != 0;
        xcr0 = 0;
        if (sx) {
            uint32_t a, d; asm volatile("xor %%ecx, %%ecx; xgetbv" : "=a"(a), "=d"(d) :: "ecx");
            xcr0 = ((uint64_t)d << 32) | a;
            if ((xcr0 & 3) != 3) { const uint64_t n = xcr0 | 3; asm volatile("xsetbv" :: "c"(0u), "a"((uint32_t)n), "d"((uint32_t)(n >> 32))); }
        }
        const uint32_t plain = 0x1F80; asm volatile("fxsave %0; ldmxcsr %1" : "=m"(keep) : "m"(plain));
    }
    ~Aside() {
        asm volatile("fxrstor %0" :: "m"(keep));
        if (sx && xcr0 && (xcr0 & 3) != 3) asm volatile("xsetbv" :: "c"(0u), "a"((uint32_t)xcr0), "d"((uint32_t)(xcr0 >> 32)));
    }
};
void hv_water(uint32_t what, int h, int w) { Aside a; hv_water_do(what, h, w); }
bool hv_look(uint32_t what) { Aside a; return hv_look_do(what); }

// work is split into bands. the cpus that stand still take them one after the other.
static struct { volatile uint32_t on, next, inside; uint32_t bands, most; void (*fn)(uint32_t band, uint32_t who); } P;
void hv_pool_start(void (*fn)(uint32_t, uint32_t), uint32_t bands, uint32_t most) { P.fn = fn; P.bands = bands; P.most = most; P.next = 0; __atomic_store_n(&P.on, 1u, __ATOMIC_SEQ_CST); }
bool hv_pool_one(uint32_t who) { if (hv_pool_over()) return false; const uint32_t b = __atomic_fetch_add(&P.next, 1u, __ATOMIC_ACQ_REL); if (b >= P.bands) return false; P.fn(b, who); return true; }
void hv_pool_help(uint32_t who) { while (hv_pool_one(who)) { } }
bool hv_pool_over() { return !P.on || P.next >= P.bands; }
void hv_pool_end() {        // no new helper comes in, the last ones go. a cpu that died with kurono never does
    __atomic_store_n(&P.on, 0u, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&P.inside, __ATOMIC_SEQ_CST) && !g_hv.dead) asm volatile("pause");
    asm volatile("sfence" ::: "memory");
}
// a cpu that stands still anyway
void hv_lend_water() {
    if (!__atomic_load_n(&P.on, __ATOMIC_ACQUIRE)) return;
    const uint32_t who = __atomic_fetch_add(&P.inside, 1u, __ATOMIC_SEQ_CST) + 1;
    if (__atomic_load_n(&P.on, __ATOMIC_SEQ_CST) && who < P.most && !hv_pool_over()) { Aside a; hv_pool_help(who); }
    __atomic_fetch_sub(&P.inside, 1u, __ATOMIC_SEQ_CST);
}
// an even part of the panel's own beat
uint32_t hv_even_beat() { return g_hv.hz >= 236 ? 120 : g_hv.hz >= 110 && g_hv.hz <= 170 ? g_hv.hz / 2 : 60; }

// ---- the ground of the tiles: all of the screen is the water's
bool hv_draw_open() {
    HvArea& a = g_area;
    a.s = g_hv.screen;
    if (!a.s.phys || !g_hv.ask_room || a.s.w < HV_TILE_W + 12 || a.s.h < 460) return false;
    a.k = a.s.w >= 2200 && a.s.h >= 1090 ? 2 : 1; a.pct = a.k * 100;
    a.w = (HV_TILE_W + 2 * HV_EDGE) * a.k; a.h = (HV_TILE_H + 2 * HV_EDGE) * a.k;
    if (a.w > (int)a.s.w) a.w = (int)a.s.w;
    if (a.h > (int)a.s.h) a.h = (int)a.s.h;
    if ((uint64_t)a.w * (uint64_t)a.h * 8 > g_hv.ask_room) return false;
    a.under = (uint32_t*)(HV_VA + g_hv.top); a.tile = a.under + a.w * a.h;      // under: room for the workers
    return a.open = true;
}
void hv_draw_begin(int h) {
    HvArea& a = g_area;
    a.tw = pt(HV_TILE_W); a.th = pt(h); a.clip = a.h; a.ink = 256;
    for (int i = 0; i < a.w * a.h; i++) a.tile[i] = 0;                          // only the writing, the glass is the water's
}
void hv_draw_close(bool at_once) {
    HvArea& a = g_area;
    if (!a.open) return;
    // nothing of it stays on the screen: kurono gets it black and is told to paint
    if (!at_once) hv_water(HV_W_BLACK);
    for (int y = 0; y < (int)a.s.h; y++) { volatile uint32_t* d = (volatile uint32_t*)(HV_FB_VA + a.s.phys + (uint64_t)(uint32_t)y * a.s.pitch); for (uint32_t x = 0; x < a.s.w; x++) d[x] = 0; }
    for (uint64_t i = 0; i < (uint64_t)a.w * (uint64_t)a.h * 2; i++) ((volatile uint32_t*)a.under)[i] = 0;
    asm volatile("sfence" ::: "memory");
    g_hv.painted = 1; a.open = false;
}

// ---- letters. kept twice as large as at 100 %; a pixel is the mean of four places in there

static int left() { return (g_area.w - g_area.tw) / 2; }
static int top() { return (g_area.h - g_area.th) / 2; }
static const HvGlyph& glyph(const HvFont& f, char c) { return f.g[(c >= 32 && c < 127 ? c : '?') - 32]; }
int hv_text_w(const char* s, int font) { int w = 0; for (; *s; s++) w += glyph(hv_fonts[font], *s).adv; return (w + 1) / 2; }
static uint32_t ink(const HvFont& f, const HvGlyph& g, int x, int y) {
    return x < 0 || y < 0 || x >= g.w || y >= g.h ? 0 : f.bits[g.at + (uint32_t)(y * ((g.w + 1) / 2) + x / 2)] >> (x & 1 ? 4 : 0) & 15;
}
int hv_text(int x, int y, int width, const char* s, uint32_t color, int font, int lines) {
    static const uint8_t step[HV_FONTS] = { 26, 32, 42, 23, 21, 21, 20, 18, 17 };
    const HvArea& a = g_area; const HvFont& f = hv_fonts[font]; const int one = 51200 / a.pct, q1 = one / 4, q2 = one * 3 / 4;        // a pixel of the screen in here, of 256
    while (*s && lines-- > 0) {
        // as many letters as fit; back to the last space, if there is one
        int n = 0, last = 0, w = 0;
        while (s[n] && s[n] != '\n' && (w += glyph(f, s[n]).adv) <= width * 2) { n++; if (s[n] == ' ') last = n; }
        if (s[n] && s[n] != '\n' && last) n = last;
        if (!n && s[0] != '\n') n = 1;
        for (int i = 0, at = x * 2; i < n; i++) {
            const HvGlyph& g = glyph(f, s[i]);
            const int gx = at + g.x, gy = y * 2 + f.base + g.y, x0 = gx * 256 / one, y0 = gy * 256 / one;
            for (int py = y0; py * one < (gy + g.h) * 256; py++) for (int px = x0; px * one < (gx + g.w) * 256; px++) {
                const int u = px * one - gx * 256, v = py * one - gy * 256;
                const uint32_t c = ink(f, g, (u + q1) >> 8, (v + q1) >> 8) + ink(f, g, (u + q2) >> 8, (v + q1) >> 8) + ink(f, g, (u + q1) >> 8, (v + q2) >> 8) + ink(f, g, (u + q2) >> 8, (v + q2) >> 8);
                const int tx = left() + px, ty = top() + py;
                if (c && tx >= 0 && ty >= 0 && tx < a.w && ty < a.clip) a.tile[ty * a.w + tx] = hv_mix(a.tile[ty * a.w + tx], color | 0xFF000000, c * 273 * a.ink >> 14);
            }
            at += g.adv;
        }
        s += n;
        if (*s == '\n' || *s == ' ') s++;
        y += step[font];
    }
    return y;
}

// ---- boxes

static void shade(int bx, int by, int bw, int bh, int radius, const uint32_t* c, const uint32_t* o) {      // colour and opacity: top, a third down, bottom
    const HvArea& a = g_area; const int x0 = left() + pt(bx), y0 = top() + pt(by), w = pt(bw) ? pt(bw) : 1, h = pt(bh) ? pt(bh) : 1;
    for (int y = y0 < 0 ? 0 : y0; y < y0 + h && y < a.clip; y++) {
        const uint32_t t = (uint32_t)((y - y0) * 768 / h); const int i = t >= 256; const uint32_t f = i ? (t - 256) / 2 : t;
        const uint32_t color = hv_mix(c[i], c[i + 1], f), op = (o[i] * (256 - f) + o[i + 1] * f) >> 8;
        for (int x = x0 < 0 ? 0 : x0; x < x0 + w && x < a.w; x++) {
            const uint32_t k = hv_cover(hv_edge(x, y, x0, y0, w, h, pt(radius))) * op * a.ink >> 16;
            if (k) a.tile[y * a.w + x] = hv_mix(a.tile[y * a.w + x], color | 0xFF000000, k);
        }
    }
}
void hv_box(int x, int y, int w, int h, int radius, uint32_t color, uint32_t opacity) { const uint32_t c[3] = { color, color, color }, o[3] = { opacity, opacity, opacity }; shade(x, y, w, h, radius, c, o); }
void hv_well(int x, int y, int w, int h, int radius) {
    static const uint32_t rim[3] = { 0xFFFFFF, 0xFFFFFF, 0xFFFFFF }, rim_o[3] = { 40, 90, 200 }, c[3] = { 0x1C3E54, 0x1C3E54, 0xFFFFFF }, o[3] = { 46, 20, 90 };
    shade(x, y, w, h, radius, rim, rim_o); shade(x + 1, y, w - 2, h - 1, radius - 1, c, o);
}
void hv_button(int right, int y, const char* label, const char* key, bool main) {
    const int w = hv_text_w(label, HV_SMALL) + hv_text_w(key, HV_SMALL) + 58, x = right - w;
    if (main) { static const uint32_t c[3] = { 0x3A5B6E, 0x24404F, 0x152A37 }, o[3] = { 256, 256, 256 }; hv_box(x, y, w, 52, 26, 0x6D8896, 256); shade(x + 1, y + 1, w - 2, 50, 25, c, o); }
    else hv_box(x, y, w, 52, 26, 0xFFFFFF, 70);
    hv_text(x + 22, y + 15, w, label, main ? 0xFFFFFF : INK, HV_SMALL, 1);
    hv_text(right - 22 - hv_text_w(key, HV_SMALL), y + 15, w, key, main ? 0xB9CBD6 : SOFT, HV_SMALL, 1);
}
int hv_head(const char* title, const char* body) { const bool big = hv_text_w(title, HV_BIG) <= HV_TILE_W - 2 * HV_M; hv_text(HV_M, big ? 36 : 42, HV_TILE_W - 2 * HV_M, title, INK, big ? HV_BIG : HV_MID, 1); return hv_text(HV_M, 88, HV_TILE_W - 2 * HV_M, body, SOFT, HV_SMALL, 2); }
void hv_field(int y, const HvLine& l, bool hide) {
    hv_well(HV_M, y, HV_TILE_W - 2 * HV_M, 62, 20);
    const char* s = l.t; int at = HV_M + 22;
    if (hide) { const int n = l.n > 28 ? 28 : (int)l.n; for (int i = 0; i < n; i++) hv_box(at + i * 17, y + 26, 11, 11, 5, INK, 256); at += n * 17; }
    else { while (hv_text_w(s, HV_MID) > 470) s++; hv_text(at, y + 15, 480, s, INK, HV_MID, 1); at += hv_text_w(s, HV_MID) + 1; }
    hv_box(at, y + 17, 2, 29, 0, INK, 256);
}
void hv_note(int y, const char* otherwise) {
    if (g_talk.note) hv_text(HV_M + 4, y, 520, g_talk.note, g_talk.bad ? RED : INK, HV_SMALL, 1);
    else hv_text(HV_M + 4, y, 520, hv_caps() ? "Caps Lock is on." : otherwise, SOFT, HV_SMALL, 1);
}
void hv_layout_line(int y) { hv_text(HV_M, y + 15, 200, "F2", SOFT, HV_SMALL, 1); hv_text(HV_M + 28, y + 15, 170, hv_layout_name(), SOFT, HV_SMALL, 1); }

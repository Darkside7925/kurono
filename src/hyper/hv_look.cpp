#include "ask.h"
#include "hv_math.h"
// the look of a question: Kurono's picture goes soft, dark and grey, with a small panel
// in front and a slit of light on top. the panel comes first and waits for nothing; idle
// cpus blur the picture meanwhile. needs sse, and hv_look() keeps Kurono's registers.

typedef uint8_t  B16 __attribute__((vector_size(16), aligned(1)));
typedef uint16_t V8 __attribute__((vector_size(16)));
typedef uint16_t U8 __attribute__((vector_size(16), aligned(2)));
typedef float    F4 __attribute__((vector_size(16)));
typedef short    S8 __attribute__((vector_size(16)));
typedef char     Q16 __attribute__((vector_size(16)));

#define PW 408                          // the panel, in the desktop's own units
#define PH 360                          // never higher
#define BG 0x0B0F11
#define TEXT_ 0xEEF2F3
#define GREY 0xA3AFB4
#define LIGHT 0xF3F7F6
#define QUIET 0x7D8A90
#define WARN 0xFFB3A3
#define WORKERS 16

HvPanel g_panel;
static HvPanel g_was;                   // the page before, while it folds away
static struct {
    bool whole, ready, first; int stage; uint32_t born, page, shook, clear, level, shown;     // times in ms; how far the blur is in, of 256
    int w, h, sw, sh, r;                // the screen; the small picture; how far it blurs
    int rx, ry, rw, rh;                 // where the panel and its shadow can be
    uint8_t *small, *work; uint64_t each_work, end, beat; int head;
    int px, py, pw, ph, from, corner; uint32_t o;       // the panel in this picture, pixels; o: of 256
    uint16_t sx[2048], sy[2048];
} S;

static uint32_t* under(int y) { return g_area.under + (S.whole ? (int64_t)y * S.w : (int64_t)(y - S.ry) * S.rw - S.rx); }
static uint16_t* little(int y) { return (uint16_t*)(S.small + (int64_t)(y < 0 ? 0 : y >= S.sh ? S.sh - 1 : y) * S.sw * 8); }
static uint8_t* mine(uint32_t who) { return S.work + who * S.each_work; }
static volatile uint32_t* glass(int y) { return (volatile uint32_t*)(HV_FB_VA + g_area.s.phys + (uint64_t)(uint32_t)y * g_area.s.pitch); }
static int px(float v) { return (int)(v * (float)g_area.pct / 100 + .5f); }

// reading picture memory word by word takes a tenth of a second on a real card; this fetches
// 64 bytes at once.
static void fetch(uint32_t* d, const volatile uint32_t* s, int n) {
    while (n > 0 && ((uint64_t)s & 63)) { *d++ = *s++; n--; }
    for (; n >= 16; n -= 16, d += 16, s += 16)
        asm volatile("movntdqa (%0),%%xmm0; movntdqa 16(%0),%%xmm1; movntdqa 32(%0),%%xmm2; movntdqa 48(%0),%%xmm3;"
                     "movups %%xmm0,(%1); movups %%xmm1,16(%1); movups %%xmm2,32(%1); movups %%xmm3,48(%1)" :: "r"(s), "r"(d) : "memory", "xmm0", "xmm1", "xmm2", "xmm3");
    while (n-- > 0) *d++ = *s++;
}
static void copy(uint32_t* d, const uint32_t* s, int n) { for (int i = 0; i < n; i++) d[i] = s[i]; }

// the picture behind is kept, made four times smaller, its colour taken and blurred.
// Three steps, done in bands.

static void take(uint32_t b, uint32_t) {
    const int y0 = (int)b * 32, y1 = least(y0 + 32, S.h);
    for (int y = y0; y < y1; y++) {
        uint32_t* u = under(y); const bool in = y >= S.ry && y < S.ry + S.rh;        // the panel stands there already: that part was fetched before
        fetch(u, glass(y), in ? S.rx : S.w);
        if (in) fetch(u + S.rx + S.rw, glass(y) + S.rx + S.rw, S.w - S.rx - S.rw);
    }
    const V8 none = {};
    for (int y = y0 / 4; y < least(y1 / 4, S.sh); y++) {
        uint16_t* d = little(y);
        for (int x = 0; x < S.sw; x++, d += 4) {
            V8 sum = {};
            for (int j = 0; j < 4; j++) { const B16 p = *(const B16*)(under(y * 4 + j) + x * 4); sum += (V8)__builtin_ia32_punpcklbw128((Q16)p, (Q16)none) + (V8)__builtin_ia32_punpckhbw128((Q16)p, (Q16)none); }
            const float c[3] = { (float)(sum[0] + sum[4]), (float)(sum[1] + sum[5]), (float)(sum[2] + sum[6]) }, grey = (c[0] * .072f + c[1] * .715f + c[2] * .213f) * .58f;
            for (int i = 0; i < 3; i++) d[i] = (uint16_t)((c[i] * .42f + grey) * 1.36f);     // brightness .68, 32 steps for one
            d[3] = 0;
        }
    }
}
static void box(const F4* s, F4* d, int n, int r) {
    F4 sum = s[0] * (float)(r + 1); const float part = 1.f / (float)(2 * r + 1);
    for (int i = 1; i <= r; i++) sum += s[least(i, n - 1)];
    for (int i = 0; i < n; i++) { d[i] = sum * part; sum += s[least(i + r + 1, n - 1)] - s[most(i - r, 0)]; }
}
static void line(uint16_t* p, int step, int n, uint32_t who) {
    F4 *a = (F4*)mine(who), *b = a + most(S.sw, S.sh);
    for (int i = 0; i < n; i++) { const uint16_t* q = p + (int64_t)i * step; a[i] = F4{ (float)q[0], (float)q[1], (float)q[2], 0 }; }
    box(a, b, n, S.r); box(b, a, n, S.r); box(a, b, n, S.r);
    for (int i = 0; i < n; i++) { uint16_t* q = p + (int64_t)i * step; for (int k = 0; k < 3; k++) q[k] = (uint16_t)b[i][k]; }
}
static void across(uint32_t b, uint32_t who) { for (int y = (int)b * 8; y < least((int)b * 8 + 8, S.sh); y++) line(little(y), 4, S.sw, who); }
static void down(uint32_t b, uint32_t who) { for (int x = (int)b * 8; x < least((int)b * 8 + 8, S.sw); x++) line(little(0) + x * 4, S.sw * 4, S.sh, who); }
static void prepare() {                 // the next step, when the last one is through
    if (S.ready || !S.whole || (S.stage && !hv_pool_over())) return;
    if (S.stage) hv_pool_end();
    switch (S.stage++) {
    case 0: hv_pool_start(take, (uint32_t)(S.h + 31) / 32, WORKERS); break;
    case 1: hv_pool_start(across, (uint32_t)(S.sh + 7) / 8, WORKERS); break;
    case 2: hv_pool_start(down, (uint32_t)(S.sw + 7) / 8, WORKERS); break;
    default: S.ready = true; S.clear = hv_now();
    }
}

// ---- one line of the screen

// row: kurono's own line. the soft one over it, level of 256; between the points of the small picture it is drawn straight
static void soften(uint32_t* row, int y, int x0, int x1, uint32_t level, uint8_t* room) {
    const int v = y * 2 - 3, fy = v & 7; const U8 *a = (const U8*)little(v >> 3), *b = (const U8*)little((v >> 3) + 1);
    uint16_t* R = (uint16_t*)room + 8;
    const uint16_t f0 = (uint16_t)(8 - fy), f1 = (uint16_t)fy, l1 = (uint16_t)level, l0 = (uint16_t)(256 - level);
    for (int i = 0; i < S.sw; i += 2) { const int n = i + 2 > S.sw ? S.sw - 2 : i; *(U8*)(R + n * 4) = (*(const U8*)((const uint16_t*)a + n * 4) * f0 + *(const U8*)((const uint16_t*)b + n * 4) * f1) >> 3; }
    for (int k = 0; k < 4; k++) { R[k - 4] = R[k]; R[S.sw * 4 + k] = R[S.sw * 4 + k + 4] = R[S.sw * 4 - 4 + k]; }
    static const uint16_t grain[4][4] = { { 8, 136, 40, 168 }, { 200, 72, 232, 104 }, { 56, 184, 24, 152 }, { 248, 120, 216, 88 } };       // no steps in soft dark places
    const uint16_t* g = grain[y & 3];
    const V8 g0 = { g[2], g[2], g[2], g[2], g[3], g[3], g[3], g[3] }, g1 = { g[0], g[0], g[0], g[0], g[1], g[1], g[1], g[1] }, none = {};
    static const V8 A0 = { 7, 7, 7, 7, 5, 5, 5, 5 }, B0 = { 1, 1, 1, 1, 3, 3, 3, 3 }, A1 = { 3, 3, 3, 3, 1, 1, 1, 1 }, B1 = { 5, 5, 5, 5, 7, 7, 7, 7 };
    for (int i = x0 / 4 - 1, last = (x1 + 3) / 4; i < last && i < S.sw; i++) {
        const uint16_t *p = R + i * 4, *q = p + 4;
        const V8 P = { p[0], p[1], p[2], 0, p[0], p[1], p[2], 0 }, Q = { q[0], q[1], q[2], 0, q[0], q[1], q[2], 0 };
        const V8 s0 = (P * A0 + Q * B0 + g0) >> 8, s1 = (P * A1 + Q * B1 + g1) >> 8;
        B16* d = (B16*)(row + i * 4 + 2); const B16 o = *d;
        const V8 o0 = (V8)__builtin_ia32_punpcklbw128((Q16)o, (Q16)none), o1 = (V8)__builtin_ia32_punpckhbw128((Q16)o, (Q16)none);
        *d = (B16)__builtin_ia32_packuswb128((S8)((o0 * l0 + s0 * l1) >> 8), (S8)((o1 * l0 + s1 * l1) >> 8));
    }
}
static void panel_over(uint32_t* row, int y) {
    if (!S.o || y < S.ry || y >= S.ry + S.rh) return;
    const uint32_t sy = (S.sy[y - S.ry] * S.o >> 8) * 141 >> 8;             // .55 of black
    const int in = y - S.py, src = S.from ? in * S.from / S.ph : 0; const bool on = in >= -1 && in <= S.ph;
    const uint32_t* t = g_area.tile + (int64_t)(src < 0 ? 0 : src >= S.from ? S.from - 1 : src) * S.pw;
    const bool plain = in >= S.corner && in < S.ph - S.corner;
    for (int x = S.rx; x < S.rx + S.rw; x++) {
        const int i = x - S.px; uint32_t c = row[x];
        if (const uint32_t k = S.sx[x - S.rx] * sy >> 8) c = hv_mix(c, 0, k);
        if (on && i >= -1 && i <= S.pw) {
            const int e = plain && i > 0 && i < S.pw - 1 ? -16 : hv_edge(x, y, S.px, S.py, S.pw, S.ph, S.corner);
            const uint32_t k = hv_cover(e), rim = hv_cover(e - 16) - k;
            if (rim) c = hv_mix(c, 0xFFFFFF, rim * 18 * S.o >> 16);
            if (k) c = hv_mix(c, t[i < 0 ? 0 : i >= S.pw ? S.pw - 1 : i], k * S.o >> 8);
        }
        row[x] = c;
    }
}
static bool g_all;                      // all of the screen, or the panel's part
static void show(uint32_t b, uint32_t who) {
    const int top = g_all ? 0 : S.ry, y1 = least(top + (int)b * 16 + 16, g_all ? S.h : S.ry + S.rh), x0 = g_all ? 0 : S.rx, x1 = g_all ? S.w : S.rx + S.rw;
    uint8_t* room = mine(who); uint32_t* row = (uint32_t*)(room + (uint64_t)most(S.sw, S.sh) * 16 + 256) + 8;
    for (int y = top + (int)b * 16; y < y1; y++) {
        copy(row + x0, under(y) + x0, x1 - x0);
        if (S.level) soften(row, y, x0, x1, S.level, room);
        panel_over(row, y);
        volatile uint32_t* d = glass(y);
        for (int x = x0; x < x1; x++) d[x] = row[x];
    }
}
static void send(bool all) {
    g_all = all;
    const uint32_t bands = (uint32_t)((all ? S.h : S.rh) + 15) / 16;
    if (S.whole && !S.ready) { for (uint32_t b = 0; b < bands; b++) show(b, WORKERS); asm volatile("sfence" ::: "memory"); return; }      // the others are at the blur
    hv_pool_start(show, bands, WORKERS); hv_pool_help(0); hv_pool_end();
}

// ---- the panel itself

static float bez(float p, float x1, float y1, float x2, float y2) {         // the browser's cubic-bezier
    if (p <= 0) return 0;
    if (p >= 1) return 1;
    float a = 0, b = 1, t = .5f;
    for (int i = 0; i < 14; i++) { t = (a + b) / 2; const float u = 1 - t, x = 3 * u * u * t * x1 + 3 * u * t * t * x2 + t * t * t; if (x < p) a = t; else b = t; }
    const float u = 1 - t; return 3 * u * u * t * y1 + 3 * u * t * t * y2 + t * t * t;
}
static float ease(float p) { return bez(p, .22f, .9f, .24f, 1); }
static float out(float p) { return bez(p, 0, 0, .58f, 1); }
static float since(uint32_t t, float ms) { return g_hv.still ? 1 : (float)(int32_t)(hv_now() - t) / ms; }

static int button(int right, int y, const char* label, const char* key, bool main) {
    const int a = hv_text_w(label, HV_P14B), w = 13 + a + 7 + hv_text_w(key, HV_P14) + 13, x = right - w;
    if (main) hv_box(x, y, w, 35, 4, LIGHT, 256);
    hv_text(x + 13, y + 9, w, label, main ? BG : TEXT_, HV_P14B, 1); hv_text(x + 20 + a, y + 9, w, key, main ? 0x56646A : GREY, HV_P14, 1);
    return x - 8;
}
static int room_h(const HvPanel& p) { static const int h[4] = { 0, 51, 146, 83 }; return h[p.room]; }
// the lower part: the three keys, the line for the password, or only the word. pressed: how many keys are down
static void room(const HvPanel& p, int y, int pressed, float word) {
    int right = PW - 22;
    if (p.room == 1) {
        static const char* const cap[3] = { "Ctrl", "Alt", "Del" }; int x = 22;
        for (int i = 0; i < 3; i++) {
            const bool dn = i < pressed; const int w = hv_text_w(cap[i], HV_P12B) + 20, at = y + 20 + dn;
            hv_box(x, at, w, 31, 4, dn ? LIGHT : 0x464A4B, 256); if (!dn) hv_box(x + 1, at + 1, w - 2, 28, 3, BG, 256);
            hv_text(x + 10, at + 7, w, cap[i], dn ? BG : TEXT_, HV_P12B, 1); x += w + 5;
        }
        hv_text(x + 2, y + 27, 90, "to answer", GREY, HV_P14, 1); y += 18;
    } else {
        // the own word, small and quiet, right above where the eyes are while typing. when there is none it is said aloud
        const char* w = g_secret.word ? g_secret.text : g_secret.lost || !g_secret.have_key ? "word can't be read" : "no word set";
        hv_text(22, y + 16, 240, p.label, GREY, HV_P13, 1);
        const uint32_t ink = g_area.ink; g_area.ink = (uint32_t)((float)ink * word); hv_text(right - hv_text_w(w, HV_P12), y + 17, 200, w, g_secret.word ? QUIET : WARN, HV_P12, 1); g_area.ink = ink;
        if (p.room == 2) {
            const HvLine& l = g_talk.line; const char* s = l.t; int at = 22;
            if (p.hide) { const int n = l.n > 26 ? 26 : (int)l.n; for (int i = 0; i < n; i++) hv_box(at + i * 13, y + 50, 8, 8, 4, TEXT_, 256); at += n * 13; }
            else { while (hv_text_w(s, HV_P18) > 350) s++; hv_text(at, y + 43, 360, s, TEXT_, HV_P18, 1); at += hv_text_w(s, HV_P18) + 1; }
            if (hv_now() / 530 & 1 || g_hv.still) hv_box(at, y + 43, 1, 22, 0, LIGHT, 256);
            hv_box(22, y + 75, PW - 44, 1, 0, LIGHT, 256);
            char f2[40] = "F2 changes the keys: "; int n = 21; for (const char* q = hv_layout_name(); *q && n < 39; ) f2[n++] = *q++;
            if (g_talk.note) hv_text(22, y + 83, PW - 44, g_talk.note, g_talk.bad ? WARN : GREY, HV_P13, 1);
            else hv_text(22, y + 83, PW - 44, hv_caps() ? "Caps Lock is on." : f2, hv_caps() ? WARN : QUIET, hv_caps() ? HV_P13 : HV_P12, 1);
            y += 111;
        } else y += 48;
    }
    for (const auto& b : p.b) if (b.text) right = button(right, y, b.text, b.key, b.main);
}
static int words(const HvPanel& p) {    // -> how far they reach
    int y = hv_text(22, 24, PW - 44, p.title, TEXT_, HV_P18, 1) + 5;
    if (p.says && p.says[0]) y = hv_text(22, y + 2, PW - 44, p.says, p.small ? 0xD3DBDE : GREY, HV_P14, 3) - 2;
    if (p.small) y = hv_text(22, y + 4, PW - 44, p.small, QUIET, HV_P12, 2);
    return y;
}
// the panel as it is at this moment, into g_area.tile. -> its height in pixels
static int paint() {
    HvArea& a = g_area; const HvPanel& p = g_panel;
    const bool keys = g_was.room == 1 && p.room != 1; const uint32_t at = S.page + (keys ? 210 : 0);       // first the caps go down
    const float e = g_was.room ? ease(since(at, 400)) : 1, f = g_was.room ? out(since(at, 180)) : 1;
    for (int i = 0; i < a.w * a.h; i++) a.tile[i] = 0xFF000000 | BG;
    a.clip = a.h; a.ink = 256;
    // the light behind the wall: waiting it breathes, answered it runs out to both edges
    const float half = (float)a.w / 2, wait = .46f + .09f * (1 - sine((float)(hv_now() - S.born) * 6.2831853f / 3400 + 1.5707963f) * (g_hv.still ? 0 : 1)), s = p.room == 1 ? wait : keys ? wait + (2.6f - wait) * e : 2.6f;
    const float glow = p.room == 1 ? 0 : g_was.room ? cl(since(at, 500)) : 1; const int slit = px(3), low = px(57);
    for (int y = 0; y < low; y++) for (int x = 0; x < a.w; x++) {
        const float d = (float)x + .5f - half; const float v = y < slit ? cl(1 - (d < 0 ? -d : d) / (s * half)) : .11f * glow * (1 - (float)(y - slit) / (float)(low - slit));
        a.tile[y * a.w + x] = hv_mix(a.tile[y * a.w + x], 0xFF000000 | LIGHT, (uint32_t)(v * 256));
    }
    if (g_was.title && g_was.title != p.title) a.ink = (uint32_t)(f * 256);
    const int head = words(p); a.ink = 256;
    const float here = g_was.room ? (float)S.head + (float)(head - S.head) * e : (float)head; float y = here;
    if (g_was.room && e < 1) { a.clip = px(y + (float)room_h(g_was) * (1 - e)); a.ink = (uint32_t)((1 - f) * 256); room(g_was, (int)y, keys ? (int)(since(S.page, 55) + 1) : 0, 1); y += (float)room_h(g_was) * (1 - e); }
    else S.head = head;
    const float h = y + (float)room_h(p) * e; a.clip = e < 1 ? px(h) : a.h; a.ink = (uint32_t)(f * 256);
    room(p, (int)y, 0, g_was.room ? out(since(at + 160, 500)) : 1);
    return least(px(h + 18), a.h);
}
static float phi(float z) { return 1 / (1 + ex(-1.702f * z)); }
// where it stands and its shadow. flat: 1 = as it is, 0 = a line
static void place(int h, float flat, float o, float rise, float aside) {
    S.from = h; S.ph = most((int)((float)h * flat), 1); S.pw = g_area.w; S.corner = least(px(5), S.ph / 2); S.o = (uint32_t)(cl(o) * 256);
    S.px = (S.w - S.pw) / 2 + (int)(aside * (float)g_area.pct / 100); S.py = (S.h - S.ph) / 2 + px(rise);
    const float g = 35 * (float)g_area.pct / 100;
    for (int i = 0; i < S.rw; i++) { const float x = (float)(S.rx + i - S.px); S.sx[i] = (uint16_t)(256 * (phi(x / g) - phi((x - (float)S.pw) / g))); }
    for (int i = 0; i < S.rh; i++) { const float y = (float)(S.ry + i - S.py - px(26)); S.sy[i] = (uint16_t)(256 * (phi(y / g) - phi((y - (float)S.ph) / g))); }
}
static void wait_beat() {
    const uint64_t each = hv_ticks(1000) / g_hv.beat;
    // until then it helps with the blur, a little of it even when it is late already
    for (int n = 0; (rdtsc() - S.beat < each || (n < 4 && S.whole && !S.ready)) && !g_hv.dead; n++) if (!(S.whole && !S.ready && hv_pool_one(0))) { prepare(); asm volatile("pause"); }
    S.beat = rdtsc() - S.beat > each * 2 ? rdtsc() : S.beat + each;
#ifdef HV_HOST
    void hv_look_beat(); hv_look_beat();
#endif
}

static bool open() {
    HvArea& a = g_area;
    a.s = g_hv.screen; S.w = (int)a.s.w; S.h = (int)a.s.h;
    a.pct = (int)g_hv.scale; if (a.pct < 50) a.pct = 100;
    while (a.pct > 50 && (S.w < px(PW + 24) || S.h < px(PH + 24) || (S.w < px(PW + 200) && a.pct > 200))) a.pct -= 25;
    if (!a.s.phys || !g_hv.ask_room || S.w < px(PW) || S.h < px(PH)) return false;
    a.w = a.tw = px(PW); a.h = a.th = px(PH);
    S.rx = most(S.w / 2 - px(PW / 2 + 96), 0) & ~15; S.ry = most(S.h / 2 - px(PH / 2 + 70), 0);
    S.rw = least(S.w / 2 + px(PW / 2 + 96), S.w) - S.rx; S.rh = least(S.h / 2 + px(PH / 2 + 126), S.h) - S.ry;
    if (S.rw > 2048 || S.rh > 2048) return false;
    S.sw = S.w / 4; S.sh = S.h / 4; S.r = most(px(4), 1);
    // kurono's picture, the small one, room for every worker, the panel. a screen that is larger than what was put aside: only its middle
    const int longer = most(S.w, S.h); S.each_work = ((uint64_t)longer * 12 + 64 * 16) & ~63ull;
    const uint64_t rest = S.each_work * (WORKERS + 1) + (uint64_t)a.w * (uint64_t)a.h * 4, full = (((uint64_t)S.w * (uint64_t)S.h * 4 + 63) & ~63ull) + (uint64_t)S.sw * (uint64_t)S.sh * 8 + 64;
    S.whole = full + rest <= g_hv.ask_room;
    const uint64_t kept = S.whole ? full : (((uint64_t)S.rw * (uint64_t)S.rh * 4 + 127) & ~63ull);
    if (kept + rest > g_hv.ask_room) return false;
    a.under = (uint32_t*)(HV_VA + g_hv.top); S.small = (uint8_t*)a.under + (((uint64_t)S.w * (uint64_t)S.h * 4 + 63) & ~63ull);
    S.work = (uint8_t*)a.under + ((kept + 63) & ~63ull); a.tile = (uint32_t*)(S.work + S.each_work * (WORKERS + 1)); S.end = (uint64_t)(a.tile + a.w * a.h);
    for (int y = S.ry; y < S.ry + S.rh; y++) fetch(under(y) + S.rx, glass(y) + S.rx, S.rw);
    a.open = true; S.ready = false; S.first = true; S.stage = 0; S.level = S.shown = 0; S.shook = 0; g_was.room = 0; g_was.title = nullptr; S.head = 0;
    g_hv.beat = hv_even_beat(); S.born = S.page = hv_now(); S.beat = rdtsc() - hv_ticks(1000);
    prepare();
    return true;
}
static void frame() {
    if (!S.first) wait_beat();
    prepare();
    const int h = paint(); const float age = S.first ? .06f : since(S.born, 160);
    float aside = 0;
    if (S.shook) { const float t = since(S.shook, 340); static const float at[5] = { 0, .2f, .48f, .74f, 1 }, to[5] = { 0, -7, 5, -3, 0 }; if (t >= 1) S.shook = 0; else for (int i = 0; i < 4; i++) if (t >= at[i] && t < at[i + 1]) aside = to[i] + (to[i + 1] - to[i]) * out((t - at[i]) / (at[i + 1] - at[i])); }
    place(h, 1, out(age), 10 * (1 - ease(since(S.born, 340))), aside);
    if (S.ready) S.level = (uint32_t)(256 * out(since(S.clear, 260)));
    send(S.level != S.shown); S.shown = S.level;
    if (S.first) hv_speed(0, g_hv.asked_at);
    if (S.first || age < 1) hv_speed(1, g_hv.asked_at);      // stays at the last picture before it stood
    S.first = false;
}
// the panel closes to a line, then the colour comes back. leave: something else covers the screen now
static void close(bool leave) {
    const uint32_t t0 = hv_now(); const int h = paint(); const float from = (float)S.level;
    if (!g_hv.still) for (float t; (t = (float)(hv_now() - t0)) < (leave || !S.level ? 290 : 650) && !g_hv.dead; ) {
        wait_beat(); if (S.whole && !S.ready) prepare();
        place(h, 1 - .988f * bez(t / 240, .6f, 0, .75f, .2f), 1 - bez((t - 190) / 100, .42f, 0, 1, 1), 0, 0);
        if (!leave) S.level = (uint32_t)(from * (1 - out((t - 230) / 420)));
        send(S.level != S.shown || S.level); S.shown = S.level;
    }
}
static void gone(bool leave) {
    hv_pool_end();
    // what kurono had there, to the pixel
    const bool all = S.whole && S.ready;
    if (!leave) for (int y = all ? 0 : S.ry; y < (all ? S.h : S.ry + S.rh); y++) { const int x0 = all ? 0 : S.rx, x1 = all ? S.w : S.rx + S.rw; volatile uint32_t* d = glass(y); const uint32_t* u = under(y); for (int x = x0; x < x1; x++) d[x] = u[x]; }
    for (volatile uint64_t* p = (volatile uint64_t*)S.work; (uint64_t)p + 8 <= S.end; p++) *p = 0;       // the word was in there as a picture
    asm volatile("sfence" ::: "memory");
    g_area.open = false; S.o = 0;
}
bool hv_look_do(uint32_t what) {
    switch (what) {
    case HV_L_OPEN: return open();
    case HV_L_FRAME: frame(); break;
    case HV_L_PAGE: if (!S.first) { g_was = g_panel; S.page = hv_now(); } break;
    case HV_L_NO: S.shook = hv_now() | 1; break;
    case HV_L_CLOSE: close(false); gone(false); break;
    case HV_L_LEAVE: close(true); gone(true); break;
    case HV_L_GONE: gone(false); break;
    }
    return true;
}

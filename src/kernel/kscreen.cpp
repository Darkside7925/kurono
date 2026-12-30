// kscreen: see kscreen.h.
#include "kscreen.h"
#include "../ui/vga_font.h"

namespace KScreen {
namespace {

struct Ctx {
    const Fb* fb;
    uint32_t bg;
    uint32_t fg;
};

inline float fsqrt(float x) {
    float r;
    __asm__ ("sqrtss %1, %0" : "=x"(r) : "x"(x));
    return r;
}
inline float fclamp(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
inline int imin(int a, int b) { return a < b ? a : b; }
inline int imax(int a, int b) { return a > b ? a : b; }

uint32_t mix(uint32_t a, uint32_t b, int t255) {
    if (t255 <= 0) return a;
    if (t255 >= 255) return b;
    uint32_t r = (((a >> 16) & 0xFF) * (255 - t255) + ((b >> 16) & 0xFF) * t255) / 255;
    uint32_t g = (((a >> 8) & 0xFF) * (255 - t255) + ((b >> 8) & 0xFF) * t255) / 255;
    uint32_t bl = ((a & 0xFF) * (255 - t255) + (b & 0xFF) * t255) / 255;
    return 0xFF000000u | (r << 16) | (g << 8) | bl;
}

void px(const Fb& fb, int x, int y, uint32_t c) {
    if (x < 0 || y < 0 || (uint32_t)x >= fb.width || (uint32_t)y >= fb.height) return;
    volatile uint8_t* p = (volatile uint8_t*)(uintptr_t)(fb.addr + (uint64_t)y * fb.pitch + (uint64_t)x * (fb.bpp / 8));
    uint8_t r = (uint8_t)(c >> 16), g = (uint8_t)(c >> 8), b = (uint8_t)c;
    if (fb.bpp == 32) *(volatile uint32_t*)p = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
    else if (fb.bpp == 24) { p[0] = b; p[1] = g; p[2] = r; }
    else if (fb.bpp == 16) *(volatile uint16_t*)p = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

void rect(const Fb& fb, int x, int y, int w, int h, uint32_t c) {
    int x0 = imax(x, 0), y0 = imax(y, 0);
    int x1 = imin(x + w, (int)fb.width), y1 = imin(y + h, (int)fb.height);
    if (x0 >= x1 || y0 >= y1) return;
    for (int yy = y0; yy < y1; yy++) {
        if (fb.bpp == 32) {
            volatile uint32_t* row = (volatile uint32_t*)(uintptr_t)(fb.addr + (uint64_t)yy * fb.pitch) + x0;
            uint32_t v = 0xFF000000u | c;
            for (int xx = x0; xx < x1; xx++) *row++ = v;
        } else {
            for (int xx = x0; xx < x1; xx++) px(fb, xx, yy, c);
        }
    }
    __asm__ __volatile__("sfence" ::: "memory");
}

// text: the vga 8x16 font at an integer scale
void glyph(const Ctx& c, int x, int y, unsigned char ch, int scale, uint32_t col) {
    const unsigned char* g = vga_font_8x16[ch];
    for (int row = 0; row < 16; row++) {
        unsigned char bits = g[row];
        if (!bits) continue;
        int col0 = -1;
        for (int bit = 0; bit <= 8; bit++) {
            bool on = bit < 8 && (bits & (0x80 >> bit));
            if (on && col0 < 0) col0 = bit;
            if (!on && col0 >= 0) {
                rect(*c.fb, x + col0 * scale, y + row * scale, (bit - col0) * scale, scale, col);
                col0 = -1;
            }
        }
    }
}

void text(const Ctx& c, int x, int y, const char* s, int scale, uint32_t col, int n = -1) {
    for (int i = 0; s[i] && (n < 0 || i < n); i++) glyph(c, x + i * 8 * scale, y, (unsigned char)s[i], scale, col);
}

// word wrap into lines no wider than maxw; returns the y after the last line.
int wrap(const Ctx& c, int x, int y, const char* s, int scale, uint32_t col, int maxw, int line_h) {
    int maxc = maxw / (8 * scale);
    if (maxc < 8) maxc = 8;
    int i = 0;
    while (s[i]) {
        if (s[i] == '\n') { i++; y += line_h / 2; continue; }
        int len = 0, last_space = -1;
        while (s[i + len] && s[i + len] != '\n' && len < maxc) {
            if (s[i + len] == ' ') last_space = len;
            len++;
        }
        int take = len;
        if (s[i + len] && s[i + len] != '\n' && last_space > 0) take = last_space;
        text(c, x, y, s + i, scale, col, take);
        y += line_h;
        i += take;
        while (s[i] == ' ') i++;
    }
    return y;
}

// rounded rectangle: filled, or a 2 px outline.
void rrect(const Ctx& c, int x, int y, int w, int h, float r, uint32_t col, bool fill) {
    for (int yy = y; yy < y + h; yy++)
        for (int xx = x; xx < x + w; xx++) {
            float px0 = xx + 0.5f - (x + w * 0.5f), py0 = yy + 0.5f - (y + h * 0.5f);
            float qx = (px0 < 0 ? -px0 : px0) - (w * 0.5f - r), qy = (py0 < 0 ? -py0 : py0) - (h * 0.5f - r);
            float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
            float sd = fsqrt(ox * ox + oy * oy) + (qx > qy ? (qx < 0 ? qx : 0) : (qy < 0 ? qy : 0)) - r;
            float cov = fill ? fclamp(0.5f - sd, 0.0f, 1.0f)
                             : fclamp(1.5f - (sd < 0 ? -sd : sd), 0.0f, 1.0f);
            if (cov > 0.0f) px(*c.fb, xx, yy, mix(c.bg, col, (int)(cov * 255.0f)));
        }
}

struct Geo {
    int unit;        // text scale for the body
    int head;        // text scale for the headline
    int left, top, maxw;
};

Geo geo(const Fb& fb) {
    Geo g;
    g.unit = fb.height >= 1400 ? 3 : (fb.height >= 700 ? 2 : 1);
    g.head = fb.width >= 2400 ? 5 : (fb.width >= 1500 ? 4 : (fb.width >= 900 ? 3 : 2));
    g.left = (int)fb.width / 9;
    g.top = (int)fb.height / 7;
    g.maxw = (int)fb.width - 2 * g.left;
    return g;
}

int to_dec(int v, char* out) {
    char t[12]; int n = 0;
    if (v <= 0) { out[0] = '0'; out[1] = 0; return 1; }
    while (v && n < 11) { t[n++] = (char)('0' + v % 10); v /= 10; }
    int o = 0; while (n) out[o++] = t[--n];
    out[o] = 0;
    return o;
}

// text mode cells
// one 8x16 cell, background included, so a redraw needs no clear.
void cell(const Text& t, int col, int row, unsigned char ch, bool inv) {
    const Fb& fb = t.fb;
    int s = t.scale;
    int x = t.x0 + col * 8 * s, y = t.y0 + row * 16 * s;
    uint32_t fg = inv ? t.bg : t.fg, bg = inv ? t.fg : t.bg;
    const unsigned char* g = vga_font_8x16[ch];
    for (int r = 0; r < 16; r++) {
        unsigned char bits = g[r];
        for (int sy = 0; sy < s; sy++) {
            int yy = y + r * s + sy;
            if (yy < 0 || (uint32_t)yy >= fb.height) continue;
            if (fb.bpp == 32) {
                volatile uint32_t* p = (volatile uint32_t*)(uintptr_t)(fb.addr + (uint64_t)yy * fb.pitch) + x;
                for (int b = 0; b < 8; b++) {
                    uint32_t v = 0xFF000000u | ((bits & (0x80 >> b)) ? fg : bg);
                    for (int sx = 0; sx < s; sx++) *p++ = v;
                }
            } else {
                for (int b = 0; b < 8; b++)
                    for (int sx = 0; sx < s; sx++) px(fb, x + b * s + sx, yy, (bits & (0x80 >> b)) ? fg : bg);
            }
        }
    }
}

// the text-mode screens: where the progress / countdown row sits, shared by
// Draw and DrawProgress. -1 = none.
int g_prog_row = -1;
int g_prog_col = 0;

void text_progress(const Text& t, const Screen& s) {
    if (g_prog_row < 0 || g_prog_row >= t.rows) return;
    TextClearRow(t, g_prog_row);
    char buf[128]; int p = 0;
    auto put = [&](const char* a) { while (a && *a && p < 120) buf[p++] = *a++; };
    if (s.progress >= 0) {
        put(s.progress_text ? s.progress_text : "Working");
        put(" ");
        static const char spin[4] = { '|', '/', '-', '\\' };
        buf[p++] = spin[(s.progress & 0x7FFFFFFF) % 4];
    } else if (s.countdown >= 0) {
        char d[12]; to_dec(s.countdown, d);
        put("Restarting in "); put(d); put(s.countdown == 1 ? " second." : " seconds.");
    }
    buf[p] = 0;
    TextPut(t, g_prog_col, g_prog_row, buf);
}

}  // namespace

void InitScreen(Screen& s) {
    s.tone = TONE_BLUE; s.headline = nullptr; s.body = nullptr; s.code = nullptr; s.tech = nullptr;
    s.progress = -1; s.progress_text = nullptr; s.choices = nullptr; s.nchoices = 0; s.selected = 0;
    s.countdown = -1;
}

// the entry points realign the stack: they also run from exception handlers,
// whose stacks are not 16 byte aligned, and the float code below may use
// aligned sse spills (a misaligned movaps is a #GP inside the panic).
// the text grid (kscreen.h)
__attribute__((force_align_arg_pointer))
void TextInit(Text& t, const Fb& fb, uint32_t bg, uint32_t fg) {
    t.fb = fb; t.bg = bg & 0xFFFFFF; t.fg = fg & 0xFFFFFF;
    t.scale = 1; t.cols = t.rows = 0; t.x0 = t.y0 = 0;
    if (!fb.addr || !fb.width || !fb.height || (fb.bpp != 16 && fb.bpp != 24 && fb.bpp != 32)) return;
    // natural size, or 2x on a big screen (1800x1000 and up).
    t.scale = (fb.width >= 1800 && fb.height >= 1000) ? 2 : 1;
    t.cols = (int)fb.width / (8 * t.scale);
    t.rows = (int)fb.height / (16 * t.scale);
    t.x0 = ((int)fb.width - t.cols * 8 * t.scale) / 2;
    t.y0 = ((int)fb.height - t.rows * 16 * t.scale) / 2;
}

__attribute__((force_align_arg_pointer))
void TextClear(const Text& t) {
    if (!t.cols) return;
    rect(t.fb, 0, 0, (int)t.fb.width, (int)t.fb.height, t.bg);
}

__attribute__((force_align_arg_pointer))
int TextPut(const Text& t, int col, int row, const char* s, bool inverse, int n) {
    if (!t.cols || !s || row < 0 || row >= t.rows) return col;
    for (int i = 0; s[i] && (n < 0 || i < n); i++, col++) {
        if (col < 0) continue;
        if (col >= t.cols) break;
        unsigned char ch = (unsigned char)s[i];
        if (ch == '\t' || ch == '\n' || ch == '\r') ch = ' ';
        cell(t, col, row, ch, inverse);
    }
    __asm__ __volatile__("sfence" ::: "memory");
    return col;
}

__attribute__((force_align_arg_pointer))
void TextClearRow(const Text& t, int row) {
    if (!t.cols || row < 0 || row >= t.rows) return;
    int h = 16 * t.scale;
    rect(t.fb, 0, t.y0 + row * h, (int)t.fb.width, h, t.bg);
}

__attribute__((force_align_arg_pointer))
int TextWrap(const Text& t, int col, int row, const char* s, int width) {
    if (!s) return row;
    if (width < 8) width = 8;
    int i = 0;
    while (s[i]) {
        if (s[i] == '\n') { i++; row++; continue; }
        int len = 0, last_space = -1;
        while (s[i + len] && s[i + len] != '\n' && len < width) {
            if (s[i + len] == ' ') last_space = len;
            len++;
        }
        int take = len;
        if (s[i + len] && s[i + len] != '\n' && s[i + len] != ' ' && last_space > 0) take = last_space;
        TextPut(t, col, row, s + i, false, take);
        row++;
        i += take;
        while (s[i] == ' ') i++;
        if (s[i] == '\n') i++;
    }
    return row;
}

// the error screens in text mode: the inverse " KURONO " block, the plain
// sentence and paragraph, the stop line and the technical details, then the
// progress / countdown row or the choices as a numbered list.
__attribute__((force_align_arg_pointer))
void Draw(const Fb& fb, const Screen& s) {
    Text t;
    TextInit(t, fb, s.tone == TONE_RED ? PANIC_BG : BLUE_BG, TEXT_FG);
    if (!t.cols) return;
    TextClear(t);
    int L = t.cols >= 90 ? 2 : 1;
    int W = t.cols - L - 2;
    if (W > 72) W = 72;   // the panic screen's measure
    int row = 1;
    TextPut(t, L, row, " KURONO ", true);
    row += 2;
    if (s.headline) row = TextWrap(t, L, row, s.headline, W);
    if (s.body) { row++; row = TextWrap(t, L, row, s.body, W); }
    row++;
    if (s.code) {
        char line[64]; int p = 0;
        const char* a = "*** STOP: ";
        while (*a) line[p++] = *a++;
        for (int i = 0; s.code[i] && p < 60; i++) line[p++] = s.code[i];
        line[p] = 0;
        TextPut(t, L, row++, line);
    }
    if (s.tech) {
        TextPut(t, L, row, "***  ");
        row = TextWrap(t, L + 5, row, s.tech, W - 5);
    }
    row++;
    g_prog_row = -1;
    if (s.progress >= 0 || s.countdown >= 0) {
        g_prog_row = row; g_prog_col = L;
        text_progress(t, s);
        row += 2;
    }
    if (s.choices && s.nchoices > 0) {
        for (int i = 0; i < s.nchoices && row < t.rows - 2; i++) {
            char num[8] = { ' ', ' ', '[', (char)('1' + (i < 9 ? i : 8)), ']', ' ', 0, 0 };
            int c = TextPut(t, L, row, num);
            bool sel = i == s.selected;
            if (sel) c = TextPut(t, c, row, " ", true);
            c = TextPut(t, c, row, s.choices[i] ? s.choices[i] : "", sel);
            if (sel) TextPut(t, c, row, " ", true);
            row++;
        }
        row++;
        TextPut(t, L, row, "Use the arrow keys or Tab to select, Enter to choose, or press the number.");
    }
    __asm__ __volatile__("sfence; mfence" ::: "memory");
}

__attribute__((force_align_arg_pointer))
void DrawProgress(const Fb& fb, const Screen& s) {
    if (g_prog_row < 0) return;
    Text t;
    TextInit(t, fb, s.tone == TONE_RED ? PANIC_BG : BLUE_BG, TEXT_FG);
    if (!t.cols) return;
    text_progress(t, s);
    __asm__ __volatile__("sfence; mfence" ::: "memory");
}

__attribute__((force_align_arg_pointer))
void DrawConsole(const Fb& fb, Tone tone, const char* const* lines, int n, const char* input) {
    if (!fb.addr || !fb.width || !fb.height) return;
    Ctx c;
    c.fb = &fb;
    c.bg = tone == TONE_RED ? 0xFF5E1212u : 0xFF0A2A5Cu;   // a shade darker than the screen
    c.fg = 0xFFFFFFFFu;
    int scale = fb.height >= 1400 ? 2 : 1;
    int lh = 16 * scale + 2;
    int x = 24, y = 20;
    rect(fb, 0, 0, (int)fb.width, (int)fb.height, c.bg);
    int rows = ((int)fb.height - 2 * y) / lh - 1;
    int maxc = ((int)fb.width - 2 * x) / (8 * scale);
    int first = n > rows ? n - rows : 0;
    uint32_t dim = mix(c.bg, c.fg, 215);
    for (int i = first; i < n; i++) {
        const char* l = lines[i] ? lines[i] : "";
        text(c, x, y, l, scale, dim, maxc);
        y += lh;
    }
    text(c, x, y, "> ", scale, c.fg);
    int il = 0; while (input && input[il]) il++;
    int show = il > maxc - 4 ? il - (maxc - 4) : 0;
    text(c, x + 16 * scale, y, input ? input + show : "", scale, c.fg);
    rect(fb, x + 16 * scale + (il - show) * 8 * scale, y + 2, 2 * scale, 14 * scale, c.fg);
    __asm__ __volatile__("sfence; mfence" ::: "memory");
}

__attribute__((force_align_arg_pointer))
void DrawMenu(const Fb& fb, const char* title, const char* subtitle,
              const MenuItem* items, int n, int sel, const char* hint) {
    if (!fb.addr || !fb.width || !fb.height) return;
    Ctx c;
    c.fb = &fb;
    c.bg = 0xFF16181Du;
    c.fg = 0xFFFFFFFFu;
    Geo g = geo(fb);
    rect(fb, 0, 0, (int)fb.width, (int)fb.height, c.bg);
    int unit = g.unit;
    int left = (int)fb.width / 6, w = (int)fb.width - 2 * left;
    int y = (int)fb.height / 10;
    if (title) { text(c, left, y, title, g.head > 2 ? g.head - 1 : 2, c.fg); y += 16 * (g.head > 2 ? g.head - 1 : 2) + 10 * unit; }
    if (subtitle) y = wrap(c, left, y, subtitle, unit, mix(c.bg, c.fg, 170), w, 16 * unit + 4 * unit);
    y += 12 * unit;
    int sub_scale = unit > 1 ? unit - 1 : 1;
    int rh = 16 * unit + 16 * sub_scale + 18 * unit / 2 + 6;
    int avail = (int)fb.height - y - 40 * unit;
    int per = rh + 6 * unit;
    int first = 0;
    if (per > 0 && n * per > avail) {
        int vis = avail / per;
        if (vis < 1) vis = 1;
        first = sel - vis / 2;
        if (first < 0) first = 0;
        if (first > n - vis) first = n - vis;
    }
    for (int i = first; i < n; i++) {
        if (y + rh > (int)fb.height - 30 * unit) break;
        bool on = i == sel;
        uint32_t row_bg = on ? 0xFF2E5BDAu : mix(c.bg, c.fg, 16);
        rrect(c, left, y, w, rh, 12.0f * unit / 2 + 4, row_bg, true);
        Ctx rc = c; rc.bg = row_bg;
        text(rc, left + 16 * unit, y + 8 * unit / 2 + 4, items[i].label ? items[i].label : "", unit, c.fg);
        if (items[i].sub) text(rc, left + 16 * unit, y + 8 * unit / 2 + 6 + 16 * unit, items[i].sub, sub_scale,
                               on ? mix(row_bg, c.fg, 215) : mix(c.bg, c.fg, 150), (w - 32 * unit) / (8 * sub_scale));
        y += per;
    }
    if (hint) text(c, left, (int)fb.height - 26 * unit, hint, sub_scale, mix(c.bg, c.fg, 130));
    __asm__ __volatile__("sfence; mfence" ::: "memory");
}

void FormatStopCode(char* out, const char* area, uint32_t number) {
    static const char* hex = "0123456789ABCDEF";
    int p = 0;
    out[p++] = 'K'; out[p++] = '-';
    for (int i = 0; area && area[i] && i < 4; i++) out[p++] = area[i];
    out[p++] = '-';
    for (int i = 3; i >= 0; i--) out[p++] = hex[(number >> (i * 4)) & 0xF];
    out[p] = 0;
}

void PanicStopCode(uint32_t sc, char* out) {
    // panic.h codes: < 0x20 mirror the cpu vector; 0x0001xxxx subsystem.
    if (sc < 0x20) { FormatStopCode(out, "KRN", sc); return; }
    switch (sc) {
        case 0x00010001: FormatStopCode(out, "MEM", 0x0101); return;   // heap corruption
        case 0x00010005: FormatStopCode(out, "MEM", 0x0105); return;   // out of memory
        case 0x0001000A: FormatStopCode(out, "MEM", 0x010A); return;   // vmm fault
        case 0x0001000B: FormatStopCode(out, "MEM", 0x010B); return;   // kmemx crc
        case 0x00010008: FormatStopCode(out, "SCH", 0x0108); return;   // scheduler
        case 0x00010006: FormatStopCode(out, "DRV", 0x0106); return;   // driver fault
        default: break;
    }
    if ((sc & 0xFFFF0000u) == 0x00010000u) { FormatStopCode(out, "KRN", 0x0100 | (sc & 0xFF)); return; }
    if ((sc & 0xFFFF0000u) == 0xDEAD0000u) { FormatStopCode(out, "KRN", 0x0200 | (sc & 0xFF)); return; }
    FormatStopCode(out, "KRN", 0x0FFF);
}

}  // namespace KScreen

// end of file.

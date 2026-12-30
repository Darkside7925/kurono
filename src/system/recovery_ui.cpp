// recovery_ui: the full-screen Kurono Recovery pages (see recovery_ui.h).
#include "recovery_ui.h"
#include "../ui/vga_font.h"

namespace RUi {
namespace {

constexpr uint32_t C_BG = 0x0B0F16, C_PANEL = 0x151B26, C_SEL = 0x1D3557, C_ACCENT = 0x5AA2FF;
constexpr uint32_t C_TEXT = 0xE6EAF0, C_DIM = 0x8A94A6, C_OK = 0x5BD18B, C_WARN = 0xF2B84B, C_ERR = 0xEF6A6A;

KScreen::Fb g_fb;
int g_s = 1;          // integer scale of the 8x16 font
int g_x0 = 0, g_cw = 0, g_cols = 0;
int g_y = 0, g_vis = 0;

inline int imin(int a, int b) { return a < b ? a : b; }
inline int imax(int a, int b) { return a > b ? a : b; }

void px(int x, int y, uint32_t c) {
    if (x < 0 || y < 0 || (uint32_t)x >= g_fb.width || (uint32_t)y >= g_fb.height) return;
    volatile uint8_t* p = (volatile uint8_t*)(uintptr_t)(g_fb.addr + (uint64_t)y * g_fb.pitch + (uint64_t)x * (g_fb.bpp / 8));
    uint8_t r = (uint8_t)(c >> 16), g = (uint8_t)(c >> 8), b = (uint8_t)c;
    if (g_fb.bpp == 32) *(volatile uint32_t*)p = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
    else if (g_fb.bpp == 24) { p[0] = b; p[1] = g; p[2] = r; }
    else *(volatile uint16_t*)p = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

void hline(int x, int y, int w, uint32_t c) {
    if (y < 0 || (uint32_t)y >= g_fb.height) return;
    int x0 = imax(x, 0), x1 = imin(x + w, (int)g_fb.width);
    if (x0 >= x1) return;
    if (g_fb.bpp == 32) {
        volatile uint32_t* row = (volatile uint32_t*)(uintptr_t)(g_fb.addr + (uint64_t)y * g_fb.pitch) + x0;
        uint32_t v = 0xFF000000u | c;
        for (int i = x0; i < x1; i++) *row++ = v;
    } else {
        for (int i = x0; i < x1; i++) px(i, y, c);
    }
}

void rect(int x, int y, int w, int h, uint32_t c) {
    for (int i = 0; i < h; i++) hline(x, y + i, w, c);
}

int isqrt(int v) { int r = 0; while ((r + 1) * (r + 1) <= v) r++; return r; }

// a filled rectangle with rounded corners of radius r
void rrect(int x, int y, int w, int h, int r, uint32_t c) {
    if (r * 2 > h) r = h / 2;
    if (r * 2 > w) r = w / 2;
    for (int i = 0; i < h; i++) {
        int d = i < r ? r - i : (i >= h - r ? i - (h - r) + 1 : 0);
        int inset = d ? r - isqrt(r * r - d * d + r) : 0;
        if (inset < 0) inset = 0;
        hline(x + inset, y + i, w - 2 * inset, c);
    }
}

void glyph(int x, int y, unsigned char ch, int sc, uint32_t col) {
    const unsigned char* g = vga_font_8x16[ch];
    for (int row = 0; row < 16; row++) {
        unsigned char bits = g[row];
        if (!bits) continue;
        int c0 = -1;
        for (int bit = 0; bit <= 8; bit++) {
            bool on = bit < 8 && (bits & (0x80 >> bit));
            if (on && c0 < 0) c0 = bit;
            if (!on && c0 >= 0) { rect(x + c0 * sc, y + row * sc, (bit - c0) * sc, sc, col); c0 = -1; }
        }
    }
}

void text(int x, int y, const char* s, int n, uint32_t col, int sc) {
    for (int i = 0; s[i] && (n < 0 || i < n); i++) {
        int gx = x + i * 8 * sc;
        if (gx >= (int)g_fb.width) break;
        glyph(gx, y, (unsigned char)s[i], sc, col);
    }
}

uint32_t tag_col(uint8_t t) {
    switch (t) {
        case TAG_OK: return C_OK;
        case TAG_DIM: return C_DIM;
        case TAG_WARN: return C_WARN;
        case TAG_ACCENT: return C_ACCENT;
        case TAG_ERR: return C_ERR;
        default: return C_TEXT;
    }
}

int bottom() { return (int)g_fb.height - 44 * g_s; }

}  // namespace

bool Init(const KScreen::Fb& fb) {
    if (fb.bpp != 16 && fb.bpp != 24 && fb.bpp != 32) return false;
    if (!fb.addr || fb.width < 320 || fb.height < 240) return false;
    g_fb = fb;
    g_s = fb.height >= 1000 ? 2 : 1;
    if (fb.height >= 2000) g_s = 3;
    g_cw = imin((int)fb.width - 32 * g_s, 128 * 8 * g_s);
    g_x0 = ((int)fb.width - g_cw) / 2;
    g_cols = (g_cw - 24 * g_s) / (8 * g_s);
    return true;
}

int Cols() { return g_cols; }
int Visible() { return g_vis; }

void Begin(const char* crumb) {
    rect(0, 0, (int)g_fb.width, (int)g_fb.height, C_BG);
    int s = g_s;
    int y = 20 * s;
    text(g_x0, y, "Kurono Recovery", -1, C_TEXT, 2 * s);
    rrect(g_x0, y + 36 * s, 56 * s, 4 * s, 2 * s, C_ACCENT);
    text(g_x0, y + 48 * s, crumb, -1, C_DIM, s);
    g_y = y + 76 * s;
    g_vis = 0;
}

void Para(const char* t) {
    if (!t || !*t) return;
    int s = g_s, maxc = (g_cw / (8 * s));
    int i = 0;
    while (t[i]) {
        int len = 0, ls = -1;
        while (t[i + len] && t[i + len] != '\n' && len < maxc) { if (t[i + len] == ' ') ls = len; len++; }
        int take = len;
        if (t[i + len] && t[i + len] != '\n' && ls > 0) take = ls;
        text(g_x0, g_y, t + i, take, C_DIM, s);
        g_y += 20 * s;
        i += take;
        if (t[i] == '\n') i++;
        while (t[i] == ' ') i++;
    }
    g_y += 8 * s;
}

void List(const Item* it, int n, int sel, int* top) {
    int s = g_s, rh = 40 * s, gap = 4 * s;
    int vis = (bottom() - g_y) / (rh + gap);
    if (vis < 1) vis = 1;
    g_vis = vis;
    if (sel < *top) *top = sel;
    if (sel >= *top + vis) *top = sel - vis + 1;
    if (*top < 0) *top = 0;
    for (int k = 0; k < vis && *top + k < n; k++) {
        int i = *top + k;
        int ry = g_y + k * (rh + gap);
        bool on = i == sel;
        rrect(g_x0, ry, g_cw, rh, 8 * s, on ? C_SEL : C_PANEL);
        if (on) rrect(g_x0 + 4 * s, ry + 8 * s, 3 * s, rh - 16 * s, s, C_ACCENT);
        char num[4]; num[0] = 0;
        int tx = g_x0 + 18 * s;
        if (n <= 10 && i < 10) { num[0] = (char)('0' + (i + 1) % 10); num[1] = 0; text(tx, ry + (it[i].sub ? 4 : 12) * s, num, -1, C_ACCENT, s); tx += 24 * s; }
        text(tx, ry + (it[i].sub ? 4 : 12) * s, it[i].label, -1, C_TEXT, s);
        if (it[i].sub) text(tx, ry + 21 * s, it[i].sub, -1, C_DIM, s);
    }
    if (n > vis) {   // a thin scroll mark at the right edge
        int th = (vis * (vis * (rh + gap))) / n;
        if (th < 12 * s) th = 12 * s;
        int span = vis * (rh + gap) - th;
        int ty = g_y + (n > vis ? (span * *top) / (n - vis) : 0);
        rrect(g_x0 + g_cw + 6 * s, ty, 3 * s, th, s, C_DIM);
    }
}

void Pane(const Line* l, int n, int top) {
    int s = g_s, lh = 18 * s;
    int ph = bottom() - g_y;
    rrect(g_x0, g_y, g_cw, ph, 10 * s, C_PANEL);
    int vis = (ph - 16 * s) / lh;
    if (vis < 1) vis = 1;
    g_vis = vis;
    for (int k = 0; k < vis && top + k < n; k++) {
        const Line& ln = l[top + k];
        text(g_x0 + 12 * s, g_y + 8 * s + k * lh, ln.s, ln.n, tag_col(ln.tag), s);
    }
    if (n > vis) {
        int th = (ph * vis) / n;
        if (th < 12 * s) th = 12 * s;
        int span = ph - 16 * s - th;
        int ty = g_y + 8 * s + (span * top) / (n - vis);
        rrect(g_x0 + g_cw - 8 * s, ty, 4 * s, th, 2 * s, C_ACCENT);
    }
}

void Input(const char* t) {
    int s = g_s, h = 36 * s;
    rrect(g_x0, g_y, g_cw, h, 8 * s, C_PANEL);
    rrect(g_x0, g_y + h - 3 * s, g_cw, 3 * s, s, C_ACCENT);
    text(g_x0 + 14 * s, g_y + 10 * s, t, -1, C_TEXT, s);
    int n = 0; while (t[n]) n++;
    rect(g_x0 + 14 * s + n * 8 * s, g_y + 8 * s, 2 * s, 18 * s, C_ACCENT);
    g_y += h + 8 * s;
}

void Hint(const char* h) {
    text(g_x0, (int)g_fb.height - 30 * g_s, h, -1, C_DIM, g_s);
}

}  // namespace RUi

// end of file.

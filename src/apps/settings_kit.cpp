//  kurono os - settings control kit: theme, anti-aliased clipped primitives,
//  vector icons, time based springs, and the row controls every settings page
//  is built from. one code path lays out, draws, hit-tests and searches, so the
//  hit boxes always match the pixels.
#include "settings_kit.h"
#include "../kui/kui.h"
#include "../kui/field_clip.h"
#if defined(KUI_BACKEND_WAYLAND)
#include "../kui/ring3/kui_rec.h"
#include "../kui/ring3/kui_r3_settings.h"
#endif
#include "../drivers/graphics.h"
#include "../drivers/timer.h"
#include "../ui/font.h"
#include "../kernel/heap.h"
#include "../system/ui_config.h"
#include "../ui/mixer_glyph.h"   // AppVolume row
#if !defined(KUI_BACKEND_WAYLAND)
#include "../ui/theme.h"
#include "../ui/kcast.h"      // password fields are masked when shared
#endif

namespace SKit {

Ctx C;

//  small helpers
static int  k_len(const char* s){ int n = 0; if(s) while(s[n]) n++; return n; }
static int  k_min(int a, int b){ return a < b ? a : b; }
static int  k_max(int a, int b){ return a > b ? a : b; }
static int  k_clamp(int v, int lo, int hi){ return v < lo ? lo : (v > hi ? hi : v); }
static float f_clamp(float v, float lo, float hi){ return v < lo ? lo : (v > hi ? hi : v); }
static float f_abs(float v){ return v < 0 ? -v : v; }
static float f_sqrt(float v){ return v > 0.0f ? __builtin_sqrtf(v) : 0.0f; }
static float f_min(float a, float b){ return a < b ? a : b; }
static float f_max(float a, float b){ return a > b ? a : b; }

static char lower(char c){ return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

bool Match(const char* hay, const char* needle){
    if(!needle || !needle[0]) return true;
    if(!hay) return false;
    for(int i = 0; hay[i]; i++){
        int k = 0;
        while(needle[k] && hay[i + k] && lower(hay[i + k]) == lower(needle[k])) k++;
        if(!needle[k]) return true;
    }
    return false;
}

static inline uint32_t mix(uint32_t a, uint32_t b, int t){
    if(t <= 0) return a | 0xFF000000u;
    if(t >= 255) return b | 0xFF000000u;
    uint32_t t256 = (uint32_t)t + (t >> 7);
    uint32_t rb = (((a & 0xFF00FFu) * (256 - t256) + (b & 0xFF00FFu) * t256) >> 8) & 0xFF00FFu;
    uint32_t g  = (((a & 0x00FF00u) * (256 - t256) + (b & 0x00FF00u) * t256) >> 8) & 0x00FF00u;
    return 0xFF000000u | rb | g;
}
static int luma(uint32_t c){
    return (int)((((c >> 16) & 0xFF) * 299 + ((c >> 8) & 0xFF) * 587 + (c & 0xFF) * 114) / 1000);
}

uint32_t Fade(uint32_t c){
    if(C.alpha >= 255) return c;
    return mix(C.under, c, C.alpha);
}

//  theme
static SettingsUI::Theme g_theme;
static const SettingsUI::Theme kDark = {
    0xFF17181A, 0xFF1D1E21, 0xFF212327, 0xFF2D2F34, 0xFF2D2F34, 0xFF232529, 0xFF303338,
    0xFFF1F1F2, 0xFFA3A6AD, 0xFF71757D,
    0xFF3B3E44, 0xFFFFFFFF, 0xFF2A2D31, 0xFF3E4147,
    0, 0, 0,
    0xFFFF6A61, 0xFF3CCB5F, 0xFFFFB340, 0, true
};
static const SettingsUI::Theme kLight = {
    0xFFFCFCFC, 0xFFF1F2F3, 0xFFFFFFFF, 0xFFE2E3E6, 0xFFE2E3E6, 0xFFF0F1F3, 0xFFE4E6E9,
    0xFF17181A, 0xFF5F636A, 0xFF8D9198,
    0xFFD5D7DB, 0xFFFFFFFF, 0xFFECEDEF, 0xFFCFD2D6,
    0, 0, 0,
    0xFFD0342C, 0xFF23863F, 0xFFB45F06, 0, false
};
static bool g_theme_anim = false;
static void look_update(bool themed);
extern bool g_modern;

void ThemeUpdate(){
    const char* ap = UIConfig::Str("ui.appearance", "dark");
    bool light = ap && (ap[0] == 'l' || ap[0] == 'L');
    float t = SettingsUI::Spring(0x7E3E0001u, light ? 1.0f : 0.0f, 2);
    int q = (int)(f_clamp(t, 0.0f, 1.0f) * 255.0f + 0.5f);
    g_theme_anim = (q != (light ? 255 : 0));
    const uint32_t* a = (const uint32_t*)&kDark;
    const uint32_t* b = (const uint32_t*)&kLight;
    uint32_t* o = (uint32_t*)&g_theme;
    int nc = (int)((sizeof(SettingsUI::Theme) - sizeof(bool)) / sizeof(uint32_t));
    for(int i = 0; i < nc; i++) o[i] = mix(a[i], b[i], q);
    g_theme.dark = q < 128;
    uint32_t acc = UIConfig::Color("theme.accent", 0xFF0A84FF) | 0xFF000000u;
    g_theme.accent = acc;
    g_theme.on_accent = luma(acc) > 186 ? 0xFF1C1C1E : 0xFFFFFFFF;
    g_theme.accent_soft = mix(g_theme.sidebar, acc, g_theme.dark ? 70 : 46);
    g_theme.focus = acc;
    look_update(kui::Themed(kui::CurrentTheme()));
    g_modern = kui::CurrentTheme().style == kui::Style::Modern;
    if (const kui::Theme& kt = kui::CurrentTheme(); kui::Themed(kt)) {
        const kui::AppColors& a = kt.app;
        g_theme = { a.win, a.win2, a.card, a.line, a.line, a.hover, a.sel, a.text, a.text2, a.text2,
                    mix(a.card, a.text, 70), kt.pal.dark ? a.text : 0xFFFFFFFF, mix(a.card, a.text, 10), mix(a.win, a.text, 90),
                    a.accent, a.accent_ink, a.sel, a.danger, a.ok, a.focus, a.focus, kt.pal.dark };
        g_theme_anim = false;
        acc = a.accent;
    }
}
bool ThemeAnimating(){ return g_theme_anim; }

//  clip + raw pixel access
struct ClipR { int x0, y0, x1, y1; };
static ClipR g_clip = {0, 0, 0, 0};
static ClipR g_clip_stack[16];
static int   g_clip_sp = 0;

void ResetClip(int x, int y, int w, int h){
    g_clip.x0 = x; g_clip.y0 = y; g_clip.x1 = x + w; g_clip.y1 = y + h;
    g_clip_sp = 0;
}
void PushClip(int x, int y, int w, int h){
    if(g_clip_sp < 16) g_clip_stack[g_clip_sp++] = g_clip;
    ClipR n = { x, y, x + w, y + h };
    if(n.x0 < g_clip.x0) n.x0 = g_clip.x0;
    if(n.y0 < g_clip.y0) n.y0 = g_clip.y0;
    if(n.x1 > g_clip.x1) n.x1 = g_clip.x1;
    if(n.y1 > g_clip.y1) n.y1 = g_clip.y1;
    if(n.x1 < n.x0) n.x1 = n.x0;
    if(n.y1 < n.y0) n.y1 = n.y0;
    g_clip = n;
#if defined(KUI_BACKEND_WAYLAND)
    Graphics::PushClipRect(x, y, w, h);          // it cuts by itself, and the recorder wants the rect that scrolls
#else
    Graphics::PushClipRect(n.x0, n.y0, n.x1 - n.x0, n.y1 - n.y0);
#endif
}
void PopClip(){
    if(g_clip_sp > 0) g_clip = g_clip_stack[--g_clip_sp];
    Graphics::PopClipRect();
}

#if defined(KUI_BACKEND_WAYLAND)
static bool paint_target(uint32_t*& buf, int& pitch);
#endif
static bool target(uint32_t*& buf, int& pitch){
#if defined(KUI_BACKEND_WAYLAND)
    if(paint_target(buf, pitch)) return true;
#endif
    if(Graphics::GetBpp() != 32 || !Graphics::GetBuffer()) return false;
    buf = (uint32_t*)Graphics::GetBuffer();
    pitch = (int)(Graphics::GetPitch() / 4);
    return true;
}
#if defined(KUI_BACKEND_WAYLAND)
// painting from the list (kui_rec.h): the target brings pixels and clip
static kui::raster::Target* g_paint = nullptr;
struct PaintOn { int a; PaintOn(kui::raster::Target& t){ g_paint = &t; a = C.alpha; C.alpha = 255; } ~PaintOn(){ g_paint = nullptr; C.alpha = a; } };
#endif
static ClipR eff_clip(){
#if defined(KUI_BACKEND_WAYLAND)
    if(g_paint) return ClipR{ g_paint->x0, g_paint->y0, g_paint->x1, g_paint->y1 };
#endif
    ClipR c = g_clip;
    // the screen, or the damage scissor while a compositor pass runs
    int bx0, by0, sw, sh;
    Graphics::ScissorBounds(bx0, by0, sw, sh);
    if(c.x0 < bx0) c.x0 = bx0;
    if(c.y0 < by0) c.y0 = by0;
    if(c.x1 > sw) c.x1 = sw;
    if(c.y1 > sh) c.y1 = sh;
    return c;
}
#if defined(KUI_BACKEND_WAYLAND)
static bool paint_target(uint32_t*& buf, int& pitch){ if(!g_paint) return false; buf = g_paint->px; pitch = g_paint->pitch; return true; }
#endif
static inline uint32_t blend(uint32_t src, uint32_t dst, int a256){
    if(a256 >= 256) return src | 0xFF000000u;
    uint32_t rb = (((src & 0xFF00FFu) * a256 + (dst & 0xFF00FFu) * (256 - a256)) >> 8) & 0xFF00FFu;
    uint32_t g  = (((src & 0x00FF00u) * a256 + (dst & 0x00FF00u) * (256 - a256)) >> 8) & 0x00FF00u;
    return 0xFF000000u | rb | g;
}

// rounded corner coverage masks (4x4 supersampled, cached per radius)
static const int MASK_MAX = 48;
static uint8_t* g_mask[MASK_MAX + 1];
static const uint8_t* corner_mask(int r){
    if(r <= 0 || r > MASK_MAX) return nullptr;
    if(g_mask[r]) return g_mask[r];
    uint8_t* m = (uint8_t*)KernelHeap::Alloc((size_t)r * r);
    if(!m) return nullptr;
    float r2 = (float)r * r;
    for(int j = 0; j < r; j++)
        for(int i = 0; i < r; i++){
            int n = 0;
            for(int b = 0; b < 4; b++){
                float dy = j + (b + 0.5f) * 0.25f - r;
                for(int a = 0; a < 4; a++){
                    float dx = i + (a + 0.5f) * 0.25f - r;
                    if(dx * dx + dy * dy <= r2) n++;
                }
            }
            m[j * r + i] = (uint8_t)n;
        }
    g_mask[r] = m;
    return m;
}
static int corner_cov(int i, int j, int r){
    if(r <= 0) return 16;
    if(i < 0 || j < 0) return 0;
    if(i >= r || j >= r) return 16;
    if(const uint8_t* m = corner_mask(r)) return m[j * r + i];
    return 16;
}

static void fill_round(int x, int y, int w, int h, int r, uint32_t c, int alpha){
    if(w <= 0 || h <= 0) return;
    // a solid shape on a page that is fading in stays solid and comes out of the page's colour: an outline is a
    // fill with a second fill on it, and half clear the first one shone through as grey
    if(alpha >= 255 && C.alpha > 0 && C.alpha < 255){ c = mix(g_theme.bg, c, C.alpha); }
    else alpha = alpha * C.alpha / 255;
    if(alpha <= 0) return;
#if defined(KUI_BACKEND_WAYLAND)
    if(kui::rec::On()){
        const int i[] = { x, y, w, h, r, (int)c, alpha };
        kui::rec::Custom([](kui::raster::Target& t, const int* i, const float*, const void*){ PaintOn on(t); fill_round(i[0], i[1], i[2], i[3], i[4], (uint32_t)i[5], i[6]); },
                         kui::rec::Box{ x, y, x + w, y + h }, i, 7, 2, nullptr, 0, 0, nullptr, 0, r <= 0 && alpha >= 255);
        return;
    }
#endif
    uint32_t* buf; int pitch;
    if(!target(buf, pitch)) return;
    ClipR cl = eff_clip();
    if(r * 2 > w) r = w / 2;
    if(r * 2 > h) r = h / 2;
    if(r < 0) r = 0;
    if(r > MASK_MAX) r = MASK_MAX;
    int a256 = alpha >= 255 ? 256 : alpha;
    int jy0 = k_max(0, cl.y0 - y), jy1 = k_min(h, cl.y1 - y);
    for(int j = jy0; j < jy1; j++){
        int py = y + j;
        uint32_t* row = buf + (size_t)py * pitch;
        bool band = (j < r) || (j >= h - r);
        int x0 = x, x1 = x + w;
        if(band){
            int cj = j < r ? j : h - 1 - j;
            for(int i = 0; i < r; i++){
                int cv = corner_cov(i, cj, r);
                if(!cv) continue;
                int a = (a256 * cv) >> 4;
                int px = x + i;
                if(px >= cl.x0 && px < cl.x1) row[px] = blend(c, row[px], a);
                px = x + w - 1 - i;
                if(px >= cl.x0 && px < cl.x1) row[px] = blend(c, row[px], a);
            }
            x0 = x + r; x1 = x + w - r;
        }
        if(x0 < cl.x0) x0 = cl.x0;
        if(x1 > cl.x1) x1 = cl.x1;
        if(a256 >= 256){ uint32_t cc = c | 0xFF000000u; for(int px = x0; px < x1; px++) row[px] = cc; }
        else for(int px = x0; px < x1; px++) row[px] = blend(c, row[px], a256);
    }
}

static void stroke_round(int x, int y, int w, int h, int r, uint32_t c, int alpha){
    if(w <= 2 || h <= 2) return;
    alpha = alpha * C.alpha / 255;
    if(alpha <= 0) return;
#if defined(KUI_BACKEND_WAYLAND)
    if(kui::rec::On()){
        const int i[] = { x, y, w, h, r, (int)c, alpha };
        kui::rec::Custom([](kui::raster::Target& t, const int* i, const float*, const void*){ PaintOn on(t); stroke_round(i[0], i[1], i[2], i[3], i[4], (uint32_t)i[5], i[6]); },
                         kui::rec::Box{ x, y, x + w, y + h }, i, 7, 2, nullptr, 0, 0, nullptr, 0);
        return;
    }
#endif
    uint32_t* buf; int pitch;
    if(!target(buf, pitch)) return;
    ClipR cl = eff_clip();
    if(r * 2 > w) r = w / 2;
    if(r * 2 > h) r = h / 2;
    if(r > MASK_MAX) r = MASK_MAX;
    int a256 = alpha >= 255 ? 256 : alpha;
    auto put = [&](int px, int py, int a){
        if(px < cl.x0 || px >= cl.x1 || py < cl.y0 || py >= cl.y1 || a <= 0) return;
        uint32_t* d = buf + (size_t)py * pitch + px;
        *d = blend(c, *d, a);
    };
    for(int px = x + r; px < x + w - r; px++){ put(px, y, a256); put(px, y + h - 1, a256); }
    for(int py = y + r; py < y + h - r; py++){ put(x, py, a256); put(x + w - 1, py, a256); }
    for(int j = 0; j < r; j++)
        for(int i = 0; i < r; i++){
            int outer = corner_cov(i, j, r);
            int inner = (r > 1) ? ((i >= 1 && j >= 1) ? corner_cov(i - 1, j - 1, r - 1) : 0) : 0;
            int ring = outer - inner;
            if(ring <= 0) continue;
            int a = (a256 * ring) >> 4;
            put(x + i, y + j, a); put(x + w - 1 - i, y + j, a);
            put(x + i, y + h - 1 - j, a); put(x + w - 1 - i, y + h - 1 - j, a);
        }
}

// paint `c` over the outside of a rounded rect's corners, so a square picture
// drawn into (x,y,w,h) ends up with rounded corners on a known background.
static void mask_corners(int x, int y, int w, int h, int r, uint32_t c){
#if defined(KUI_BACKEND_WAYLAND)
    if(kui::rec::On()){
        const int i[] = { x, y, w, h, r, (int)c };
        kui::rec::Custom([](kui::raster::Target& t, const int* i, const float*, const void*){ PaintOn on(t); mask_corners(i[0], i[1], i[2], i[3], i[4], (uint32_t)i[5]); },
                         kui::rec::Box{ x, y, x + w, y + h }, i, 6, 2, nullptr, 0, 0, nullptr, 0);
        return;
    }
#endif
    uint32_t* buf; int pitch;
    if(!target(buf, pitch)) return;
    ClipR cl = eff_clip();
    if(r > MASK_MAX) r = MASK_MAX;
    for(int j = 0; j < r; j++)
        for(int i = 0; i < r; i++){
            int cv = corner_cov(i, j, r);
            if(cv >= 16) continue;
            int a = ((16 - cv) * 256) >> 4;
            int xs[2] = { x + i, x + w - 1 - i }, ys[2] = { y + j, y + h - 1 - j };
            for(int u = 0; u < 2; u++) for(int v = 0; v < 2; v++){
                int px = xs[u], py = ys[v];
                if(px < cl.x0 || px >= cl.x1 || py < cl.y0 || py >= cl.y1) continue;
                uint32_t* d = buf + (size_t)py * pitch + px;
                *d = blend(c, *d, a);
            }
        }
}

static void disc(float cx, float cy, float rad, uint32_t c, int alpha){
    alpha = alpha * C.alpha / 255;
    if(alpha <= 0 || rad <= 0) return;
#if defined(KUI_BACKEND_WAYLAND)
    if(kui::rec::On()){
        const int i[] = { (int)c, alpha }; const float f[] = { cx, cy, rad };
        kui::rec::Custom([](kui::raster::Target& t, const int* i, const float* f, const void*){ PaintOn on(t); disc(f[0], f[1], f[2], (uint32_t)i[0], i[1]); },
                         kui::rec::Box{ (int)(cx - rad) - 2, (int)(cy - rad) - 2, (int)(cx + rad) + 3, (int)(cy + rad) + 3 }, i, 2, 0, f, 3, 2, nullptr, 0);
        return;
    }
#endif
    uint32_t* buf; int pitch;
    if(!target(buf, pitch)) return;
    ClipR cl = eff_clip();
    int x0 = k_max(cl.x0, (int)(cx - rad - 1)), x1 = k_min(cl.x1, (int)(cx + rad + 2));
    int y0 = k_max(cl.y0, (int)(cy - rad - 1)), y1 = k_min(cl.y1, (int)(cy + rad + 2));
    float inner = rad - 0.75f; float inner2 = inner > 0 ? inner * inner : 0;
    for(int py = y0; py < y1; py++){
        uint32_t* row = buf + (size_t)py * pitch;
        float dy = (float)py + 0.5f - cy;
        for(int px = x0; px < x1; px++){
            float dx = (float)px + 0.5f - cx;
            float d2 = dx * dx + dy * dy;
            float cov;
            if(d2 <= inner2) cov = 1.0f;
            else { cov = rad - f_sqrt(d2) + 0.5f; if(cov <= 0) continue; if(cov > 1) cov = 1; }
            int a = (int)(cov * alpha + 0.5f);
            row[px] = blend(c, row[px], a >= 255 ? 256 : a);
        }
    }
}

void Shadow(int x, int y, int w, int h, int r, int spread, int dy, int alpha){
    if(spread <= 0 || alpha <= 0) return;
    for(int k = spread; k >= 1; k--){
        int a = alpha * (spread - k + 1) * (spread - k + 1) / (spread * spread * 2);
        if(a < 1) continue;
        stroke_round(x - k, y - k + dy, w + 2 * k, h + 2 * k, r + k, 0xFF000000u, a);
    }
}

//  vector icons: signed distance shapes on a 24 unit grid, cached as alpha
//  masks per (icon, size).
static float sd_seg(float px, float py, float ax, float ay, float bx, float by, float hw){
    float pax = px - ax, pay = py - ay, bax = bx - ax, bay = by - ay;
    float d = bax * bax + bay * bay;
    float h = d > 0 ? f_clamp((pax * bax + pay * bay) / d, 0.0f, 1.0f) : 0.0f;
    float dx = pax - bax * h, dy = pay - bay * h;
    return f_sqrt(dx * dx + dy * dy) - hw;
}
static float sd_disc(float px, float py, float cx, float cy, float r){
    float dx = px - cx, dy = py - cy; return f_sqrt(dx * dx + dy * dy) - r;
}
static float sd_ring(float px, float py, float cx, float cy, float r, float hw){
    return f_abs(sd_disc(px, py, cx, cy, r)) - hw;
}
static float sd_box(float px, float py, float cx, float cy, float hx, float hy, float r){
    float qx = f_abs(px - cx) - hx + r, qy = f_abs(py - cy) - hy + r;
    float ox = f_max(qx, 0.0f), oy = f_max(qy, 0.0f);
    return f_sqrt(ox * ox + oy * oy) + f_min(f_max(qx, qy), 0.0f) - r;
}
static float sd_box_stroke(float px, float py, float cx, float cy, float hx, float hy, float r, float hw){
    return f_abs(sd_box(px, py, cx, cy, hx, hy, r)) - hw;
}
// upward cone of 45 degrees half angle with apex at (cx,cy)
static float sd_cone_up(float px, float py, float cx, float cy){
    float x = px - cx, y = py - cy;
    return f_max((x + y) * 0.7071f, (-x + y) * 0.7071f);
}
static float sd_cone_right(float px, float py, float cx, float cy){
    float x = px - cx, y = py - cy;
    return (f_abs(y) - x) * 0.7071f;
}

static const float kCos8[8] = { 1.0f, 0.7071f, 0.0f, -0.7071f, -1.0f, -0.7071f, 0.0f, 0.7071f };
static const float kSin8[8] = { 0.0f, 0.7071f, 1.0f, 0.7071f, 0.0f, -0.7071f, -1.0f, -0.7071f };

static float icon_sd(int id, float x, float y){
    const float S = 1.1f;   // stroke half width
    switch(id){
    case IC_NETWORK: case IC_WIFI_SMALL: {
        float d = sd_disc(x, y, 12, 18.6f, 1.9f);
        d = f_min(d, f_max(sd_ring(x, y, 12, 19.0f, 6.6f, S), sd_cone_up(x, y, 12, 19.0f)));
        d = f_min(d, f_max(sd_ring(x, y, 12, 19.0f, 11.4f, S), sd_cone_up(x, y, 12, 19.0f)));
        return d;
    }
    case IC_DISPLAY: {
        float d = sd_box_stroke(x, y, 12, 10.5f, 9.0f, 6.5f, 2.0f, S);
        d = f_min(d, sd_seg(x, y, 12, 17.5f, 12, 20.0f, S));
        d = f_min(d, sd_seg(x, y, 8, 20.6f, 16, 20.6f, S));
        return d;
    }
    case IC_SOUND: {
        float body = sd_box(x, y, 5.6f, 12, 2.1f, 3.2f, 0.8f);
        float cone = f_max(f_max(7.0f - x, x - 12.0f), (f_abs(y - 12) - 3.0f - (x - 7.0f)) * 0.7071f);
        float d = f_min(body, cone);
        d = f_min(d, f_max(sd_ring(x, y, 12.5f, 12, 4.2f, S), sd_cone_right(x, y, 12.5f, 12)));
        d = f_min(d, f_max(sd_ring(x, y, 12.5f, 12, 8.2f, S), sd_cone_right(x, y, 12.5f, 12)));
        return d;
    }
    case IC_POWER: {
        float d = sd_box_stroke(x, y, 11, 12, 7.6f, 4.6f, 1.8f, S);
        d = f_min(d, sd_box(x, y, 20.3f, 12, 1.0f, 2.0f, 0.6f));
        d = f_min(d, sd_box(x, y, 8.2f, 12, 3.4f, 2.0f, 0.6f));
        return d;
    }
    case IC_APPEARANCE: {
        float d = sd_ring(x, y, 12, 12, 8.4f, S);
        d = f_min(d, f_max(sd_disc(x, y, 12, 12, 8.4f), x - 12.0f));
        return d;
    }
    case IC_A11Y: {
        float d = sd_disc(x, y, 12, 5.4f, 2.1f);
        d = f_min(d, sd_seg(x, y, 5.5f, 9.6f, 18.5f, 9.6f, S));
        d = f_min(d, sd_seg(x, y, 12, 9.6f, 12, 14.6f, 1.3f));
        d = f_min(d, sd_seg(x, y, 12, 14.6f, 8.6f, 20.6f, S));
        d = f_min(d, sd_seg(x, y, 12, 14.6f, 15.4f, 20.6f, S));
        return d;
    }
    case IC_SECURITY: case IC_LOCK: {
        float bodyd = sd_box(x, y, 12, 15.2f, 6.6f, 5.0f, 1.6f);
        float hole = f_min(sd_disc(x, y, 12, 14.4f, 1.4f), sd_seg(x, y, 12, 14.4f, 12, 17.2f, 0.65f));
        float d = f_max(bodyd, -hole);
        float sh = f_max(sd_ring(x, y, 12, 8.6f, 4.0f, S), y - 8.6f);
        sh = f_min(sh, sd_seg(x, y, 8.0f, 8.6f, 8.0f, 10.6f, S));
        sh = f_min(sh, sd_seg(x, y, 16.0f, 8.6f, 16.0f, 10.6f, S));
        return f_min(d, sh);
    }
    case IC_STORAGE: {
        float d = sd_box_stroke(x, y, 12, 12, 8.6f, 6.2f, 2.0f, S);
        d = f_min(d, sd_seg(x, y, 4.0f, 13.6f, 20.0f, 13.6f, 0.9f));
        d = f_min(d, sd_disc(x, y, 16.2f, 15.9f, 1.15f));
        return d;
    }
    case IC_DEVICES: {
        float d = sd_box_stroke(x, y, 12, 12, 5.6f, 5.6f, 1.3f, S);
        d = f_min(d, sd_box(x, y, 12, 12, 2.2f, 2.2f, 0.5f));
        for(int k = 0; k < 2; k++){
            float o = k ? 14.4f : 9.6f;
            d = f_min(d, sd_seg(x, y, o, 3.4f, o, 6.0f, 0.9f));
            d = f_min(d, sd_seg(x, y, o, 18.0f, o, 20.6f, 0.9f));
            d = f_min(d, sd_seg(x, y, 3.4f, o, 6.0f, o, 0.9f));
            d = f_min(d, sd_seg(x, y, 18.0f, o, 20.6f, o, 0.9f));
        }
        return d;
    }
    case IC_SYSTEM: {
        float d = sd_disc(x, y, 12, 12, 6.6f);
        for(int k = 0; k < 8; k++){
            float dx = x - 12, dy = y - 12;
            float u = dx * kCos8[k] + dy * kSin8[k];
            float v = -dx * kSin8[k] + dy * kCos8[k];
            d = f_min(d, sd_box(u, v, 7.9f, 0, 1.9f, 1.55f, 0.55f));
        }
        d = f_max(d, -sd_disc(x, y, 12, 12, 2.7f));
        return d;
    }
    case IC_GLOBE: {
        // a ring, the equator and one meridian (a squeezed ring).
        float d = sd_ring(x, y, 12, 12, 8.6f, S);
        d = f_min(d, sd_seg(x, y, 3.6f, 12, 20.4f, 12, S * 0.9f));
        d = f_min(d, sd_ring(12 + (x - 12) * 2.2f, y, 12, 12, 8.6f, S * 2.0f) / 2.2f);
        return d;
    }
    case IC_ABOUT: {
        float d = sd_ring(x, y, 12, 12, 8.6f, S);
        d = f_min(d, sd_disc(x, y, 12, 7.9f, 1.25f));
        d = f_min(d, sd_seg(x, y, 12, 11.0f, 12, 16.6f, 1.15f));
        return d;
    }
    case IC_SEARCH: {
        float d = sd_ring(x, y, 10.4f, 10.4f, 5.6f, 1.25f);
        d = f_min(d, sd_seg(x, y, 14.6f, 14.6f, 19.4f, 19.4f, 1.45f));
        return d;
    }
    case IC_CHEV_R:
        return f_min(sd_seg(x, y, 9.6f, 6.4f, 15.0f, 12.0f, 1.25f), sd_seg(x, y, 15.0f, 12.0f, 9.6f, 17.6f, 1.25f));
    case IC_CHEV_L:
        return f_min(sd_seg(x, y, 14.4f, 6.4f, 9.0f, 12.0f, 1.25f), sd_seg(x, y, 9.0f, 12.0f, 14.4f, 17.6f, 1.25f));
    case IC_CHEV_UD: {
        float d = f_min(sd_seg(x, y, 8.4f, 9.6f, 12, 6.2f, 1.15f), sd_seg(x, y, 12, 6.2f, 15.6f, 9.6f, 1.15f));
        d = f_min(d, f_min(sd_seg(x, y, 8.4f, 14.4f, 12, 17.8f, 1.15f), sd_seg(x, y, 12, 17.8f, 15.6f, 14.4f, 1.15f)));
        return d;
    }
    case IC_CHECK:
        return f_min(sd_seg(x, y, 5.8f, 12.6f, 9.9f, 16.6f, 1.5f), sd_seg(x, y, 9.9f, 16.6f, 18.2f, 7.8f, 1.5f));
    case IC_CLEAR: {
        float cross = f_min(sd_seg(x, y, 9, 9, 15, 15, 1.0f), sd_seg(x, y, 15, 9, 9, 15, 1.0f));
        return f_max(sd_disc(x, y, 12, 12, 8.2f), -cross);
    }
    case IC_ETHERNET: {
        float d = sd_box_stroke(x, y, 12, 5.8f, 3.4f, 2.6f, 0.8f, 1.0f);
        d = f_min(d, sd_seg(x, y, 12, 8.4f, 12, 12, 1.0f));
        d = f_min(d, sd_seg(x, y, 5, 12, 19, 12, 1.0f));
        d = f_min(d, sd_seg(x, y, 5, 12, 5, 15, 1.0f));
        d = f_min(d, sd_seg(x, y, 19, 12, 19, 15, 1.0f));
        d = f_min(d, sd_box_stroke(x, y, 5, 17.8f, 3.0f, 2.6f, 0.8f, 1.0f));
        d = f_min(d, sd_box_stroke(x, y, 19, 17.8f, 3.0f, 2.6f, 0.8f, 1.0f));
        return d;
    }
    case IC_LINUX: {
        // a console window with a prompt: the linux vm
        float d = sd_box_stroke(x, y, 12, 12, 8.6f, 7.0f, 2.0f, S);
        d = f_min(d, sd_seg(x, y, 7.6f, 9.4f, 10.6f, 12.0f, S));
        d = f_min(d, sd_seg(x, y, 10.6f, 12.0f, 7.6f, 14.6f, S));
        d = f_min(d, sd_seg(x, y, 12.4f, 15.0f, 16.4f, 15.0f, S));
        return d;
    }
    case IC_USER: {
        float d = sd_disc(x, y, 12, 8.4f, 3.7f);
        d = f_min(d, f_max(sd_disc(x, y, 12, 21.6f, 7.6f), y - 19.6f));
        return d;
    }
    case IC_KEYBOARD: {
        // a keyboard: the outline, two rows of keys and a space bar
        float d = sd_box_stroke(x, y, 12, 12.5f, 9.6f, 6.6f, 2.0f, S);
        for(int row = 0; row < 2; row++){
            float ky = 9.2f + (float)row * 3.0f;
            for(int i = 0; i < 5; i++)
                d = f_min(d, sd_disc(x, y, 6.2f + (float)i * 2.9f, ky, 0.85f));
        }
        d = f_min(d, sd_disc(x, y, 6.2f, 15.2f, 0.85f));
        d = f_min(d, sd_disc(x, y, 9.1f, 15.2f, 0.85f));
        d = f_min(d, sd_box(x, y, 14.9f, 15.2f, 3.1f, 0.6f, 0.5f));
        return d;
    }
    case IC_BELL: {
        float d = f_max(sd_box_stroke(x, y, 12, 12.0f, 5.2f, 7.6f, 5.0f, S), y - 16.6f);
        d = f_min(d, sd_seg(x, y, 4.6f, 17.0f, 19.4f, 17.0f, S));
        return f_min(d, sd_seg(x, y, 10.6f, 20.4f, 13.4f, 20.4f, S));
    }
    case IC_BLUETOOTH: {
        float d = sd_seg(x, y, 12, 3.4f, 12, 20.6f, S);
        d = f_min(d, f_min(sd_seg(x, y, 12, 3.4f, 17, 8.0f, S), sd_seg(x, y, 17, 8.0f, 7, 16.4f, S)));
        return f_min(d, f_min(sd_seg(x, y, 12, 20.6f, 17, 16.0f, S), sd_seg(x, y, 17, 16.0f, 7, 7.6f, S)));
    }
    case IC_PRINTER: {
        float d = sd_box_stroke(x, y, 12, 12.6f, 8.6f, 4.4f, 1.6f, S);
        d = f_min(d, f_min(sd_seg(x, y, 7.4f, 7.8f, 7.4f, 4.0f, S), f_min(sd_seg(x, y, 7.4f, 4.0f, 16.6f, 4.0f, S), sd_seg(x, y, 16.6f, 4.0f, 16.6f, 7.8f, S))));
        float hole = sd_box(x, y, 12, 17.6f, 5.6f, 3.6f, 0.4f);
        d = f_max(d, -hole);
        return f_min(d, sd_box_stroke(x, y, 12, 17.4f, 4.6f, 3.0f, 0.6f, S));
    }
    case IC_TOUCHPAD: {
        float d = sd_box_stroke(x, y, 12, 12, 8.8f, 7.4f, 2.2f, S);
        d = f_min(d, sd_seg(x, y, 3.6f, 15.0f, 20.4f, 15.0f, 0.9f));
        return f_min(d, sd_seg(x, y, 12, 15.2f, 12, 19.0f, 0.9f));
    }
    case IC_WINDOWS: {
        float back = f_max(sd_box_stroke(x, y, 9.4f, 9.4f, 6.0f, 5.0f, 1.6f, S), -sd_box(x, y, 14.4f, 14.4f, 7.6f, 6.6f, 2.0f));
        return f_min(back, sd_box_stroke(x, y, 14.4f, 14.4f, 6.0f, 5.0f, 1.6f, S));
    }
    case IC_SHIELD: {
        float d = f_min(sd_seg(x, y, 12, 3.4f, 19, 6.2f, S), sd_seg(x, y, 12, 3.4f, 5, 6.2f, S));
        d = f_min(d, f_min(sd_seg(x, y, 19, 6.2f, 18.2f, 13.4f, S), sd_seg(x, y, 5, 6.2f, 5.8f, 13.4f, S)));
        return f_min(d, f_min(sd_seg(x, y, 18.2f, 13.4f, 12, 20.6f, S), sd_seg(x, y, 5.8f, 13.4f, 12, 20.6f, S)));
    }
    case IC_BAG: {
        float d = sd_box_stroke(x, y, 12, 13.6f, 7.6f, 6.6f, 1.6f, S);
        return f_min(d, f_max(sd_ring(x, y, 12, 7.6f, 3.6f, S), y - 11.0f));
    }
    case IC_PLUS: return f_min(sd_seg(x, y, 12, 6, 12, 18, 1.2f), sd_seg(x, y, 6, 12, 18, 12, 1.2f));
    case IC_BACK: return f_min(sd_seg(x, y, 5.4f, 12, 19, 12, 1.2f), f_min(sd_seg(x, y, 5.4f, 12, 11, 6.4f, 1.2f), sd_seg(x, y, 5.4f, 12, 11, 17.6f, 1.2f)));
    default: {
        float d = sd_disc(x, y, 8, 8, 2.2f);
        d = f_min(d, sd_disc(x, y, 16, 8, 2.2f));
        d = f_min(d, sd_disc(x, y, 8, 16, 2.2f));
        return f_min(d, sd_disc(x, y, 16, 16, 2.2f));
    }
    }
}

struct IconMask { int id, size; uint32_t used; uint8_t px[40 * 40]; };
static IconMask g_icons[40];
static uint32_t g_icon_clock = 0;

static const uint8_t* icon_mask(int id, int size){
    if(size < 6 || size > 40) return nullptr;
    for(int i = 0; i < 40; i++)
        if(g_icons[i].size == size && g_icons[i].id == id){ g_icons[i].used = ++g_icon_clock; return g_icons[i].px; }
    int slot = 0;
    for(int i = 0; i < 40; i++){
        if(g_icons[i].size == 0){ slot = i; break; }
        if(g_icons[i].used < g_icons[slot].used) slot = i;
    }
    IconMask& m = g_icons[slot];
    float sc = 24.0f / (float)size;
    for(int j = 0; j < size; j++)
        for(int i = 0; i < size; i++){
            float d = icon_sd(id, ((float)i + 0.5f) * sc, ((float)j + 0.5f) * sc) / sc;
            float cov = f_clamp(0.5f - d, 0.0f, 1.0f);
            m.px[j * size + i] = (uint8_t)(cov * 255.0f + 0.5f);
        }
    m.id = id; m.size = size; m.used = ++g_icon_clock;
    return m.px;
}

//  springs: semi-implicit euler in fixed 2 ms substeps of real time, so the
//  motion is identical at 60, 144 or 240 hz.
struct Spr { uint32_t id; float x, v; uint32_t t_last, t_touch, frame; bool used; };
// no slot is ever emptied one by one: the old sweep punched holes into the probe chains, so a spring behind
// a hole was not found, counted as new and started again from its seed. a full table is rebuilt instead.
static const int SPR_N = 4096;
static Spr g_spr[SPR_N];
static int g_spr_used = 0;
static uint32_t g_frame = 1;
void NewFrame(){ g_frame++; }

static const float kK[4] = { 900.0f, 520.0f, 240.0f, 380.0f };
static const float kZ[4] = { 1.0f, 0.62f, 1.0f, 0.82f };

static int spr_size(){ return C.smooth ? SPR_N : 384; }

static Spr* spr_find(uint32_t id, bool& fresh){
    fresh = false;
    const int N = spr_size();
    uint32_t h = (id * 2654435761u) % (uint32_t)N;
    int free_i = -1, old_i = (int)h;
    for(int n = 0; n < N; n++){
        int i = (int)((h + (uint32_t)n) % (uint32_t)N);
        if(g_spr[i].used && g_spr[i].id == id) return &g_spr[i];
        if(!g_spr[i].used){ if(free_i < 0) free_i = i; break; }
        if(g_spr[i].t_touch < g_spr[old_i].t_touch) old_i = i;
    }
    int i = free_i >= 0 ? free_i : old_i;
    if(free_i >= 0) g_spr_used++;
    g_spr[i].used = true; g_spr[i].id = id; g_spr[i].v = 0; g_spr[i].t_last = C.now; g_spr[i].t_touch = C.now; g_spr[i].frame = g_frame;
    fresh = true;
    return &g_spr[i];
}

float SpringSeed(uint32_t id, float target, int kind, float seed){
    if(kind < 0 || kind > 3) kind = 0;
    bool fresh;
    Spr* s = spr_find(id, fresh);
    // grow-in from the seed belongs to opening a page; a control made or scrolled into view later
    // shows its value at once, so only a real change moves it.
    bool opening = C.now - C.page_ms < 600u;
    if(fresh){
        s->x = (C.smooth && !opening) ? target : seed; s->v = 0;
        if(C.pass == P_DRAW && C.now - C.page_ms > 1000u){
            C.fresh++;
            if(f_abs(s->x - target) > 0.01f) C.replay++;
        }
    } else if(C.smooth && (uint32_t)(g_frame - s->frame) > 1u){
        s->x = target; s->v = 0; s->t_last = C.now;
    }
    s->frame = g_frame;
    s->t_touch = C.now;
    if(C.reduced){ s->x = target; s->v = 0; s->t_last = C.now; return target; }
    uint32_t dt = C.now - s->t_last;
    if(dt > 600) dt = 600;
    s->t_last = C.now;
    float k = kK[kind], c = 2.0f * kZ[kind] * f_sqrt(k);
    int steps = (int)(dt / 2);
    s->t_last -= dt % 2;    // carry the remainder so time is not lost
    for(int i = 0; i < steps; i++){
        float a = k * (target - s->x) - c * s->v;
        s->v += a * 0.002f;
        s->x += s->v * 0.002f;
    }
    float err = target - s->x;
    float scale = f_abs(target) > 1.0f ? f_abs(target) : 1.0f;
    if(f_abs(err) < 0.0015f * scale && f_abs(s->v) < 0.02f * scale){ s->x = target; s->v = 0; }
    else C.animating = true;
    return s->x;
}

float Ease(uint32_t t0, int delay_ms, int dur_ms){
    if(C.reduced) return 1.0f;
    int el = (int)(C.now - t0) - delay_ms;
    if(el <= 0){ C.animating = true; return 0.0f; }
    if(el >= dur_ms) return 1.0f;
    C.animating = true;
    float t = (float)el / (float)dur_ms;
    float u = 1.0f - t;
    return 1.0f - u * u * u;
}

void AnimSweep(){
    if(!C.smooth){
        for(int i = 0; i < 384; i++)
            if(g_spr[i].used && (C.now - g_spr[i].t_touch) > 4000u) g_spr[i].used = false;
        return;
    }
    if(g_spr_used < SPR_N * 3 / 4) return;
    static Spr keep[SPR_N];
    int n = 0;
    for(int i = 0; i < SPR_N; i++){
        if(g_spr[i].used && (C.now - g_spr[i].t_touch) < 10000u) keep[n++] = g_spr[i];
        g_spr[i].used = false;
    }
    g_spr_used = 0;
    for(int k = 0; k < n; k++){
        uint32_t h = (keep[k].id * 2654435761u) % (uint32_t)SPR_N;
        while(g_spr[h].used) h = (h + 1u) % (uint32_t)SPR_N;
        g_spr[h] = keep[k]; g_spr_used++;
    }
}

//  the look: what a shell theme changes besides colour. one row per theme, picked by ui.theme
static const Look kLooks[] = {
    //            r  rule mark ctl face upper panel gap page_ms slide
    { "kurono",   8,  1,  0,   0,  0,   false, false, 30, 200, 10 },
    { "ink",     10,  1,  1,   0,  3,   false, false, 30, 240, 10 },
    { "press",    3,  2,  2,   1,  3,   false, false, 30, 130,  6 },
    { "still",   15,  0,  3,   2,  4,   false, false, 38, 420,  8 },
    { "signal",   6,  4,  4,   3,  3,   true,  false, 32, 140, 22 },
    { "sorbet",  15,  0,  5,   4,  3,   false, true,  26, 260, 14 },
    { "observatory", 3, 3, 6,  5,  4,   true,  false, 32, 260, 10 },
};
static const Look* g_look = &kLooks[0];
const Look& L(){ return *g_look; }
static void look_update(bool themed){
#if defined(KUI_BACKEND_WAYLAND)
    const char* id = themed ? SettingsBridge::InfoStr("theme.id", "kurono") : "kurono";
#else
    const char* id = themed && Theme::Active() ? Theme::Cur().id : "kurono";
#endif
    const Look* n = &kLooks[0];
    for(unsigned i = 0; i < sizeof(kLooks) / sizeof(kLooks[0]); i++){
        int k = 0; while(kLooks[i].id[k] && kLooks[i].id[k] == id[k]) k++;
        if(!kLooks[i].id[k] && !id[k]) n = &kLooks[i];
    }
    g_look = n;
}

//  text widths are asked for every frame by every row; the answer never changes. kept by a hash of the text,
//  the size and the face.
struct WidthSlot { uint64_t key; int w; };
static WidthSlot g_wid[4096];
static uint64_t text_key(const char* s, float px, int salt){
    uint64_t h = 1469598103934665603ull ^ ((uint64_t)(int)(px * 16.0f) << 32) ^ (uint64_t)(uint32_t)salt;
    for(; *s; s++){ h ^= (uint8_t)*s; h *= 1099511628211ull; }
    h ^= h >> 29;
    return h ? h : 1;
}
bool g_modern = true;
static int face_width(int face, float px, const char* s);
int TextW(float px, const char* s, int face){
    if(!s || !s[0]) return 0;
    uint64_t k = text_key(s, px, face | (g_modern ? 16 : 0));
    WidthSlot& e = g_wid[(k >> 7) & 4095];
    if(e.key != k){ e.w = face_width(face, px, s); e.key = k; }
    return e.w;
}
// face: 0 regular, 1 semibold, 2 mono, 3 display black, 4 display bold
static bool have_face(int face){
    if(face < 3) return true;
    static bool asked = false;
    if(!asked){ asked = true; (void)kui::MeasureWidth(kui::Face::Display, 20.0f, "a"); }   // loads both
    return g_modern && FontTTF::HasFace(face);
}
static int face_width(int face, float px, const char* s){
    if(face == 2) return FontTTF::HasMono() ? FontTTF::MeasureMono(px, s) : FontTTF::MeasureText(px, s, false);
    if(face >= 3 && have_face(face)) return FontTTF::MeasureFaceText(face, px, s);
    return FontTTF::MeasureText(px, s, face != 0);
}
int TextIn(int x, int y, float px, const char* s, uint32_t c, int face){
    if(!s || !s[0]) return 0;
    if(face == 2 && FontTTF::HasMono()) return FontTTF::DrawMono(x, y, px, s, Fade(c));
    if(face >= 3 && have_face(face)) return FontTTF::DrawFaceText(face, x, y, px, s, Fade(c));
    return FontTTF::DrawText(x, y, px, s, Fade(c), face == 1 || face >= 3);
}
// how many bytes fit before "...", kept the same way
static WidthSlot g_fit[1024];
int TextFit(int x, int y, float px, const char* s, uint32_t c, int maxw, bool bold){
    if(!s || maxw <= 0) return 0;
    if(TextW(px, s, bold ? 1 : 0) <= maxw) return FontTTF::DrawText(x, y, px, s, Fade(c), bold);
    uint64_t k = text_key(s, px, (maxw << 2) ^ (bold ? 1 : 0) ^ (g_modern ? 0x40000000 : 0));
    WidthSlot& e = g_fit[(k >> 7) & 1023];
    char buf[164];
    int len = k_len(s); if(len > 158) len = 158;
    if(e.key != k){
        int ew = TextW(px, "...", bold ? 1 : 0), lo = 0, hi = len;
        while(lo < hi){
            int mid = (lo + hi + 1) / 2;
            for(int i = 0; i < mid; i++) buf[i] = s[i];
            buf[mid] = 0;
            if(FontTTF::MeasureText(px, buf, bold) + ew <= maxw) lo = mid; else hi = mid - 1;
        }
        while(lo > 0 && (s[lo] & 0xC0) == 0x80) lo--;      // not inside a character
        e.w = lo; e.key = k;
    }
    int n = e.w;
    for(int i = 0; i < n; i++) buf[i] = s[i];
    buf[n] = '.'; buf[n + 1] = '.'; buf[n + 2] = '.'; buf[n + 3] = 0;
    return FontTTF::DrawText(x, y, px, buf, Fade(c), bold);
}

// the letters of the sizes the pages use, a few at a time while nothing else happens: the first look at a page had to
// draw them all in one frame, 16 ms. true while there is more.
bool WarmStep(uint32_t budget_us, uint64_t (*now)()){
    static int at = 0; static const Look* look = nullptr;
    if(look != g_look){ look = g_look; at = 0; }
    const int head = g_look->title_face >= 3 ? g_look->title_face : 1;
    const struct { int face; float px; } want[] = {
        { 0, 14.0f }, { 1, 14.0f }, { 0, 12.5f }, { 1, 13.5f }, { 1, 15.0f }, { head, 15.0f }, { head, head >= 3 ? 29.0f : 25.0f },
        { 1, 13.0f }, { 0, 13.0f }, { 0, 15.0f }, { 0, 12.0f }, { 0, 10.5f }, { head, 30.0f } };
    const int n = (int)(sizeof(want) / sizeof(want[0]));
    const uint64_t t0 = now();
    while(at < n * 95){
        char c[2] = { (char)(32 + at % 95), 0 };
        (void)face_width(want[at / 95].face, want[at / 95].px, c);
        at++;
        if((at & 3) == 0 && now() - t0 > budget_us) break;
    }
    return at < n * 95;
}

// a paragraph broken into lines, once per text and width
struct WrapSlot { uint64_t key; int n; short at[13]; };
static WrapSlot g_wrap[128];
static const WrapSlot& wrap(const char* s, float px, int maxw, int face){
    uint64_t k = text_key(s, px, (maxw << 3) ^ face ^ (g_modern ? 0x40000000 : 0));
    WrapSlot& w = g_wrap[(k >> 7) & 127];
    if(w.key == k) return w;
    w.key = k; w.n = 0;
    int i = 0;
    char line[200];
    while(s[i] && w.n < 12){
        w.at[w.n++] = (short)i;
        int n = 0, sp = -1;
        while(s[i + n] && n < 198){
            line[n] = s[i + n]; line[n + 1] = 0;
            if(s[i + n] == ' ') sp = n;
            if(sp > 0 && face_width(face, px, line) > maxw){ n = sp; break; }
            n++;
        }
        i += n;
        while(s[i] == ' ') i++;
    }
    w.at[w.n] = (short)i;
    return w;
}
int Paragraph(int x, int y, float px, const char* s, uint32_t c, int maxw, int lh, int face, bool draw){
    if(!s || !s[0]) return 0;
    const WrapSlot& w = wrap(s, px, maxw, face);
    if(draw) for(int l = 0; l < w.n; l++){
        int ty = y + l * lh;
        if(ty + lh < C.view_y || ty > C.view_y + C.view_h) continue;
        char line[200]; int n = 0;
        for(int i = w.at[l]; i < w.at[l + 1] && n < 198; i++) line[n++] = s[i];
        while(n > 0 && line[n - 1] == ' ') n--;
        line[n] = 0;
        TextIn(x, ty, px, line, c, face);
    }
    return w.n * lh;
}

//  pass control + layout state
static const int MARGIN_W = 176, HANG_MIN = 600;
static const int ROW_SET = 46, ROW_SUB = 56, ROW_FACT = 28;
enum { LAST_NONE = 0, LAST_SET, LAST_FACT };

void BeginPass(Pass p){
    C.pass = p;
    C.y = 0;
    C.in_group = false;
    C.group_seq = 0;
    C.row_in_group = 0;
    C.last_kind = LAST_NONE;
    C.any = false;
    C.focus_count = 0;
    C.id_sp = 0;
    C.group_id = 0;
    C.dy = 0;
    C.row_x = C.col_x; C.row_w = C.col_w;
    C.search_hit = false;
    C.first_hit_y = -1; C.first_hit_f = -1;
    if(p == P_LAYOUT) C.edit_seen = false;
    if(p == P_DRAW || p == P_LAYOUT){ C.focus_id = 0; C.focus_y0 = C.focus_y1 = -1; }
    if(p == P_EVENT){ C.consumed = false; C.changed = false; C.committed = false; C.submitted = false; }
    if(p == P_DRAW){
        // the page comes in as one sheet
        const Look& k = L();
        float e = Ease(C.page_ms, 0, k.page_ms);
        C.dy = (int)((1.0f - e) * (float)k.slide + 0.5f) * (C.dir < 0 ? -1 : 1);
        C.alpha = (int)(e * 255.0f + 0.5f);
        C.under = g_theme.bg;
    }
}
void EndPass(){
    if(C.in_group) SettingsUI::EndGroup();
    C.y += 36;
    C.content_h = C.y;
}

static uint32_t cur_seed(){
    uint32_t s = C.group_id ^ ((uint32_t)C.page * 0x9E3779B1u);
    if(C.id_sp > 0) s ^= C.id_stack[C.id_sp - 1] * 0x85EBCA6Bu;
    return s;
}

// row model
struct KRow {
    uint32_t id;
    int y;            // content y
    int sy;           // screen y used for hit tests (no page motion)
    int dyy;          // screen y used for drawing
    int h;
    int x, w;         // settings column
    bool hover, focus, hit_search;
    int fidx;
};

static bool pt_in(int px, int py, int x, int y, int w, int h){
    return px >= x && px < x + w && py >= y && py < y + h;
}

static const float FS_LABEL = 14.0f, FS_SUB = 12.5f, FS_VALUE = 14.0f;

static uint32_t line_col(){ return mix(g_theme.bg, g_theme.text, g_theme.dark ? 26 : 24); }

static void upper(char* d, const char* s, int cap){
    int i = 0;
    for(; s[i] && i < cap - 1; i++) d[i] = (s[i] >= 'a' && s[i] <= 'z') ? (char)(s[i] - 32) : s[i];
    d[i] = 0;
}
// the name of the open section. returns its height
static int head_text(int y, int mw, bool hit, bool see){
    const Look& k = L();
    char big[64];
    const int face = k.ctl == 5 ? 2 : (k.title_face >= 3 && k.ctl != 5 ? k.title_face : 1);
    const char* tx = C.title;
    if(k.upper){ upper(big, C.title, 64); tx = big; }
    const float px = k.ctl == 5 ? 12.0f : (face == 1 ? 14.0f : 15.0f);
    const uint32_t tc = hit ? g_theme.accent : (k.ctl == 5 ? g_theme.focus : g_theme.text);
    return Paragraph(C.col_x, y, px, tx, tc, mw, 19, face, see);
}
static bool same_name(const char* label){
    if(!label || !C.title || !(C.hang || C.tucked)) return false;
    int i = 0; while(label[i] && lower(label[i]) == lower(C.title[i])) i++;
    return !label[i] && !C.title[i];
}
static KRow row_begin(const char* label, const char* sub, bool focusable, int h, int kind = LAST_SET){
    // a narrow page has its headings above the settings. a setting that says what its heading says goes up on
    // the heading's line
    int below = 0;
    C.tucked = !C.hang && !C.panel && !sub && C.title && C.row_in_group == 0 && h <= 0;
    C.tucked = C.tucked && same_name(label);
    if(C.tucked){ below = C.y; C.y = C.group_top; }
    KRow r;
    r.id = SettingsUI::Hash(label ? label : "", cur_seed());
    const bool fact = kind == LAST_FACT;
    if(h <= 0) h = fact ? (sub ? 46 : ROW_FACT) : (sub ? ROW_SUB : ROW_SET);
    // a block of facts stands a little apart from the settings around it
    if(fact && C.last_kind != LAST_FACT) C.y += 9;
    if(!fact && C.last_kind == LAST_FACT) C.y += 9;
    r.h = h;
    r.y = C.y;
    r.x = C.row_x; r.w = C.row_w;
    r.sy = C.origin_y + C.y;
    r.dyy = r.sy + C.dy;
    C.y += h;
    if(C.y < below) C.y = below;
    r.fidx = -1;
    r.focus = false;
    if(focusable){
        r.fidx = C.focus_count++;
        if(C.pass == P_EVENT && C.ev == EV_CLICK && pt_in(C.ev_x, C.ev_y, r.x - 10, r.sy, r.w + 20, h)) C.focus = r.fidx;
        if(r.fidx == C.focus){ r.focus = true; C.focus_id = r.id; C.focus_y0 = r.y; C.focus_y1 = r.y + h; }
    }
    r.hover = C.pointer_ok && pt_in(C.mx, C.my, r.x - 10, r.sy, r.w + 20, r.h);
    r.hit_search = C.query && C.query[0] && label && Match(label, C.query);
    if(r.hit_search || (sub && C.query && C.query[0] && Match(sub, C.query))){
        C.search_hit = true;
        if(C.first_hit_y < 0){ C.first_hit_y = r.y; C.first_hit_f = r.fidx >= 0 ? r.fidx : C.focus_count; if(label && label[0] && label[0] != '~') C.hit_label = label; }
    }
    if(C.pass == P_DRAW && !fact && C.last_kind != LAST_NONE && L().rule != 0 && r.dyy >= C.view_y - 1 && r.dyy < C.view_y + C.view_h)
        fill_round(r.x, r.dyy - (C.last_kind == LAST_FACT ? 1 : 0), r.w, 1, 0, line_col(), 255);
    C.row_in_group++;
    C.last_kind = kind;
    return r;
}

static bool visible(const KRow& r){
    return r.dyy + r.h >= C.view_y && r.dyy < C.view_y + C.view_h;
}

static void row_fill(const KRow& r, uint32_t c, int alpha){
    if(alpha > 0) fill_round(r.x - 10, r.dyy + 2, r.w + 20, r.h - 3, k_min(L().r, 12), c, alpha);
}

// the only row of a section, or one that would repeat its name: the name in the margin is the label
static void row_label(const KRow& r, const char* label, const char* sub, int maxw, bool warn = false){
    if(same_name(label)){
        if(C.tucked) head_text(C.origin_y + C.group_top + C.dy + 12, C.row_w, r.hit_search, true);   // the row's own colour went over it
        if(sub) TextFit(r.x, r.dyy + (r.h - 15) / 2, FS_SUB, sub, warn ? SettingsUI::T().warn : SettingsUI::T().text2, maxw);
        return;
    }
    const SettingsUI::Theme& t = SettingsUI::T();
    uint32_t lc = r.hit_search ? t.accent : t.text;
    if(sub){
        TextFit(r.x, r.dyy + 10, FS_LABEL, label, lc, maxw);
        TextFit(r.x, r.dyy + 30, FS_SUB, sub, warn ? t.warn : t.text2, maxw);
    } else {
        TextFit(r.x, r.dyy + (r.h - 17) / 2, FS_LABEL, label, lc, maxw);
    }
}

static void focus_ring(uint32_t id, bool on, int fx, int fy, int fw, int fh, int fr){
    float fv = SettingsUI::Spring(id ^ 0xF0C50001u, on ? 1.0f : 0.0f, 0);
    if(fv > 0.01f && fw > 0){
        int a = (int)(f_min(fv, 1.0f) * 255.0f);
        int g = (int)((1.0f - f_min(fv, 1.0f)) * 5.0f) + 3;
        uint32_t c = g_theme.focus;
        stroke_round(fx - g, fy - g, fw + 2 * g, fh + 2 * g, fr + g, c, a);
        stroke_round(fx - g + 1, fy - g + 1, fw + 2 * g - 2, fh + 2 * g - 2, fr + g - 1, c, a);
    }
}
// shared row chrome: hover / search tint, focus ring around a control rect.
static void row_chrome(const KRow& r, bool interactive, int fx, int fy, int fw, int fh, int fr){
    const SettingsUI::Theme& t = SettingsUI::T();
    if(r.hit_search){
        float s = SettingsUI::Spring(r.id ^ 0x5EA4C401u, 1.0f, 3);
        row_fill(r, t.accent, (int)(f_min(s, 1.0f) * 30.0f));
    }
    if(interactive){
        float hv = SettingsUI::Spring(r.id ^ 0x40E70001u, r.hover ? 1.0f : 0.0f, 0);
        bool pressed = C.active == r.id && C.down;
        float pr = SettingsUI::Spring(r.id ^ 0x40E70002u, pressed ? 1.0f : 0.0f, 0);
        if(hv > 0.01f) row_fill(r, t.hover, (int)(f_min(hv, 1.0f) * 255.0f));
        if(pr > 0.01f) row_fill(r, t.press, (int)(f_min(pr, 1.0f) * 255.0f));
    }
    focus_ring(r.id, r.focus && C.focus_visible, fx, fy, fw, fh, fr);
}

static bool ev_click_in(int x, int y, int w, int h){
    return C.pass == P_EVENT && C.ev == EV_CLICK && !C.consumed && pt_in(C.ev_x, C.ev_y, x, y, w, h);
}
static bool ev_key_for(const KRow& r){
    return C.pass == P_EVENT && C.ev == EV_KEY && !C.consumed && r.focus;
}
static void mark(bool commit){ C.consumed = true; C.changed = true; if(commit) C.committed = true; }

// the body of a button, a list or a field in the theme's way: a flat fill, an ink outline with a cut-out shadow,
// a thin ring, a thick outline, or an enamel rim. kind 0 quiet, 1 the accent, 2 dangerous. returns the ink.
uint32_t CtlBox(int x, int y, int w, int h, int kind, float hv, float pv){
    const SettingsUI::Theme& t = g_theme;
    const Look& k = L();
    hv = f_clamp(hv, 0, 1); pv = f_clamp(pv, 0, 1);
    int r = k_min(k.r, h / 2);
    uint32_t fill = kind == 1 ? t.accent : (kind == 2 ? mix(t.bg, t.danger, (int)(30 + hv * 40)) : mix(t.field, t.press, (int)(hv * 255)));
    uint32_t ink = kind == 1 ? t.on_accent : (kind == 2 ? t.danger : t.text);
    if(kind == 1) fill = mix(fill, t.dark ? 0xFFFFFFFFu : 0xFF000000u, (int)(hv * 22 + pv * 24));
    else if(k.ctl != 1) fill = mix(fill, t.text, (int)(pv * 26));
    switch(k.ctl){
    case 1: {                                   // press: ink outline, the shadow closes when it is pushed
        int d = (int)(3.0f * (1.0f - pv) + 0.5f);
        if(d > 0) fill_round(x + d, y + d, w, h, r, t.text, 255);
        int o = 3 - d; (void)o;
        fill_round(x, y, w, h, r, t.text, 255);
        fill_round(x + 2, y + 2, w - 4, h - 4, r > 1 ? r - 1 : 0, kind == 0 ? mix(t.bg, t.hover, (int)(hv * 255)) : (kind == 2 ? t.bg : fill), 255);
        break;
    }
    case 2:                                     // still: a ring, filled only by the accent
        if(kind == 1) fill_round(x, y, w, h, r, fill, 255);
        else {
            if(hv > 0.01f) fill_round(x, y, w, h, r, t.hover, (int)(hv * 255));
            stroke_round(x, y, w, h, r, kind == 2 ? t.danger : t.text2, 150);
        }
        break;
    case 3:                                     // signal: a thick black outline
        fill_round(x, y, w, h, r, t.text, 255);
        fill_round(x + 2, y + 2, w - 4, h - 4, r - 2, kind == 0 ? mix(t.bg, t.text, (int)(hv * 30)) : (kind == 2 ? t.bg : fill), 255);
        break;
    case 4:                                     // sorbet: enamel, a rim and a short solid shadow
        fill_round(x, y + 2 - (int)(pv * 2.0f + 0.5f), w, h, r, t.text, 255);
        fill_round(x, y, w, h, r, t.text, 255);
        fill_round(x + 1, y + 1, w - 2, h - 2, r - 1, kind == 0 ? mix(t.card, t.press, (int)(hv * 200)) : (kind == 2 ? t.card : fill), 255);
        break;
    case 5:                                     // observatory: a fine engraved line
        if(kind == 1) fill_round(x, y, w, h, r, fill, 255);
        else { fill_round(x, y, w, h, r, t.hover, (int)(90 + hv * 165)); stroke_round(x, y, w, h, r, kind == 2 ? t.danger : t.focus, 150); }
        break;
    default:
        fill_round(x, y, w, h, r, fill, 255);
        break;
    }
    return ink;
}

// popover open helper
static void pop_open(uint32_t id, int ax, int ay, int aw, int ah, const char* const* items, int n, int sel){
    C.pop.id = id; C.pop.open = true;
    C.pop.ax = ax; C.pop.ay = ay; C.pop.aw = aw; C.pop.ah = ah;
    C.pop.n = n > 40 ? 40 : n; C.pop.sel = sel; C.pop.hi = sel;
    C.pop.vis = C.pop.n; C.pop.off = sel > 4 ? sel - 4 : 0;
    for(int i = 0; i < C.pop.n; i++){
        const char* s = items[i] ? items[i] : "";
        int k = 0; while(s[k] && k < 43){ C.pop.items[i][k] = s[k]; k++; }
        C.pop.items[i][k] = 0;
    }
    C.pop.t_open = C.now;
}
void ClosePopover(){ C.pop.open = false; }

}  // namespace SKit

//  public kit
using namespace SKit;

namespace SettingsUI {

const Theme& T(){ return g_theme; }
unsigned int Accent(){ return g_theme.accent ? g_theme.accent : UIConfig::Color("theme.accent", 0xFF0A84FF); }

uint32_t Hash(const char* s, uint32_t seed){
    uint32_t h = seed;
    if(s) while(*s){ h ^= (uint8_t)*s++; h *= 16777619u; }
    return h;
}
uint32_t Mix(uint32_t a, uint32_t b, int t255){ return mix(a, b, t255); }
float Spring(uint32_t id, float target, int kind){
    // the lookup makes the entry, so SpringSeed below never saw it as new and it started from 0: every switch,
    // colour dot and tile that scrolled into view for the first time ran its change animation.
    bool fresh; Spr* s = spr_find(id, fresh);
    if(fresh && C.smooth){ s->x = target; return target; }
    float seed = fresh ? target : s->x;
    return SpringSeed(id, target, kind, seed);
}

void FillRound(int x, int y, int w, int h, int r, uint32_t c, int alpha){ fill_round(x, y, w, h, r, c, alpha); }
void StrokeRound(int x, int y, int w, int h, int r, uint32_t c, int alpha){ stroke_round(x, y, w, h, r, c, alpha); }
void Disc(float cx, float cy, float r, uint32_t c, int alpha){ disc(cx, cy, r, c, alpha); }
int  Text(int x, int y, float px, const char* s, uint32_t c, bool bold){ return s ? FontTTF::DrawText(x, y, px, s, Fade(c), bold) : 0; }
int  TextWidth(float px, const char* s, bool bold){ return TextW(px, s, bold ? 1 : 0); }

void Icon(int icon, int x, int y, int size, uint32_t c, int alpha){
    alpha = alpha * C.alpha / 255;
    if(alpha <= 0) return;
#if defined(KUI_BACKEND_WAYLAND)
    if(kui::rec::On()){
        const int i[] = { x, y, icon, size, (int)c, alpha };
        kui::rec::Custom([](kui::raster::Target& t, const int* i, const float*, const void*){ PaintOn on(t); Icon(i[2], i[0], i[1], i[3], (uint32_t)i[4], i[5]); },
                         kui::rec::Box{ x, y, x + size, y + size }, i, 6, 2, nullptr, 0, 0, nullptr, 0);
        return;
    }
#endif
    const uint8_t* m = icon_mask(icon, size);
    if(!m) return;
    uint32_t* buf; int pitch;
    if(!target(buf, pitch)) return;
    ClipR cl = eff_clip();
    for(int j = 0; j < size; j++){
        int py = y + j;
        if(py < cl.y0 || py >= cl.y1) continue;
        uint32_t* row = buf + (size_t)py * pitch;
        for(int i = 0; i < size; i++){
            int px = x + i;
            if(px < cl.x0 || px >= cl.x1) continue;
            int a = m[j * size + i];
            if(!a) continue;
            a = a * alpha / 255;
            row[px] = blend(c, row[px], a >= 255 ? 256 : a);
        }
    }
}

// a picture cut to a rounded shape (r = half the side: a circle), pixels as they are
void Image(const uint32_t* px, int w, int h, int x, int y, int alpha, int r){
    alpha = alpha * C.alpha / 255;
    if(!px || alpha <= 0) return;
#if defined(KUI_BACKEND_WAYLAND)
    if(kui::rec::On()){
        if(w <= 0 || h <= 0) return;
        kui::rec::Pic q(px, w, h, w);
        const int i[] = { x, y, w, h, alpha, q.kind, q.h0, q.h1, r };
        kui::rec::Custom([](kui::raster::Target& t, const int* i, const float*, const void* p){ PaintOn on(t); Image(kui::rec::Pic::Get(p, i[5]), i[2], i[3], i[0], i[1], i[4], i[8]); },
                         kui::rec::Box{ x, y, x + w, y + h }, i, 9, 2, nullptr, 0, 0, q.p, q.n);
        return;
    }
#endif
    uint32_t* buf; int pitch;
    if(!target(buf, pitch)) return;
    ClipR cl = eff_clip();
    int a256 = alpha >= 255 ? 256 : alpha;
    if(r * 2 > w) r = w / 2;
    if(r * 2 > h) r = h / 2;
    for(int j = 0; j < h; j++){
        int py = y + j;
        if(py < cl.y0 || py >= cl.y1) continue;
        uint32_t* row = buf + (size_t)py * pitch;
        const uint32_t* src = px + (size_t)j * w;
        const bool band = r > 0 && (j < r || j >= h - r);
        const float dy = band ? (j < r ? (float)r - (float)j - 0.5f : (float)j + 0.5f - (float)(h - r)) : 0.0f;
        for(int i = 0; i < w; i++){
            int qx = x + i;
            if(qx < cl.x0 || qx >= cl.x1) continue;
            int a = a256;
            if(band && (i < r || i >= w - r)){
                float dx = i < r ? (float)r - (float)i - 0.5f : (float)i + 0.5f - (float)(w - r);
                float cov = (float)r + 0.5f - f_sqrt(dx * dx + dy * dy);
                if(cov <= 0.0f) continue;
                if(cov < 1.0f) a = (int)((float)a256 * cov);
            }
            row[qx] = a >= 256 ? (src[i] | 0xFF000000u) : blend(src[i], row[qx], a);
        }
    }
}

// a filled convex shape with up to eight corners, soft edges
void Poly(const float* p, int n, uint32_t c, int alpha){
    alpha = alpha * C.alpha / 255;
    if(n < 3 || n > 8 || alpha <= 0) return;
    float x0 = p[0], x1 = p[0], y0 = p[1], y1 = p[1], area = 0;
    for(int i = 0; i < n; i++){
        x0 = f_min(x0, p[i * 2]); x1 = f_max(x1, p[i * 2]); y0 = f_min(y0, p[i * 2 + 1]); y1 = f_max(y1, p[i * 2 + 1]);
        int k = (i + 1) % n; area += p[i * 2] * p[k * 2 + 1] - p[k * 2] * p[i * 2 + 1];
    }
    const int bx0 = (int)x0 - 2, by0 = (int)y0 - 2, bx1 = (int)x1 + 3, by1 = (int)y1 + 3;
#if defined(KUI_BACKEND_WAYLAND)
    if(kui::rec::On()){
        const int i[] = { bx0, by0, n, (int)c, alpha };
        unsigned mf = 0; for(int k = 0; k < n; k++) mf |= 2u << (k * 2);
        kui::rec::Custom([](kui::raster::Target& t, const int* i, const float* f, const void*){ PaintOn on(t); Poly(f, i[2], (uint32_t)i[3], i[4]); },
                         kui::rec::Box{ bx0, by0, bx1, by1 }, i, 5, 2, p, n * 2, mf, nullptr, 0);
        return;
    }
#endif
    uint32_t* buf; int pitch;
    if(!target(buf, pitch)) return;
    ClipR cl = eff_clip();
    float nx[8], ny[8], nd[8];
    for(int i = 0; i < n; i++){
        int k = (i + 1) % n;
        float ex = p[k * 2] - p[i * 2], ey = p[k * 2 + 1] - p[i * 2 + 1], len = f_sqrt(ex * ex + ey * ey);
        if(len < 0.001f) len = 1.0f;
        float s = area > 0 ? 1.0f : -1.0f;
        nx[i] = -ey / len * s; ny[i] = ex / len * s;
        nd[i] = -(nx[i] * p[i * 2] + ny[i] * p[i * 2 + 1]);
    }
    for(int py = k_max(by0, cl.y0); py < k_min(by1, cl.y1); py++){
        uint32_t* row = buf + (size_t)py * pitch;
        for(int px = k_max(bx0, cl.x0); px < k_min(bx1, cl.x1); px++){
            float cov = 1.0f;
            for(int i = 0; i < n && cov > 0; i++) cov = f_min(cov, nx[i] * ((float)px + 0.5f) + ny[i] * ((float)py + 0.5f) + nd[i] + 0.5f);
            if(cov <= 0) continue;
            int a = (int)(cov * (float)alpha + 0.5f);
            row[px] = blend(c, row[px], a >= 255 ? 256 : a);
        }
    }
}
void Line(float x0, float y0, float x1, float y1, float w, uint32_t c, int alpha){
    float dx = x1 - x0, dy = y1 - y0, l = f_sqrt(dx * dx + dy * dy);
    if(l < 0.01f) return;
    float nx = -dy / l * w * 0.5f, ny = dx / l * w * 0.5f;
    const float p[8] = { x0 + nx, y0 + ny, x1 + nx, y1 + ny, x1 - nx, y1 - ny, x0 - nx, y0 - ny };
    Poly(p, 4, c, alpha);
}

// the kurono emblem: the same two shapes the boot animation draws (kA and kB in ui/boot_anim.cpp), h tall
void EmblemPart(int part, int x, int y, int h, uint32_t c){
    static const float P[2][8] = { { 187, 80, 182, 113, 124, 171, 97, 169 }, { 155, 154, 190, 187, 196, 221, 142, 168 } };
    float p[8];
    for(int i = 0; i < 4; i++){ p[i * 2] = (float)x + (P[part & 1][i * 2] - 97) * (float)h / 141.0f; p[i * 2 + 1] = (float)y + (P[part & 1][i * 2 + 1] - 80) * (float)h / 141.0f; }
    Poly(p, 4, c);
}
int EmblemW(int h){ return h * 99 / 141; }

void PushId(int n){
    if(C.id_sp >= 8) return;
    uint32_t base = C.id_sp ? C.id_stack[C.id_sp - 1] : 0;
    C.id_stack[C.id_sp] = (uint32_t)n * 0x27D4EB2Du + 0x165667B1u + base;
    C.id_sp++;
}
void PopId(){ if(C.id_sp > 0) C.id_sp--; }
bool Committed(){ return C.committed; }
bool Submitted(){ return C.submitted; }
bool Drawing(){ return C.pass == P_DRAW; }
bool Eventing(){ return C.pass == P_EVENT; }
void Took(bool commit){ mark(commit); }
void GoTo(const char* id){
    int k = 0; if(id) while(id[k] && k < 23){ C.goto_id[k] = id[k]; k++; }
    C.goto_id[k] = 0;
}

// groups
static void section_rule(int x, int y, int w){
    const Theme& t = g_theme;
    if(y + 6 < C.view_y || y > C.view_y + C.view_h) return;
    switch(L().rule){
    case 1: fill_round(x, y, w, 1, 0, mix(t.bg, t.text, t.dark ? 52 : 46), 255); break;
    case 2: fill_round(x, y, w, 2, 0, t.text, 255); break;
    case 3: {                                   // graduations: a long mark every tenth
        fill_round(x, y, w, 1, 0, t.focus, 190);
        for(int i = 0; i * 12 <= w; i++) fill_round(x + i * 12, y, 1, i % 10 == 0 ? 7 : (i % 5 == 0 ? 5 : 3), 0, t.focus, i % 10 == 0 ? 220 : 110);
        break;
    }
    case 4: fill_round(x, y, w, 3, 0, t.text, 255); break;
    default: break;
    }
}

void Group(const char* title, const char* note){
    if(C.in_group) EndGroup();
    const Look& k = L();
    const bool titled = title && title[0];
    if(C.any) C.y += k.gap;
    C.any = true;
    C.group_id = Hash(titled ? title : "~", 0x6A09E667u ^ (uint32_t)C.group_seq);
    C.title = titled ? title : nullptr;
    C.hang = titled && C.col_w >= HANG_MIN ? MARGIN_W + (C.col_w > 860 ? (C.col_w - 860) / 3 : 0) : 0;
    C.row_x = C.col_x + C.hang; C.row_w = C.col_w - C.hang;
    C.group_top = C.y;
    C.head_h = 0;
    const bool hit = titled && C.query && C.query[0] && Match(title, C.query);
    if(hit){ C.search_hit = true; if(C.first_hit_y < 0){ C.first_hit_y = C.y; C.first_hit_f = C.focus_count; } }
    const bool draw = C.pass == P_DRAW;
    const int top = C.origin_y + C.y + C.dy;
    if(titled || C.group_seq > 0){ if(draw) section_rule(C.col_x, top, C.col_w); }
    if(titled){
        const int mw = C.hang ? C.hang - 24 : C.row_w;
        int y = C.hang ? 14 : 12;
        const bool see = draw && top + 220 >= C.view_y && top < C.view_y + C.view_h;
        y += head_text(top + y, mw, hit, see);
        if(note && note[0]) y += 5 + Paragraph(C.col_x, top + y + 5, FS_SUB, note, g_theme.text2, mw, 17, 0, see);
        if(note && C.query && C.query[0] && Match(note, C.query)) C.search_hit = true;
        if(C.hang) C.head_h = y + 10; else C.y += y + 6;
    }
    C.in_group = true;
    C.group_y0 = C.y;
    C.row_in_group = 0;
    C.last_kind = LAST_NONE;
    C.panel = k.panel && titled;
    if(C.panel){
        if(draw){
            int gy = C.origin_y + C.group_y0 + C.dy, gh = C.group_h[C.group_seq & 63];
            if(gh > 0 && gy + gh >= C.view_y && gy < C.view_y + C.view_h){
                fill_round(C.row_x, gy + 4, C.row_w, gh, 18, g_theme.text, 255);
                fill_round(C.row_x, gy, C.row_w, gh, 18, g_theme.text, 255);
                fill_round(C.row_x + 2, gy + 2, C.row_w - 4, gh - 4, 16, g_theme.card, 255);
            }
            C.under = g_theme.card;
        }
        C.row_x += 20; C.row_w -= 40; C.y += 6;
    } else if(k.rule == 2 || k.rule == 4) C.y += 3;
}

void EndGroup(){
    if(!C.in_group) return;
    if(C.last_kind == LAST_FACT) C.y += 6;
    if(C.panel) C.y += 6;
    if(C.y < C.group_top + C.head_h) C.y = C.panel ? C.y : C.group_top + C.head_h;
    if(C.pass == P_LAYOUT) C.group_h[C.group_seq & 63] = C.y - C.group_y0;
    if(C.panel){ if(C.y < C.group_top + C.head_h) C.y = C.group_top + C.head_h; C.y += 4; }
    C.in_group = false; C.panel = false; C.title = nullptr;
    C.group_seq++;
    C.row_x = C.col_x; C.row_w = C.col_w;
    if(C.pass == P_DRAW) C.under = g_theme.bg;
}

void Note(const char* text){
    if(!text) return;
    if(C.in_group && !C.panel){
        // inside a section: a line of its own among the rows
        int h = Paragraph(C.row_x, 0, FS_SUB, text, 0, C.row_w, 18, 0, false);
        if(C.pass == P_DRAW) Paragraph(C.row_x, C.origin_y + C.y + C.dy + 8, FS_SUB, text, g_theme.text2, C.row_w, 18, 0, true);
        if(C.query && C.query[0] && Match(text, C.query)) C.search_hit = true;
        C.y += h + 16;
        return;
    }
    if(C.in_group) EndGroup();
    C.y += 10;
    int x = C.col_w >= HANG_MIN ? C.col_x + MARGIN_W : C.col_x, w = C.col_x + C.col_w - x;
    int h = Paragraph(x, 0, FS_SUB, text, 0, w, 18, 0, false);
    if(C.pass == P_DRAW) Paragraph(x, C.origin_y + C.y + C.dy, FS_SUB, text, g_theme.text2, w, 18, 0, true);
    if(C.query && C.query[0] && Match(text, C.query)) C.search_hit = true;
    C.y += h;
}

// a dotted lead from the name of a fact to its value, so the eye keeps the line
static void dots(int x, int y, int n, uint32_t c, int alpha){
    alpha = alpha * C.alpha / 255;
    if(n <= 0 || alpha <= 0) return;
#if defined(KUI_BACKEND_WAYLAND)
    if(kui::rec::On()){
        const int i[] = { x, y, n, (int)c, alpha };
        kui::rec::Custom([](kui::raster::Target& t, const int* i, const float*, const void*){ PaintOn on(t); dots(i[0], i[1], i[2], (uint32_t)i[3], i[4]); },
                         kui::rec::Box{ x, y, x + n * 5, y + 1 }, i, 5, 2, nullptr, 0, 0, nullptr, 0);
        return;
    }
#endif
    uint32_t* buf; int pitch;
    if(!target(buf, pitch)) return;
    ClipR cl = eff_clip();
    if(y < cl.y0 || y >= cl.y1) return;
    uint32_t* row = buf + (size_t)y * pitch;
    for(int i = 0; i < n; i++){ int px = x + i * 5; if(px >= cl.x0 && px < cl.x1) row[px] = blend(c, row[px], alpha >= 255 ? 256 : alpha); }
}
// info
void Info(const char* label, const char* value, const char* sub, uint32_t dot){
    KRow r = row_begin(label, sub, false, 0, LAST_FACT);
    if(value && C.query && C.query[0] && Match(value, C.query)) C.search_hit = true;
    if(C.pass != P_DRAW || !visible(r)) return;
    if(r.hit_search) row_chrome(r, false, 0, 0, 0, 0, 0);
    const bool named = label && label[0] && !same_name(label);
    int lw = named ? k_min(TextWidth(FS_LABEL, label), r.w * 55 / 100) : 0;
    const int room = r.w - lw - (named ? 24 : 0) - (dot ? 16 : 0);
    const int vw = value ? k_min(TextWidth(FS_VALUE, value), room) : 0;
    if(named) TextFit(r.x, r.dyy + 5, FS_LABEL, label, r.hit_search ? g_theme.accent : g_theme.text2, lw + 1);
    const int vx = r.x + r.w - vw;
    if(value) TextFit(vx, r.dyy + 5, FS_VALUE, value, g_theme.text, vw + 1);
    if(dot) disc((float)vx - 11.0f, (float)r.dyy + 13.5f, 4.0f, dot, 255);
    const int d0 = r.x + lw + 10, d1 = vx - (dot ? 24 : 10);
    if(named && L().rule != 0 && d1 - d0 > 20){ int n = (d1 - d0) / 5; dots(d1 - n * 5, r.dyy + 18, n, g_theme.text, g_theme.dark ? 70 : 80); }
    if(sub){ int sw = k_min(TextWidth(FS_SUB, sub), r.w); TextFit(r.x + r.w - sw, r.dyy + 25, FS_SUB, sub, g_theme.text2, sw + 1); }
}

// toggle
static void draw_switch(uint32_t id, int tx, int ty, bool v, bool hover, bool pressed){
    const Theme& t = g_theme;
    float pos = f_clamp(Spring(id ^ 1u, v ? 1.0f : 0.0f, 1), -0.12f, 1.12f);
    float col = f_clamp(Spring(id ^ 2u, v ? 1.0f : 0.0f, 0), 0, 1);
    float st = f_clamp(Spring(id ^ 3u, pressed ? 1.0f : 0.0f, 0), 0, 1);
    float hv = f_clamp(Spring(id ^ 4u, hover ? 1.0f : 0.0f, 0), 0, 1);
    const int W = 38, H = 22;
    const int on = (int)(col * 255.0f);
    switch(L().ctl){
    case 1: {                                   // press: a square block that slides in an ink frame
        fill_round(tx, ty, W, H, 3, t.text, 255);
        fill_round(tx + 2, ty + 2, W - 4, H - 4, 1, mix(mix(t.bg, t.hover, (int)(hv * 255)), t.accent, on), 255);
        int kx = tx + 4 + (int)(pos * 16.0f + 0.5f);
        fill_round(kx, ty + 4, 14, H - 8, 1, mix(t.text, t.on_accent, on), 255);
        break;
    }
    case 2: {                                   // still: a ring and a dot, the dot fills
        stroke_round(tx, ty, W, H, 11, mix(t.text2, t.accent, on), 230);
        float cx = (float)tx + 11.0f + pos * 16.0f, cy = (float)ty + 11.0f;
        disc(cx, cy, 5.5f + col * 1.5f + hv * 0.7f, mix(t.text2, t.accent, on), 255);
        if(on < 250) disc(cx, cy, 4.2f + hv * 0.7f, t.bg, 255 - on);
        break;
    }
    case 3: {                                   // signal: the line is open or closed
        fill_round(tx, ty, W, H, 11, t.text, 255);
        fill_round(tx + 2, ty + 2, W - 4, H - 4, 9, mix(t.bg, t.accent, on), 255);
        float cx = (float)tx + 11.0f + pos * 16.0f;
        disc(cx, (float)ty + 11.0f, 8.0f, t.text, 255);
        disc(cx, (float)ty + 11.0f, 4.0f + hv, t.bg, 255);
        break;
    }
    case 4: {                                   // sorbet: an enamel badge in a rim
        fill_round(tx, ty + 2, W, H, 11, t.text, 255);
        fill_round(tx, ty, W, H, 11, t.text, 255);
        fill_round(tx + 2, ty + 2, W - 4, H - 4, 9, mix(t.bg, t.accent, on), 255);
        float cx = (float)tx + 11.0f + pos * 16.0f;
        disc(cx, (float)ty + 11.0f, 9.0f, t.text, 255);
        disc(cx, (float)ty + 11.0f, 7.4f, mix(t.dark ? 0xFFFFF6DDu : 0xFFFFFFFFu, t.focus, (int)(hv * 40)), 255);
        break;
    }
    case 5: {                                   // observatory: a brass bead on an engraved track
        fill_round(tx, ty + 6, W, 10, 5, mix(mix(t.bg, t.text, 40), t.accent, on), 255);
        stroke_round(tx, ty + 6, W, 10, 5, t.focus, 160);
        float cx = (float)tx + 9.0f + pos * 20.0f;
        disc(cx, (float)ty + 11.0f, 9.0f, t.focus, 255);
        disc(cx, (float)ty + 11.0f, 7.4f, mix(t.bg, t.focus, (int)(40 + hv * 50)), 255);
        fill_round((int)cx, ty + 6, 1, 10, 0, t.focus, 255);
        break;
    }
    default: {
        uint32_t off = mix(t.track, t.text3, (int)(hv * 70.0f));
        fill_round(tx, ty, W, H, 11, mix(off, t.accent, on), 255);
        float kw = 18.0f + st * 5.0f;
        float kx = (float)tx + 2.0f + pos * ((float)(W - 4) - kw);
        if(st < 0.02f) disc(kx + 9.0f, (float)ty + 11.0f, 9.0f, t.knob, 255);
        else fill_round((int)(kx + 0.5f), ty + 2, (int)(kw + 0.5f), 18, 9, t.knob, 255);
        break;
    }
    }
}
bool Toggle(const char* label, bool* v, const char* sub, int state){
    const bool fixed = state == 2;
    KRow r = row_begin(label, sub, !fixed, 0);
    const int TW = 38, TH = 22;
    if(C.pass == P_EVENT){
        if(fixed) return false;
        if(C.ev == EV_DOWN && pt_in(C.ev_x, C.ev_y, r.x - 10, r.sy, r.w + 20, r.h)) C.active = r.id;
        if(ev_click_in(r.x - 10, r.sy, r.w + 20, r.h)){ *v = !*v; mark(true); return true; }
        if(ev_key_for(r)){
            int k = C.ev_key;
            if(k == K_ENTER || k == K_SPACE){ *v = !*v; mark(true); return true; }
            if(k == K_LEFT && *v){ *v = false; mark(true); return true; }
            if(k == K_RIGHT && !*v){ *v = true; mark(true); return true; }
        }
        return false;
    }
    if(C.pass != P_DRAW || !visible(r)) return false;
    int tx = r.x + r.w - TW, ty = r.dyy + (r.h - TH) / 2;
    row_chrome(r, !fixed, tx, ty, TW, TH, L().ctl == 1 ? 3 : TH / 2);
    row_label(r, label, sub, r.w - TW - 20, state != 0);
    const int was = C.alpha;
    if(fixed) C.alpha = was * 45 / 100;
    draw_switch(r.id, tx, ty, *v, r.hover && !fixed, C.active == r.id && C.down && r.hover);
    C.alpha = was;
    return false;
}

// the track and the knob of a slider, frac 0..1. grow: 0 rest, 1 held
static void draw_track(int sx, int cy, int sw, float pos, float grow, bool dim){
    const Theme& t = g_theme;
    const int fw = (int)(pos * (float)sw + 0.5f);
    const float kx = (float)sx + pos * (float)sw;
    const uint32_t ac = dim ? t.text3 : t.accent;
    switch(L().ctl){
    case 1:
        fill_round(sx, cy - 4, sw, 8, 1, t.text, 255);
        fill_round(sx + 2, cy - 2, sw - 4, 4, 0, t.bg, 255);
        if(fw > 4) fill_round(sx + 2, cy - 2, fw - 4, 4, 0, ac, 255);
        fill_round((int)kx - 5, cy - 7, 14, 20, 2, t.text, 255);
        fill_round((int)kx - 7, cy - 10, 14, 20, 2, t.text, 255);
        fill_round((int)kx - 5, cy - 8, 10, 16, 1, mix(t.bg, ac, (int)(80 + grow * 175)), 255);
        break;
    case 2:
        fill_round(sx, cy - 1, sw, 1, 0, t.text2, 130);
        if(fw > 0) fill_round(sx, cy - 1, fw, 2, 0, ac, 255);
        disc(kx, (float)cy, 7.5f + grow * 1.5f, ac, 255);
        disc(kx, (float)cy, 5.6f - grow * 3.0f, t.bg, 255);
        break;
    case 3:
        fill_round(sx, cy - 3, sw, 6, 3, mix(t.bg, t.text, 60), 255);
        if(fw > 0) fill_round(sx, cy - 3, fw, 6, 3, ac, 255);
        disc(kx, (float)cy, 9.0f + grow, t.text, 255);
        disc(kx, (float)cy, 5.6f, t.bg, 255);
        break;
    case 4:
        fill_round(sx, cy - 5, sw, 11, 5, t.text, 255);
        fill_round(sx + 2, cy - 3, sw - 4, 7, 3, t.bg, 255);
        if(fw > 6) fill_round(sx + 2, cy - 3, fw - 2, 7, 3, ac, 255);
        disc(kx, (float)cy + 2.0f, 10.5f, t.text, 255);
        disc(kx, (float)cy, 10.5f + grow, t.text, 255);
        disc(kx, (float)cy, 8.6f + grow, t.dark ? 0xFFFFF6DDu : 0xFFFFFFFFu, 255);
        break;
    case 5:
        for(int i = 0; i <= 20; i++) fill_round(sx + i * (sw - 1) / 20, cy + 5, 1, i % 5 == 0 ? 6 : 3, 0, t.focus, i % 5 == 0 ? 210 : 120);
        fill_round(sx, cy - 1, sw, 2, 0, mix(t.bg, t.text, 70), 255);
        if(fw > 0) fill_round(sx, cy - 1, fw, 2, 0, ac, 255);
        fill_round((int)kx - 3, cy - 10, 6, 18, 2, t.focus, 255);
        fill_round((int)kx - 1, cy - 8, 1, 14, 0, t.bg, 200);
        break;
    default:
        fill_round(sx, cy - 2, sw, 4, 2, t.track, 255);
        if(fw > 0) fill_round(sx, cy - 2, fw, 4, 2, ac, 255);
        if(grow > 0.6f) disc(kx, (float)cy, 13.0f * grow, ac, 46);
        disc(kx, (float)cy, 8.5f + grow * 1.5f, t.dark ? t.knob : mix(0xFFFFFFFFu, 0xFF000000u, 105), 255);
        disc(kx, (float)cy, 7.7f + grow * 1.5f, t.knob, 255);
        break;
    }
}
int TabX(){ return k_clamp(C.row_w * 36 / 100, 130, 220); }

// slider
bool Slider(const char* label, int* v, int lo, int hi, int step, const char* value_text, const char* sub){
    KRow r = row_begin(label, sub, true, 0);
    if(C.pass == P_LAYOUT || C.pass == P_SEARCH) return false;
    if(hi <= lo) hi = lo + 1;
    if(step < 1) step = 1;
    int vw = 64;
    if(value_text) vw = k_clamp((TextWidth(FS_VALUE, value_text) + 31) / 32 * 32, 64, r.w / 4);   // in steps, so the tracks on a page end together
    const int tab = label && label[0] && !same_name(label) ? TabX() : 0;
    const int sx = r.x + tab + 8, sw = k_max(60, r.w - tab - 8 - vw - 20);
    auto val_at = [&](int px) -> int {
        int rel = px - sx; rel = k_clamp(rel, 0, sw);
        int raw = lo + (int)(((long long)rel * (hi - lo) + sw / 2) / sw);
        int s = lo + ((raw - lo + step / 2) / step) * step;
        return k_clamp(s, lo, hi);
    };
    if(C.pass == P_EVENT){
        bool in_track = pt_in(C.ev_x, C.ev_y, sx - 12, r.sy, sw + 24, r.h);
        if(C.ev == EV_DOWN && !C.consumed && in_track){
            C.active = r.id; C.down_id = r.id; C.down_ms = C.now;
            C.focus = r.fidx;
            int nv = val_at(C.ev_x);
            C.consumed = true;
            if(nv != *v){ *v = nv; C.changed = true; return true; }
            return false;
        }
        if(C.ev == EV_MOVE && C.active == r.id){
            int nv = val_at(C.ev_x);
            if(nv != *v){ *v = nv; C.changed = true; C.consumed = true; return true; }
            return false;
        }
        if(C.ev == EV_UP && C.active == r.id){ C.active = 0; mark(true); return true; }
        if(ev_click_in(sx - 12, r.sy, sw + 24, r.h)){
            if(C.down_id == r.id){ C.consumed = true; return false; }
            *v = val_at(C.ev_x); mark(true); return true;
        }
        if(ev_key_for(r)){
            int big = (hi - lo) / 20; if(big < step) big = step;
            big = ((big + step - 1) / step) * step;
            int k = C.ev_key, nv = *v;
            if(k == K_LEFT) nv -= big; else if(k == K_RIGHT) nv += big; else return false;
            nv = k_clamp(nv, lo, hi);
            C.consumed = true;
            if(nv != *v){ *v = nv; C.changed = true; C.committed = true; return true; }
        }
        return false;
    }
    if(!visible(r)) return false;
    float frac = f_clamp((float)(*v - lo) / (float)(hi - lo), 0, 1);
    bool dragging = C.active == r.id && C.down;
    int cy = r.dyy + r.h / 2;
    row_chrome(r, false, sx - 8, cy - 11, sw + 16, 22, k_min(L().r, 11));
    if(label && label[0]) row_label(r, label, sub, tab - 10);
    float pos = f_clamp(SpringSeed(r.id ^ 1u, frac, dragging ? 0 : 3, 0.0f), 0, 1);
    if(dragging) pos = frac;
    bool hov = r.hover && pt_in(C.mx, C.my, sx - 12, r.sy, sw + 24, r.h);
    float grow = f_clamp(Spring(r.id ^ 2u, dragging ? 1.0f : (hov ? 0.4f : 0.0f), 0), 0, 1.1f);
    draw_track(sx, cy, sw, pos, grow, false);
    char nb[16];
    const char* vt = value_text;
    if(!vt){ IntToStr(*v, nb, 16); vt = nb; }
    int tw = k_min(TextWidth(FS_VALUE, vt), vw);
    TextFit(r.x + r.w - tw, r.dyy + (r.h - 17) / 2, FS_VALUE, vt, g_theme.text, vw);
    return false;
}

// one compact mixer row (mixer): app icon, name, state, volume slider with a
// live level meter under it, and a mute button. Returns 1 = volume changed
// (Committed() tells when the drag ended), 2 = mute toggled.
struct AppGlyphOps {
    void round(int x, int y, int w, int h, int r, uint32_t c){ fill_round(x, y, w, h, r, c, 255); }
    void disc(int cx, int cy, int r, uint32_t c){ SKit::disc((float)cx, (float)cy, (float)r, c, 255); }
    void text(int x, int y, float px, const char* s, uint32_t c){ SettingsUI::Text(x, y, px, s, c, true); }
};
int AppVolume(const char* name, int* vol, bool* muted, int peak, bool playing){
    KRow r = row_begin(name, nullptr, true, 58);
    if(C.pass == P_LAYOUT || C.pass == P_SEARCH) return 0;
    const int BW = 34, BH = 28;
    const int bx = r.x + r.w - BW, tab = TabX();
    const int sx = r.x + tab + 8, sw = k_max(60, bx - 20 - 44 - sx);
    auto val_at = [&](int px) -> int {
        int rel = px - sx; rel = k_clamp(rel, 0, sw);
        return k_clamp((int)(((long long)rel * 100 + sw / 2) / sw), 0, 100);
    };
    if(C.pass == P_EVENT){
        if(ev_click_in(bx, r.sy + (r.h - BH) / 2, BW, BH)){ *muted = !*muted; mark(true); return 2; }
        bool in_track = pt_in(C.ev_x, C.ev_y, sx - 12, r.sy, sw + 24, r.h);
        if(C.ev == EV_DOWN && !C.consumed && in_track){
            C.active = r.id; C.down_id = r.id; C.down_ms = C.now;
            int nv = val_at(C.ev_x);
            C.consumed = true;
            if(nv != *vol){ *vol = nv; C.changed = true; return 1; }
            return 0;
        }
        if(C.ev == EV_MOVE && C.active == r.id){
            int nv = val_at(C.ev_x);
            if(nv != *vol){ *vol = nv; C.changed = true; C.consumed = true; return 1; }
            return 0;
        }
        if(C.ev == EV_UP && C.active == r.id){ C.active = 0; mark(true); return 1; }
        if(ev_click_in(sx - 12, r.sy, sw + 24, r.h)){ C.consumed = true; return 0; }
        if(ev_key_for(r)){
            int k = C.ev_key, nv = *vol;
            if(k == K_LEFT) nv -= 5; else if(k == K_RIGHT) nv += 5;
            else if(k == K_ENTER || k == K_SPACE){ *muted = !*muted; mark(true); return 2; }
            else return 0;
            nv = k_clamp(nv, 0, 100);
            C.consumed = true;
            if(nv != *vol){ *vol = nv; C.changed = true; C.committed = true; return 1; }
        }
        return 0;
    }
    if(!visible(r)) return 0;
    const Theme& t = T();
    const int dy = r.dyy, cy = dy + 25;
    row_chrome(r, false, sx - 6, cy - 11, sw + 12, 22, 11);
    AppGlyphOps ops;
    MixerGlyph::Draw(ops, name, r.x, dy + 14, 30);
    TextFit(r.x + 42, dy + (playing ? 20 : 20), FS_LABEL, name, t.text, tab - 50);
    bool drag = C.active == r.id && C.down;
    float pos = f_clamp(SpringSeed(r.id ^ 1u, (float)*vol / 100.0f, 3, 0.0f), 0.0f, 1.0f);
    if(drag) pos = (float)*vol / 100.0f;
    draw_track(sx, cy, sw, pos, f_clamp(Spring(r.id ^ 2u, drag ? 1.0f : 0.0f, 0), 0, 1), *muted);
    // what it plays right now, a hair line under the slider
    int pw = *muted ? 0 : sw * k_clamp(peak, 0, 100) / 100;
    fill_round(sx, dy + 44, sw, 2, 1, t.track, 160);
    if(pw > 1) fill_round(sx, dy + 44, pw, 2, 1, peak >= 90 ? t.danger : t.success, 255);
    char vt[16];
    if(*muted) StrCpy(vt, "Off", 16); else IntToStr(*vol, vt, 16);
    Text(bx - 14 - TextWidth(FS_VALUE, vt), cy - 9, FS_VALUE, vt, *muted ? t.text2 : t.text);
    int mby = dy + (r.h - BH) / 2 - 3;
    bool bh = r.hover && pt_in(C.mx, C.my, bx, r.sy + (r.h - BH) / 2, BW, BH);
    uint32_t ink = CtlBox(bx, mby, BW, BH, *muted ? 1 : 0, Spring(r.id ^ 7u, bh ? 1.0f : 0.0f, 0), 0);
    Icon(IC_SOUND, bx + 9, mby + 6, 16, ink, 255);
    if(*muted) Line((float)bx + 9, (float)mby + 6, (float)bx + 25, (float)mby + 22, 1.8f, ink);
    return 0;
}

// segmented
// whether what is laid out next is inside the visible part of the page
bool OnScreen(){
    int y = C.origin_y + C.y + C.dy;
    return C.pass == P_DRAW && y < C.view_y + C.view_h && y + 120 > C.view_y;
}

bool Segmented(const char* label, const char* const* items, int n, int* sel, const char* sub){
    KRow r = row_begin(label, sub, true, 0);
    if(n < 1 || C.pass == P_LAYOUT || C.pass == P_SEARCH) return false;
    int segw = 0;
    for(int i = 0; i < n; i++) segw = k_max(segw, TextW(13.5f, items[i], 1) + 26);
    int lw = label && label[0] ? TextWidth(FS_LABEL, label) + 24 : 0;
    int maxseg = (r.w - lw) / n;
    if(segw > maxseg) segw = k_max(40, maxseg);
    const int H = 30, W = segw * n;
    const int sx = r.x + r.w - W;
    int sy = r.sy + (r.h - H) / 2;
    if(C.pass == P_EVENT){
        for(int i = 0; i < n; i++)
            if(ev_click_in(sx + i * segw, sy - 4, segw, H + 8)){
                C.consumed = true;
                if(*sel != i){ *sel = i; mark(true); return true; }
                return false;
            }
        if(ev_key_for(r)){
            int k = C.ev_key, nv = *sel;
            if(k == K_LEFT) nv--; else if(k == K_RIGHT || k == K_SPACE || k == K_ENTER) nv++; else return false;
            if(k == K_SPACE || k == K_ENTER){ if(nv >= n) nv = 0; }
            nv = k_clamp(nv, 0, n - 1);
            C.consumed = true;
            if(nv != *sel){ *sel = nv; mark(true); return true; }
        }
        return false;
    }
    if(!visible(r)) return false;
    const Theme& t = g_theme;
    sy = r.dyy + (r.h - H) / 2;
    const int R = k_min(L().r, 15), style = L().ctl;
    row_chrome(r, false, sx, sy, W, H, R);
    if(label && label[0]) row_label(r, label, sub, sx - r.x - 16);
    float p = Spring(r.id ^ 1u, (float)k_clamp(*sel, 0, n - 1), 1);
    int px = sx + (int)(p * (float)segw + 0.5f);
    uint32_t on_ink = t.text;
    if(style == 1 || style == 3 || style == 4){
        if(style == 4) fill_round(sx, sy + 2, W, H, R, t.text, 255);
        fill_round(sx, sy, W, H, R, t.text, 255);
        fill_round(sx + 2, sy + 2, W - 4, H - 4, R > 2 ? R - 2 : 0, style == 4 ? t.card : t.bg, 255);
        PushClip(sx + 2, sy + 2, W - 4, H - 4);
        fill_round(px + (style == 4 ? 3 : 0), sy + (style == 4 ? 4 : 0), segw - (style == 4 ? 6 : 0), H - (style == 4 ? 8 : 0), style == 4 ? 11 : 0, style == 4 ? t.press : t.text, 255);
        PopClip();
        on_ink = style == 4 ? t.text : t.bg;
        if(style != 4) for(int i = 1; i < n; i++) fill_round(sx + i * segw - 1, sy + 2, 2, H - 4, 0, t.text, 255);
    } else if(style == 2){                      // still: words, the chosen one underlined by its dot
        disc((float)px + (float)segw * 0.5f, (float)sy + H - 1.0f, 2.2f, t.focus, 255);
    } else if(style == 5){
        stroke_round(sx, sy, W, H, R, t.focus, 120);
        fill_round(px + 1, sy + 1, segw - 2, H - 2, 2, t.press, 255);
        fill_round(px + 8, sy + H - 3, segw - 16, 2, 0, t.focus, 255);
    } else {
        fill_round(sx, sy, W, H, R, t.field, 255);
        fill_round(px + 2, sy + 2, segw - 4, H - 4, R > 2 ? R - 2 : 0, t.dark ? mix(t.field, 0xFFFFFFFFu, 34) : 0xFFFFFFFFu, 255);
        if(!t.dark) stroke_round(px + 2, sy + 2, segw - 4, H - 4, R > 2 ? R - 2 : 0, 0xFF000000u, 22);
    }
    for(int i = 0; i < n; i++){
        int cx = sx + i * segw;
        bool hov = r.hover && pt_in(C.mx, C.my, cx, r.sy + (r.h - H) / 2, segw, H);
        float near = 1.0f - f_clamp(f_abs(p - (float)i), 0.0f, 1.0f);
        uint32_t tc = mix(hov ? t.text : t.text2, on_ink, (int)(near * 255.0f));
        int tw = TextW(13.5f, items[i], 1), maxw = segw - 10;
        TextFit(cx + (segw - k_min(tw, maxw)) / 2, sy + 6, 13.5f, items[i], tc, maxw, true);
    }
    return false;
}

// dropdown
bool Dropdown(const char* label, const char* const* items, int n, int* sel, const char* sub){
    KRow r = row_begin(label, sub, true, 0);
    if(C.pass == P_LAYOUT || C.pass == P_SEARCH) return false;
    int cur = (*sel >= 0 && *sel < n) ? *sel : 0;
    int maxt = 0;
    for(int i = 0; i < n; i++) maxt = k_max(maxt, TextWidth(FS_VALUE, items[i]));
    int lw = TextWidth(FS_LABEL, label);
    int bw = k_clamp(maxt + 44, 100, k_max(100, r.w - lw - 24));
    const int H = 30, bx = r.x + r.w - bw;
    int by = r.sy + (r.h - H) / 2;
    if(C.pass == P_EVENT){
        if(C.ev == EV_PICK && C.pick_id == r.id){
            C.consumed = true;
            if(C.pick_index >= 0 && C.pick_index < n && C.pick_index != *sel){ *sel = C.pick_index; mark(true); return true; }
            return false;
        }
        if(C.ev == EV_DOWN && pt_in(C.ev_x, C.ev_y, bx, by, bw, H)) C.active = r.id;
        if(ev_key_for(r) && (C.ev_key == K_LEFT || C.ev_key == K_RIGHT)){
            int nv = k_clamp(cur + (C.ev_key == K_RIGHT ? 1 : -1), 0, n - 1);
            C.consumed = true;
            if(nv != *sel && n > 0){ *sel = nv; mark(true); return true; }
            return false;
        }
        if(ev_click_in(bx, by, bw, H) || (ev_key_for(r) && (C.ev_key == K_ENTER || C.ev_key == K_SPACE))){
            C.consumed = true;
            pop_open(r.id, bx, by, bw, H, items, n, cur);
        }
        return false;
    }
    if(C.pop.open && C.pop.id == r.id){ C.pop.ax = bx; C.pop.ay = by; C.pop.aw = bw; C.pop.ah = H; }
    if(!visible(r)) return false;
    by = r.dyy + (r.h - H) / 2;
    row_chrome(r, false, bx, by, bw, H, k_min(L().r, 15));
    row_label(r, label, sub, bx - r.x - 14);
    bool hov = r.hover && pt_in(C.mx, C.my, bx, r.sy + (r.h - H) / 2, bw, H);
    bool open = C.pop.open && C.pop.id == r.id;
    float hv = Spring(r.id ^ 1u, (hov || open) ? 1.0f : 0.0f, 0);
    CtlBox(bx, by, bw, H, 0, hv, 0);
    TextFit(bx + 12, by + 6, FS_VALUE, n > 0 ? items[cur] : "", g_theme.text, bw - 40);
    Icon(IC_CHEV_UD, bx + bw - 25, by + 7, 16, g_theme.text2, 255);
    return false;
}

// one button body with its springs, shared by the button rows
static bool button_at(uint32_t id, bool focus, int bx, int sy, int dyy, int bw, int H, const char* text, int kind){
    if(C.pass == P_EVENT){
        if(C.ev == EV_DOWN && pt_in(C.ev_x, C.ev_y, bx, sy, bw, H)) C.active = id;
        if(ev_click_in(bx, sy, bw, H) || (C.ev == EV_KEY && !C.consumed && focus && (C.ev_key == K_ENTER || C.ev_key == K_SPACE))){ mark(true); return true; }
        return false;
    }
    if(C.pass != P_DRAW) return false;
    bool hov = C.pointer_ok && pt_in(C.mx, C.my, bx, sy, bw, H);
    float hv = Spring(id ^ 1u, hov ? 1.0f : 0.0f, 0);
    float pv = Spring(id ^ 2u, hov && C.down && C.active == id ? 1.0f : 0.0f, 0);
    int in = L().ctl == 1 || L().ctl == 4 ? (int)(f_clamp(pv, 0, 1) * 2.0f + 0.5f) : 0;
    focus_ring(id, focus && C.focus_visible, bx, dyy, bw, H, k_min(L().r, H / 2));
    uint32_t ink = CtlBox(bx + (L().ctl == 1 ? in : 0), dyy + in, bw, H, kind, hv, pv);
    int tw = TextW(14.0f, text, 1);
    TextFit(bx + (bw - k_min(tw, bw - 12)) / 2 + (L().ctl == 1 ? in : 0), dyy + in + (H - 18) / 2, 14.0f, text, ink, bw - 12, true);
    return false;
}
static int button_w(const char* s){ return k_max(64, TextW(14.0f, s, 1) + 28); }

// button
bool Button(const char* label, const char* button_text, int kind, const char* sub){
    KRow r = row_begin(label, sub, true, 0);
    if(C.pass == P_LAYOUT || C.pass == P_SEARCH) return false;
    const int bw = button_w(button_text), H = 30, bx = r.x + r.w - bw;
    if(C.pass == P_DRAW){
        if(!visible(r)) return false;
        row_chrome(r, false, 0, 0, 0, 0, 0);
        row_label(r, label, sub, bx - r.x - 16);
    }
    return button_at(r.id, r.focus, bx, r.sy + (r.h - H) / 2, r.dyy + (r.h - H) / 2, bw, H, button_text, kind);
}
int Buttons(const char* const* texts, const int* kinds, int n, bool left){
    C.y += 6;
    int hit = -1;
    const int H = 30, y = C.y;
    int total = 0;
    for(int i = 0; i < n; i++) total += button_w(texts[i]) + (i ? 10 : 0);
    int bx = left ? C.row_x : C.row_x + C.row_w - total;
    for(int i = 0; i < n; i++){
        uint32_t id = Hash(texts[i], cur_seed() ^ 0xB0770u);
        int bw = button_w(texts[i]), f = C.focus_count++;
        if(C.pass == P_EVENT && C.ev == EV_CLICK && pt_in(C.ev_x, C.ev_y, bx, C.origin_y + y, bw, H)) C.focus = f;
        bool focus = f == C.focus;
        if(focus){ C.focus_id = id; C.focus_y0 = y; C.focus_y1 = y + H; }
        if(button_at(id, focus, bx, C.origin_y + y, C.origin_y + y + C.dy, bw, H, texts[i], kinds ? kinds[i] : BTN_SECONDARY)) hit = i;
        bx += bw + 10;
    }
    C.y += H + 10;
    C.row_in_group++;
    return hit;
}

// nav row
bool Nav(const char* label, const char* value, const char* sub){
    KRow r = row_begin(label, sub, true, 0);
    if(C.pass == P_EVENT){
        if(C.ev == EV_DOWN && pt_in(C.ev_x, C.ev_y, r.x - 10, r.sy, r.w + 20, r.h)) C.active = r.id;
        if(ev_click_in(r.x - 10, r.sy, r.w + 20, r.h) || (ev_key_for(r) && (C.ev_key == K_ENTER || C.ev_key == K_SPACE || C.ev_key == K_RIGHT))){
            mark(true); return true;
        }
        return false;
    }
    if(C.pass != P_DRAW || !visible(r)) return false;
    row_chrome(r, true, r.x - 8, r.dyy + 4, r.w + 16, r.h - 8, k_min(L().r, 10));
    float hv = Spring(r.id ^ 9u, r.hover ? 1.0f : 0.0f, 1);
    Icon(IC_CHEV_R, r.x + r.w - 14 + (int)(hv * 3.0f), r.dyy + (r.h - 16) / 2, 16, g_theme.text2, 255);
    int vw = value ? k_min(TextWidth(FS_VALUE, value), r.w / 2) : 0;
    if(value) TextFit(r.x + r.w - 22 - vw, r.dyy + (r.h - 17) / 2, FS_VALUE, value, g_theme.text2, vw + 1);
    row_label(r, label, sub, r.w - 44 - vw);
    return false;
}

// network row: a nav row with signal bars, a lock and a check
// bars 0..4. clicking anywhere on the row returns true.
bool NetRow(const char* label, int bars, bool locked, bool connected, const char* sub){
    KRow r = row_begin(label, sub, true, 0);
    if(C.pass == P_EVENT){
        if(C.ev == EV_DOWN && pt_in(C.ev_x, C.ev_y, r.x - 10, r.sy, r.w + 20, r.h)) C.active = r.id;
        if(ev_click_in(r.x - 10, r.sy, r.w + 20, r.h) || (ev_key_for(r) && (C.ev_key == K_ENTER || C.ev_key == K_SPACE || C.ev_key == K_RIGHT))){
            mark(true); return true;
        }
        return false;
    }
    if(C.pass != P_DRAW || !visible(r)) return false;
    row_chrome(r, true, r.x - 8, r.dyy + 4, r.w + 16, r.h - 8, k_min(L().r, 10));
    int cy = r.dyy + r.h / 2, x = r.x + r.w - 20;
    bars = k_clamp(bars, 0, 4);
    for(int i = 0; i < 4; i++){
        int bh = 5 + i * 3;
        fill_round(x + i * 5, cy + 7 - bh, 3, bh, 1, i < bars ? g_theme.text : g_theme.text3, i < bars ? 255 : 90);
    }
    if(locked){ x -= 24; Icon(IC_LOCK, x, cy - 8, 16, g_theme.text2, 255); }
    if(connected){ x -= 24; Icon(IC_CHECK, x, cy - 8, 16, g_theme.accent, 255); }
    row_label(r, label, sub, x - r.x - 14);
    return false;
}

// text field
void EditNext(){ C.edit_next = true; C.edit_id = 0; }
bool TextField(const char* label, char* buf, int cap, const char* placeholder, int flags){
    KRow r = row_begin(label, nullptr, true, 0);
    // a field that a press just opened has the keyboard at once: typed blind, a password went to the search
    if(C.edit_next && C.pass == P_LAYOUT){
        C.edit_next = false; C.edit_id = r.id; C.edit_ms = C.now; C.focus = r.fidx;
        if(flags & FIELD_PASSWORD) C.pw_ms = C.now;
    }
    if(C.edit_id == r.id) C.edit_seen = true;
    if(C.pass == P_LAYOUT || C.pass == P_SEARCH) return false;
    const int H = 30, tab = label && label[0] ? TabX() : 0;
    const int fx = r.x + tab, fw = k_min(r.w - tab, 360);
    int len = k_len(buf);
    if(C.pass == P_EVENT){
        if(ev_click_in(r.x, r.sy, r.w, r.h)){
            C.edit_id = r.id; C.edit_ms = C.now; C.consumed = true;
            if(flags & FIELD_PASSWORD) C.pw_ms = C.now;
            return false;
        }
        bool editing = C.edit_id == r.id;
        if(C.ev == EV_KEY && !C.consumed && (editing || r.focus)){
            int k = C.ev_key;
            if(!editing){
                if(k == K_ENTER || k == K_SPACE){ C.edit_id = r.id; C.edit_ms = C.now; C.consumed = true; return false; }
                if(k < 32 || k > 126) return false;
                C.edit_id = r.id;
            }
            C.edit_ms = C.now;
            if(flags & FIELD_PASSWORD) C.pw_ms = C.now;
            // copy, cut, paste. a password field gives nothing away
            if(const int a = FieldClip::Action(k, (kui::ModsHeld() & kui::M_CTRL) != 0, (kui::ModsHeld() & kui::M_SHIFT) != 0, kui::K_INS)){
                C.consumed = true;
                if(a == FieldClip::PASTE){
                    const int n = FieldClip::Append(buf, cap, len, kui::Clipboard::GetText());
                    if(n != len){ C.changed = true; return true; }
                    return false;
                }
                if(flags & FIELD_PASSWORD) return false;
                kui::Clipboard::SetText(buf);
                if(a == FieldClip::CUT && len){ buf[0] = 0; C.changed = true; return true; }
                return false;
            }
            if(k == K_ESC){ C.edit_id = 0; C.consumed = true; return false; }
            if(k == K_ENTER){ C.consumed = true; C.changed = true; C.committed = true; C.submitted = true; return true; }
            if(k == K_BS){ C.consumed = true; if(len > 0){ FieldClip::Back(buf, len); C.changed = true; return true; } return false; }
            if(k >= 32 && k <= 126){
                C.consumed = true;
                if(len < cap - 1){ buf[len] = (char)k; buf[len + 1] = 0; C.changed = true; return true; }
            }
        }
        return false;
    }
    if(!visible(r)) return false;
    int fy = r.dyy + (r.h - H) / 2;
    bool editing = C.edit_id == r.id;
#if !defined(KUI_BACKEND_WAYLAND)
    if (flags & FIELD_PASSWORD) KCast::AddSensitiveRect(fx, fy, fw, H);
#endif
    const int R = k_min(L().r, 15);
    row_chrome(r, false, 0, 0, 0, 0, 0);
    if(tab) row_label(r, label, nullptr, tab - 10);
    float ev = f_clamp(Spring(r.id ^ 1u, editing || (r.focus && C.focus_visible) ? 1.0f : 0.0f, 0), 0, 1);
    fill_round(fx, fy, fw, H, R, mix(g_theme.field, g_theme.bg, (int)(ev * 200.0f)), 255);
    stroke_round(fx, fy, fw, H, R, mix(g_theme.field_line, g_theme.accent, (int)(ev * 255.0f)), 255);
    if(L().ctl == 1 || L().ctl == 3 || L().ctl == 4) stroke_round(fx + 1, fy + 1, fw - 2, H - 2, R > 1 ? R - 1 : 0, mix(g_theme.text, g_theme.accent, (int)(ev * 255.0f)), 255);
    else if(ev > 0.02f) stroke_round(fx + 1, fy + 1, fw - 2, H - 2, R > 1 ? R - 1 : 0, g_theme.accent, (int)(ev * 255.0f));
    char shown[96];
    int n = k_min(len, 95);
    PushClip(fx + 8, fy, fw - 16, H);
    int tx = fx + 11, tw = 0;
    if(flags & FIELD_PASSWORD){
        tw = n * 11;
        if(tw > fw - 26) tx = fx + fw - 15 - tw;
        for(int i = 0; i < n; i++) disc((float)(tx + i * 11) + 4.0f, (float)fy + 15.0f, 3.2f, g_theme.text, 255);
    } else {
        for(int i = 0; i < n; i++) shown[i] = buf[i];
        shown[n] = 0;
        tw = n ? FontTTF::MeasureText(FS_VALUE, shown, false) : 0;
        if(tw > fw - 26) tx = fx + fw - 15 - tw;     // keep the caret end visible
        if(n) Text(tx, fy + 6, FS_VALUE, shown, g_theme.text);
    }
    if(n == 0 && placeholder) Text(fx + 12, fy + 6, FS_VALUE, placeholder, g_theme.text3);
    if(editing){
        uint32_t el = C.now - C.edit_ms;
        bool on = el > 10000u || ((el / 530u) % 2u) == 0;
        if(el <= 10000u) Graphics::RequestFrameAt(C.now + 530u - (el % 530u));
        if(on) fill_round(tx + tw + 1, fy + 7, 2, 17, 1, g_theme.accent, 255);
    }
    PopClip();
    return false;
}

// swatches
bool Swatches(const char* label, const uint32_t* colors, int n, int* sel){
    KRow r = row_begin(label, nullptr, true, 0);
    if(C.pass == P_LAYOUT || C.pass == P_SEARCH) return false;
    const int SP = 32, RAD = 11;
    const int W = n * SP - (SP - 2 * RAD), sx = r.x + r.w - W;
    if(C.pass == P_EVENT){
        for(int i = 0; i < n; i++)
            if(ev_click_in(sx + i * SP - 5, r.sy + 4, SP, r.h - 8)){
                C.consumed = true;
                if(*sel != i){ *sel = i; mark(true); return true; }
                return false;
            }
        if(ev_key_for(r)){
            int k = C.ev_key, nv = *sel < 0 ? 0 : *sel;
            if(k == K_LEFT) nv--; else if(k == K_RIGHT) nv++; else return false;
            nv = k_clamp(nv, 0, n - 1); C.consumed = true;
            if(nv != *sel){ *sel = nv; mark(true); return true; }
        }
        return false;
    }
    if(!visible(r)) return false;
    row_chrome(r, false, sx - 4, r.dyy + 7, W + 8, r.h - 14, 14);
    row_label(r, label, nullptr, sx - r.x - 20);
    float cy = (float)r.dyy + (float)r.h * 0.5f;
    const bool sq = L().ctl == 1;
    for(int i = 0; i < n; i++){
        float cx = (float)(sx + i * SP + RAD);
        bool hov = r.hover && pt_in(C.mx, C.my, sx + i * SP - 5, r.sy + 4, SP, r.h - 8);
        float s = f_clamp(Spring(r.id ^ (0x100u + (uint32_t)i), i == *sel ? 1.0f : 0.0f, 1), 0, 1.2f);
        float h = Spring(r.id ^ (0x200u + (uint32_t)i), hov ? 1.0f : 0.0f, 0);
        float rr = (float)RAD - 1.0f + h * 1.5f - s * 2.5f;
        if(sq){
            int q = (int)(rr + 0.5f);
            if(s > 0.02f) stroke_round((int)cx - 12, (int)cy - 12, 24, 24, 2, g_theme.text, (int)(255 * f_min(s, 1)));
            fill_round((int)cx - q, (int)cy - q, q * 2, q * 2, 1, colors[i], 255);
            continue;
        }
        if(s > 0.02f){
            disc(cx, cy, (float)RAD + 2.0f * s, g_theme.text, (int)(255 * f_min(s, 1)));
            disc(cx, cy, (float)RAD + 0.4f * s, C.under, (int)(255 * f_min(s, 1)));
        }
        disc(cx, cy, rr, colors[i], 255);
    }
    return false;
}

// meter
void Meter(const char* label, const char* value, int pct, const char* sub){
    KRow r = row_begin(label, sub, false, sub ? 68 : 52);
    if(C.pass != P_DRAW || !visible(r)) return;
    pct = k_clamp(pct, 0, 100);
    int vw = value ? TextWidth(FS_VALUE, value) : 0;
    row_chrome(r, false, 0, 0, 0, 0, 0);
    TextFit(r.x, r.dyy + 9, FS_LABEL, label, r.hit_search ? g_theme.accent : g_theme.text, r.w - 20 - vw);
    if(value) Text(r.x + r.w - vw, r.dyy + 9, FS_VALUE, value, g_theme.text);
    float f = SpringSeed(r.id ^ 1u, (float)pct / 100.0f, 2, 0.0f);
    Bar(r.x, r.dyy + 33, r.w, 8, f_clamp(f, 0, 1), pct >= 90 ? g_theme.danger : g_theme.accent);
    if(sub) TextFit(r.x, r.dyy + 47, FS_SUB, sub, g_theme.text2, r.w);
}
void Bar(int x, int y, int w, int h, float f, uint32_t c){
    int style = L().ctl, r = style == 1 || style == 5 ? 0 : h / 2;
    if(style == 1 || style == 3 || style == 4){
        fill_round(x, y - 1, w, h + 2, r ? r + 1 : 0, g_theme.text, 255);
        fill_round(x + 2, y + 1, w - 4, h - 2, r ? r - 1 : 0, style == 4 ? g_theme.bg : C.under, 255);
        int fw = (int)(f * (float)(w - 4) + 0.5f);
        if(fw > 0) fill_round(x + 2, y + 1, fw, h - 2, r ? r - 1 : 0, c, 255);
        return;
    }
    fill_round(x, y, w, h, r, g_theme.track, style == 2 ? 130 : 255);
    int fw = (int)(f * (float)w + 0.5f);
    if(fw > 1) fill_round(x, y, fw, h, r, c, 255);
}

// tiles
bool Tiles(const char* const* names, int n, int* sel, int tw, int th, TilePaint paint){
    const int gap = 18;
    int avail = C.row_w;
    int per = k_max(1, (avail + gap) / (tw + gap));
    if(per > n) per = n;
    // the pictures use the whole width, so the last one ends where every control ends
    if(per > 1 && per < n){ int nw = (avail - (per - 1) * gap) / per; th = th * nw / tw; tw = nw; }
    int lines = (n + per - 1) / per;
    int cell_h = th + 36;
    KRow r = row_begin(names && n ? names[0] : "tiles", nullptr, true, 14 + lines * cell_h);
    if(C.query && C.query[0]) for(int i = 0; i < n; i++) if(Match(names[i], C.query)) C.search_hit = true;
    const int x0 = r.x;
    if(C.pass == P_EVENT){
        for(int i = 0; i < n; i++){
            int tx = x0 + (i % per) * (tw + gap), ty = r.sy + 14 + (i / per) * cell_h;
            if(ev_click_in(tx - 4, ty - 4, tw + 8, th + 30)){
                C.consumed = true;
                if(*sel != i){ *sel = i; mark(true); return true; }
                return false;
            }
        }
        if(ev_key_for(r)){
            int k = C.ev_key, nv = *sel < 0 ? 0 : *sel;
            if(k == K_LEFT) nv--; else if(k == K_RIGHT) nv++; else return false;
            nv = k_clamp(nv, 0, n - 1); C.consumed = true;
            if(nv != *sel){ *sel = nv; mark(true); return true; }
        }
        return false;
    }
    if(C.pass != P_DRAW || !visible(r)) return false;
    const Theme& t = g_theme;
    const int R = k_min(L().r, 10);
    for(int i = 0; i < n; i++){
        int tx = x0 + (i % per) * (tw + gap);
        int hty = r.sy + 14 + (i / per) * cell_h;
        int ty = hty + C.dy;
        if(ty + cell_h < C.view_y || ty > C.view_y + C.view_h) continue;
        bool hov = r.hover && pt_in(C.mx, C.my, tx - 4, hty - 4, tw + 8, th + 30);
        float hv = Spring(r.id ^ (0x300u + (uint32_t)i), hov ? 1.0f : 0.0f, 0);
        float s = f_clamp(Spring(r.id ^ (0x400u + (uint32_t)i), i == *sel ? 1.0f : 0.0f, 0), 0, 1);
        PushClip(tx, ty, tw, th);
        if(paint) paint(i, tx, ty, tw, th);
        mask_corners(tx, ty, tw, th, R, C.under);
        PopClip();
        stroke_round(tx, ty, tw, th, R, mix(mix(C.under, t.text, 60), t.text, (int)(f_min(hv, 1.0f) * 160)), 255);
        if(s > 0.02f){
            int a = (int)(s * 255.0f), g = (int)((1.0f - s) * 4.0f);
            uint32_t c = r.focus && C.focus_visible ? t.focus : t.accent;
            for(int k = 2; k < 5; k++) stroke_round(tx - k - g, ty - k - g, tw + 2 * (k + g), th + 2 * (k + g), R + k + g, c, k == 2 ? a * 2 / 3 : a);
        }
        TextFit(tx + 1, ty + th + 10, 13.5f, names[i], mix(t.text2, t.text, (int)(f_min(s + hv, 1.0f) * 255)), tw, i == *sel);
    }
    return false;
}

Rect Custom(int h, bool separator){
    int save = C.last_kind;
    if(!separator) C.last_kind = LAST_NONE;
    KRow r = row_begin("~custom", nullptr, false, h);
    if(!separator && save != LAST_NONE) C.last_kind = LAST_SET;
    Rect out = { 0, 0, 0, 0 };
    if((C.pass == P_DRAW && visible(r)) || C.pass == P_EVENT){ out.x = r.x; out.y = C.pass == P_DRAW ? r.dyy : r.sy; out.w = r.w; out.h = r.h; }
    return out;
}
// the whole width of the sheet, outside any section
Rect Wide(int h, bool close){
    if(C.in_group) EndGroup();
    if(C.any && !close) C.y += L().gap;
    C.any = true;
    C.group_id = Hash("~wide", 0x3C6EF372u ^ (uint32_t)C.group_seq);
    Rect out = { 0, 0, 0, 0 };
    int y = C.origin_y + C.y + (C.pass == P_DRAW ? C.dy : 0);
    if(C.pass == P_EVENT || (C.pass == P_DRAW && y + h >= C.view_y && y < C.view_y + C.view_h)) out = Rect{ C.col_x, y, C.col_w, h };
    C.wide_y = C.y;
    C.y += h;
    C.group_seq++;
    return out;
}

Act Zone(const char* name, int x, int y, int w, int h, bool focusable){
    Act a = {};
    a.id = Hash(name, cur_seed() ^ 0x20A3u);
    if(C.pass == P_LAYOUT || C.pass == P_SEARCH || w <= 0){ if(focusable){ if(C.focus_count++ == C.focus){ C.focus_id = a.id; C.focus_y0 = C.wide_y; C.focus_y1 = C.y; } } return a; }
    const int hy = C.pass == P_DRAW ? y - C.dy : y;
    if(focusable){
        int f = C.focus_count++;
        if(C.pass == P_EVENT && (C.ev == EV_CLICK || C.ev == EV_DOWN) && !C.consumed && pt_in(C.ev_x, C.ev_y, x, hy, w, h)) C.focus = f;
        a.focus = f == C.focus;
        if(a.focus) C.focus_id = a.id;
    }
    a.mx = C.pass == P_EVENT ? C.ev_x : C.mx; a.my = C.pass == P_EVENT ? C.ev_y : C.my;
    a.held = C.active == a.id && C.down;
    if(C.pass == P_DRAW){ a.hover = C.pointer_ok && pt_in(C.mx, C.my, x, hy, w, h) && (!C.active || C.active == a.id); return a; }
    if(C.ev == EV_DOWN && !C.consumed && pt_in(C.ev_x, C.ev_y, x, hy, w, h)){
        C.active = a.id; C.down_id = a.id; C.down_ms = C.now; C.press_x = C.ev_x; C.press_y = C.ev_y; C.dragged = false;
        C.consumed = true; a.press = true;
    } else if(C.ev == EV_MOVE && C.active == a.id){
        int dx = C.ev_x - C.press_x, dy = C.ev_y - C.press_y;
        if(dx > 3 || dx < -3 || dy > 3 || dy < -3) C.dragged = true;
        a.drag = C.dragged;
    } else if(C.ev == EV_UP && C.active == a.id){ C.active = 0; a.release = true; a.drag = C.dragged; }
    else if(ev_click_in(x, hy, w, h)){ C.consumed = true; a.click = !(C.down_id == a.id && C.dragged); }
    else if(C.ev == EV_KEY && !C.consumed && a.focus){ a.key = C.ev_key; a.click = C.ev_key == K_ENTER || C.ev_key == K_SPACE; if(a.click) C.consumed = true; }
    return a;
}
void Ring(const Act& a, int x, int y, int w, int h, int r){ if(C.pass == P_DRAW) focus_ring(a.id, a.focus && C.focus_visible, x, y, w, h, r); }

void ClockText(int minutes, char* b, int cap){
    minutes = ((minutes % 1440) + 1440) % 1440;
    int h = minutes / 60, m = minutes % 60;
    const bool h24 = UIConfig::Bool("clock.24h", false);
    int hh = h24 ? h : (h % 12 == 0 ? 12 : h % 12);
    char t[16]; int n = 0;
    if(hh >= 10) t[n++] = (char)('0' + hh / 10); else if(h24) t[n++] = '0';
    t[n++] = (char)('0' + hh % 10); t[n++] = ':'; t[n++] = (char)('0' + m / 10); t[n++] = (char)('0' + m % 10);
    if(!h24){ t[n++] = ' '; t[n++] = h < 12 ? 'A' : 'P'; t[n++] = 'M'; }
    t[n] = 0;
    StrCpy(b, t, cap);
}
// a stretch of the day on a 24 hour bar, over midnight too. drag either end, or the stretch itself.
bool DayRange(const char* label, int* from, int* to, bool on){
    KRow r = row_begin(label, nullptr, false, 92);
    if(C.pass == P_LAYOUT || C.pass == P_SEARCH){ C.focus_count += 2; return false; }
    const int bx = r.x + 8, bw = r.w - 16, H = 14;
    const int by0 = (C.pass == P_DRAW ? r.dyy : r.sy) + 44;
    auto at = [&](int px) -> int { int v = (int)((long long)(k_clamp(px, bx, bx + bw) - bx) * 1440 / bw); return ((v + 7) / 15 * 15) % 1440; };
    auto px_of = [&](int m) -> int { return bx + (int)((long long)m * bw / 1440); };
    bool ch = false;
    int fx = px_of(*from), tx = px_of(*to);
    PushId((int)r.id);
    Act a = Zone("from", fx - 11, by0 - 8, 22, H + 16), b = Zone("to", tx - 11, by0 - 8, 22, H + 16);
    Act m = Zone("bar", bx, by0 - 4, bw, H + 8, false);
    PopId();
    static int grab = 0, len = 0;
    if(C.pass == P_EVENT && on){
        if(a.drag && !a.release){ int v = at(a.mx); if(v != *from){ *from = v; ch = true; C.changed = true; } }
        if(b.drag && !b.release){ int v = at(b.mx); if(v != *to){ *to = v; ch = true; C.changed = true; } }
        if(m.press){ grab = at(m.mx) - *from; len = ((*to - *from) + 1440) % 1440; }
        if(m.drag && !m.release){ int v = ((at(m.mx) - grab) % 1440 + 1440) % 1440; if(v != *from){ *from = v; *to = (v + len) % 1440; ch = true; C.changed = true; } }
        if(a.release || b.release || m.release){ mark(true); ch = true; }
        int* e = a.key ? from : (b.key ? to : nullptr); int k = a.key ? a.key : b.key;
        if(e && (k == K_LEFT || k == K_RIGHT)){ *e = (*e + (k == K_RIGHT ? 15 : 1425)) % 1440; mark(true); ch = true; }
        return ch;
    }
    if(C.pass != P_DRAW || !visible(r)) return false;
    const Theme& t = g_theme;
    TextFit(r.x, r.dyy + 12, FS_LABEL, label, on ? t.text : t.text2, r.w / 2);
    char s[48], q[16];
    ClockText(*from, s, 48); StrApp(s, " to ", 48); ClockText(*to, q, 16); StrApp(s, q, 48);
    Text(r.x + r.w - TextWidth(FS_VALUE, s), r.dyy + 12, FS_VALUE, s, on ? t.text : t.text2);
    const int R = L().ctl == 1 || L().ctl == 5 ? 2 : H / 2;
    fill_round(bx, by0, bw, H, R, t.track, 255);
    uint32_t fill = on ? t.accent : t.text3;
    PushClip(bx, by0, bw, H);
    if(*from <= *to) fill_round(fx, by0, tx - fx, H, 0, fill, 255);
    else { fill_round(fx, by0, bx + bw - fx, H, 0, fill, 255); fill_round(bx, by0, tx - bx, H, 0, fill, 255); }
    mask_corners(bx, by0, bw, H, R, C.under);
    PopClip();
    for(int k = 0; k < 2; k++){
        const Act& z = k ? b : a; int x = k ? tx : fx;
        float g = Spring(z.id ^ 5u, z.held ? 1.0f : (z.hover && on ? 0.5f : 0.0f), 0);
        int hh = H + 8 + (int)(g * 4.0f);
        if(L().ctl == 1 || L().ctl == 3 || L().ctl == 4) fill_round(x - 6, by0 + H / 2 - hh / 2, 12, hh, R ? 6 : 1, t.text, 255);
        fill_round(x - 4, by0 + H / 2 - hh / 2 + 2, 8, hh - 4, R > 2 ? 4 : 1, t.dark ? 0xFFFFFFFFu : (L().ctl == 1 || L().ctl == 3 || L().ctl == 4 ? t.bg : 0xFFFFFFFFu), 255);
        if(!t.dark && !(L().ctl == 1 || L().ctl == 3 || L().ctl == 4)) stroke_round(x - 4, by0 + H / 2 - hh / 2 + 2, 8, hh - 4, R > 2 ? 4 : 1, 0xFF000000u, 90);
        Ring(z, x - 4, by0 + H / 2 - hh / 2 + 2, 8, hh - 4, 4);
    }
    for(int h = 0; h <= 24; h += 3){
        int x = bx + bw * h / 24;
        fill_round(x, by0 + H + 7, 1, h % 6 ? 3 : 5, 0, t.text3, 255);
        if(h % 6 == 0){
            char n[8]; IntToStr(h, n, 8);
            int w = TextWidth(FS_SUB, n);
            Text(k_clamp(x - w / 2, r.x, r.x + r.w - w), by0 + H + 14, FS_SUB, n, t.text2);
        }
    }
    return false;
}

static int  s_len(const char* s){ int n=0; if(s) while(s[n]) n++; return n; }
void IntToStr(int v, char* b, int mx){
    if(mx < 2){ if(mx > 0) b[0] = 0; return; }
    if(v < 0){ b[0] = '-'; IntToStr(-v, b + 1, mx - 1); return; }
    char t[16]; int n = 0; do { t[n++] = (char)('0' + (v % 10)); v /= 10; } while(v && n < 15);
    int i = 0; while(n > 0 && i < mx - 1) b[i++] = t[--n]; b[i] = 0;
}
void StrCpy(char* d, const char* s, int mx){ int i = 0; if(s) while(s[i] && i < mx - 1){ d[i] = s[i]; i++; } if(mx > 0) d[i] = 0; }
void StrApp(char* d, const char* s, int mx){ int n = s_len(d), i = 0; if(s) while(s[i] && n < mx - 1){ d[n++] = s[i++]; } if(mx > 0) d[n] = 0; }
int  StrLen(const char* s){ return s_len(s); }

}  // namespace SettingsUI

//  popover (dropdown menu)
namespace SKit {

static int g_pop_x, g_pop_y, g_pop_w, g_pop_h;
static const int POP_ITEM = 30, POP_PAD = 6;

static void pop_geom(int win_x, int win_y, int win_w, int win_h){
    int maxt = 0;
    for(int i = 0; i < C.pop.n; i++) maxt = k_max(maxt, SettingsUI::TextWidth(14.0f, C.pop.items[i]));
    g_pop_w = k_max(C.pop.aw, maxt + 64);
    // long lists show what fits (10 rows at most) and scroll
    C.pop.vis = k_min(C.pop.n, k_clamp((win_h - 16 - 2 * POP_PAD) / POP_ITEM, 3, 10));
    C.pop.off = k_clamp(C.pop.off, 0, C.pop.n - C.pop.vis);
    g_pop_h = C.pop.vis * POP_ITEM + 2 * POP_PAD;
    g_pop_x = C.pop.ax + C.pop.aw - g_pop_w;
    if(g_pop_x < win_x + 8) g_pop_x = win_x + 8;
    if(g_pop_x + g_pop_w > win_x + win_w - 8) g_pop_x = win_x + win_w - 8 - g_pop_w;
    g_pop_y = C.pop.ay + C.pop.ah + 6;
    if(g_pop_y + g_pop_h > win_y + win_h - 8) g_pop_y = C.pop.ay - 6 - g_pop_h;
    if(g_pop_y < win_y + 8) g_pop_y = win_y + 8;
}

void DrawPopover(int win_x, int win_y, int win_w, int win_h){
    float p = SettingsUI::Spring(0xB0B0B0B1u, C.pop.open ? 1.0f : 0.0f, C.pop.open ? 1 : 0);
    if(p < 0.01f && !C.pop.open) return;
    pop_geom(win_x, win_y, win_w, win_h);
    float pc = f_clamp(p, 0.0f, 1.2f);
    bool above = g_pop_y < C.pop.ay;
    int vis_h = (int)(g_pop_h * (0.82f + 0.18f * f_clamp(pc, 0, 1.1f)));
    if(vis_h > g_pop_h + 4) vis_h = g_pop_h + 4;
    int oy = (int)((1.0f - f_clamp(pc, 0, 1)) * 8.0f) * (above ? 1 : -1);
    int y = above ? g_pop_y + (g_pop_h - vis_h) + oy : g_pop_y + oy;
    int saved_alpha = C.alpha;
    C.alpha = (int)(f_clamp(pc, 0, 1) * 255.0f);
    const SettingsUI::Theme& t = SettingsUI::T();
    const int style = L().ctl, PR = k_min(L().r + 3, 14);
    uint32_t bg = style == 0 ? (t.dark ? mix(t.sidebar, 0xFFFFFFFFu, 12) : 0xFFFFFFFFu) : t.bg;
    if(style == 1 || style == 3 || style == 4){
        if(style != 3) fill_round(g_pop_x + (style == 1 ? 5 : 0), y + (style == 1 ? 5 : 4), g_pop_w, vis_h, PR, t.text, 255);
        fill_round(g_pop_x, y, g_pop_w, vis_h, PR, t.text, 255);
        fill_round(g_pop_x + 2, y + 2, g_pop_w - 4, vis_h - 4, PR - 2, bg, 255);
    } else {
        Shadow(g_pop_x, y, g_pop_w, vis_h, PR, 10, 4, t.dark ? 120 : 60);
        fill_round(g_pop_x, y, g_pop_w, vis_h, PR, bg, 255);
        stroke_round(g_pop_x, y, g_pop_w, vis_h, PR, style == 5 ? t.focus : mix(bg, t.text, 40), 255);
    }
    PushClip(g_pop_x, y, g_pop_w, vis_h);
    C.under = bg;
    float hp = SettingsUI::Spring(0xB0B0B0B2u, (float)(C.pop.hi < 0 ? 0 : C.pop.hi), 1);
    int base = above ? y - (g_pop_h - vis_h) : y;
    if(C.pop.hi >= 0)
        fill_round(g_pop_x + 5, base + POP_PAD + (int)((hp - (float)C.pop.off) * POP_ITEM + 0.5f) + 1, g_pop_w - 10, POP_ITEM - 2, k_min(L().r, 8), t.accent, 255);
    for(int i = C.pop.off; i < C.pop.off + C.pop.vis && i < C.pop.n; i++){
        int iy = base + POP_PAD + (i - C.pop.off) * POP_ITEM;
        float near = 1.0f - f_clamp(f_abs(hp - (float)i), 0, 1);
        uint32_t fg = mix(t.text, t.on_accent, C.pop.hi >= 0 ? (int)(near * 255.0f) : 0);
        if(i == C.pop.sel) SettingsUI::Icon(IC_CHECK, g_pop_x + 12, iy + 7, 16, fg, 255);
        C.under = mix(bg, t.accent, C.pop.hi >= 0 ? (int)(near * 255.0f) : 0);
        TextFit(g_pop_x + 36, iy + 6, 14.0f, C.pop.items[i], fg, g_pop_w - 48);
    }
    if(C.pop.n > C.pop.vis && C.pop.vis > 0){
        int track = C.pop.vis * POP_ITEM;
        int th = k_max(24, track * C.pop.vis / C.pop.n);
        int ty = base + POP_PAD + (track - th) * C.pop.off / (C.pop.n - C.pop.vis);
        fill_round(g_pop_x + g_pop_w - 5, ty, 3, th, 1, t.text3, 180);
    }
    PopClip();
    C.alpha = saved_alpha;
}

void PopoverWheel(int delta){
    C.pop.off = k_clamp(C.pop.off - delta, 0, k_max(0, C.pop.n - C.pop.vis));
    C.pop.hi = -1;
}

bool PopoverEvent(Ev ev, int x, int y, int key){
    if(!C.pop.open) return false;
    bool inside = pt_in(x, y, g_pop_x, g_pop_y, g_pop_w, g_pop_h);
    int item = inside ? (y - g_pop_y - POP_PAD) / POP_ITEM : -1;
    if(item >= C.pop.vis) item = -1;
    if(item >= 0) item += C.pop.off;
    if(item >= C.pop.n) item = -1;
    switch(ev){
    case EV_MOVE:
        if(item >= 0) C.pop.hi = item;
        return inside;
    case EV_DOWN: return true;
    case EV_UP: return true;
    case EV_CLICK:
        if(item >= 0){ C.pick_id = C.pop.id; C.pick_index = item; C.pop.open = false; return true; }
        // a click on the anchor button closes without reopening
        C.pop.open = false;
        C.pick_id = 0;
        return true;
    case EV_KEY:
        if(key == K_UP || key == K_DOWN || key == K_TAB){
            if(key == K_UP) C.pop.hi = C.pop.hi <= 0 ? C.pop.n - 1 : C.pop.hi - 1;
            else C.pop.hi = (C.pop.hi + 1) % (C.pop.n ? C.pop.n : 1);
            if(C.pop.hi < C.pop.off) C.pop.off = C.pop.hi;
            if(C.pop.hi >= C.pop.off + C.pop.vis) C.pop.off = C.pop.hi - C.pop.vis + 1;
            return true;
        }
        if(key == K_ENTER || key == K_SPACE){
            if(C.pop.hi >= 0){ C.pick_id = C.pop.id; C.pick_index = C.pop.hi; }
            C.pop.open = false; return true;
        }
        if(key == K_ESC){ C.pop.open = false; C.pick_id = 0; return true; }
        return true;
    default: return false;
    }
}

}  // namespace SKit
// end of file.

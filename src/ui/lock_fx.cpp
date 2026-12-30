// kurono lock screen toolkit: settings, text, shapes and the background.
// see lock_fx.h.

#include "lock_fx.h"
#include "theme_wall.h"
#include "font.h"
#include "blit_simd.h"
#include "../drivers/graphics.h"
#include "../drivers/serial.h"
#include "../fs/kvfs.h"
#include "../kernel/pmm.h"
#include "../media/mediadecoder.h"
#include "../system/ui_config.h"

extern "C" int tt_init_face(int face, const unsigned char* data, int size);
extern "C" unsigned char* tt_raster_face(int face, unsigned int codepoint, float pixel_height,
                                         int* w, int* h, int* xoff, int* yoff, int* xadvance_26_6);
extern "C" int tt_kern_face(int face, unsigned int c1, unsigned int c2, float pixel_height);
extern "C" int tt_ascent_face(int face, float pixel_height);
extern "C" void tt_free_bitmap(unsigned char* p);

// the four red hat display weights, embedded by the makefile (objcopy). weak so
// a tree without them still links and draws with inter.
extern "C" {
extern const uint8_t _binary_rhd_Black_otf_start[]    __attribute__((weak));
extern const uint8_t _binary_rhd_Black_otf_end[]      __attribute__((weak));
extern const uint8_t _binary_rhd_Bold_otf_start[]     __attribute__((weak));
extern const uint8_t _binary_rhd_Bold_otf_end[]       __attribute__((weak));
extern const uint8_t _binary_rhd_SemiBold_otf_start[] __attribute__((weak));
extern const uint8_t _binary_rhd_SemiBold_otf_end[]   __attribute__((weak));
extern const uint8_t _binary_rhd_Medium_otf_start[]   __attribute__((weak));
extern const uint8_t _binary_rhd_Medium_otf_end[]     __attribute__((weak));
}

namespace LockFX {

// small helpers
static inline float fabsf_(float x) { return x < 0.0f ? -x : x; }
static inline float fminf_(float a, float b) { return a < b ? a : b; }
static inline float fmaxf_(float a, float b) { return a > b ? a : b; }
static inline float clamp01(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }
static inline float fsqrt(float x) { return x > 0.0f ? __builtin_sqrtf(x) : 0.0f; }
static inline int   ifloor(float x) { int i = (int)x; return (x < (float)i) ? i - 1 : i; }
static inline int   iceil(float x) { int i = (int)x; return (x > (float)i) ? i + 1 : i; }

static int slen(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
static void scpy(char* d, const char* s, int max) {
    int i = 0; if (!d || max < 1) return;
    while (s && s[i] && i < max - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}
static bool seq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) { if (*a != *b) return false; a++; b++; }
    return *a == *b;
}
static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
static bool seqi(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) { if (lower(*a) != lower(*b)) return false; a++; b++; }
    return *a == *b;
}

// fast atan2, about 0.005 rad worst case (spinner arc only).
static float fatan2(float y, float x) {
    float ax = fabsf_(x), ay = fabsf_(y);
    float mx = fmaxf_(ax, ay);
    if (mx < 1e-9f) return 0.0f;
    float a = fminf_(ax, ay) / mx;
    float s = a * a;
    float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;
    if (ay > ax) r = 1.57079637f - r;
    if (x < 0.0f) r = 3.14159274f - r;
    if (y < 0.0f) r = -r;
    return r;
}

// settings
const char* ConfigPath() { return "/etc/kurono/lockscreen.conf"; }

void Defaults(Config& c) {
    c.bg_mode = BG_SMOKE;
    c.bg_color = 0x15120F;
    c.bg_image[0] = 0;
    c.fill = FILL_FILL;
    c.lock_blur = 32;
    c.login_blur = 0;
    c.dim = 10;
    c.smoke_speed = 100;
    c.smoke_tint = 0xA89F95;
    c.smoke_base = 0x121010;
    c.clock_show = true;
    c.clock_pos = A_TOP_CENTER;
    c.clock_24h = true;
    c.clock_seconds = false;
    c.clock_size = 70;
    c.date_show = true;
    scpy(c.date_format, "dddd, MMMM dd, yyyy", sizeof(c.date_format));
    c.date_size = 14;
    c.login_pos = LOGIN_CENTER;
    c.accent = 0xFFFFFF;
    c.user_accent = false;
    c.animations = true;
    c.anim_speed = 100;
    scpy(c.hint, "Press any key", sizeof(c.hint));
    c.signature = true;
}

const char* ExampleConfig() {
    return
    "# Kurono lock screen - /etc/kurono/lockscreen.conf\n"
    "#\n"
    "# key = value, one per line, '#' starts a comment. A missing key or a bad\n"
    "# value quietly keeps its default, so a typo here never stops you signing in.\n"
    "# Colours are #RRGGBB (or 0xRRGGBB). Font sizes are points on a 1080-line\n"
    "# screen and scale with it. Changes apply the next time the lock screen opens.\n"
    "# Settings > Appearance > Lock screen keeps its choices as lock.* keys in\n"
    "# /etc/kurono/ui.conf, and those win over the same keys here.\n"
    "\n"
    "# background\n"
    "background        = smoke          # smoke | color | image\n"
    "background.color  = #15120F        # used by 'color', and around a 'fit' image\n"
    "background.image  =                # e.g. /home/user/Pictures/wall.jpg (png / jpeg)\n"
    "background.fill   = fill           # fill | fit | stretch | center | tile\n"
    "background.blur   = 32             # 0..64, softness behind the clock\n"
    "login.blur        = 0              # 0..64, softness behind the sign-in\n"
    "background.dim    = 10             # 0..90 percent darker\n"
    "smoke.speed       = 100            # 0..400 percent (0 = still smoke)\n"
    "smoke.color       = #A89F95        # the light end of the smoke\n"
    "smoke.base        = #121010        # the dark end of the smoke\n"
    "\n"
    "# clock and date\n"
    "clock.show        = 1\n"
    "clock.position    = top-center     # top-left | top-center | top-right | center-left |\n"
    "                                   # center | center-right | bottom-left |\n"
    "                                   # bottom-center | bottom-right\n"
    "clock.format      = 24h            # 24h | 12h\n"
    "clock.seconds     = 0\n"
    "clock.size        = 70             # 24..200\n"
    "date.show         = 1\n"
    "date.format       = dddd, MMMM dd, yyyy   # dddd ddd dd d MMMM MMM MM M yyyy yy\n"
    "date.size         = 14             # 8..60\n"
    "\n"
    "# sign-in\n"
    "login.position    = center         # center | left | right\n"
    "accent            = #FFFFFF        # tint of the password field and buttons\n"
    "accent.from_user  = 0              # 1 = use the account's own accent colour\n"
    "hint              = Press any key  # the line at the bottom of the lock screen\n"
    "signature         = 1              # 'Kurono, a product of Amanaric'\n"
    "\n"
    "# motion\n"
    "animations        = 1              # 0 turns every animation off\n"
    "animation.speed   = 100            # 25..400 percent (200 = twice as fast)\n";
}

static bool parse_bool(const char* v, bool* out) {
    if (seqi(v, "1") || seqi(v, "true") || seqi(v, "on") || seqi(v, "yes")) { *out = true; return true; }
    if (seqi(v, "0") || seqi(v, "false") || seqi(v, "off") || seqi(v, "no")) { *out = false; return true; }
    return false;
}
static bool parse_int(const char* v, int lo, int hi, int* out) {
    int i = 0, sign = 1, n = 0, digits = 0;
    if (v[0] == '-') { sign = -1; i++; } else if (v[0] == '+') i++;
    while (v[i] >= '0' && v[i] <= '9') { n = n * 10 + (v[i] - '0'); i++; digits++; if (n > 100000) return false; }
    if (!digits || v[i]) return false;
    n *= sign;
    if (n < lo || n > hi) return false;
    *out = n;
    return true;
}
static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = lower(c);
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}
// #RRGGBB, #RGB, 0xRRGGBB or 0xAARRGGBB (alpha ignored).
static bool parse_color(const char* v, uint32_t* out) {
    const char* p = v;
    if (p[0] == '#') p++;
    else if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    else return false;
    int n = slen(p);
    if (n != 3 && n != 6 && n != 8) return false;
    uint32_t x = 0;
    for (int i = 0; i < n; i++) { int h = hexv(p[i]); if (h < 0) return false; x = (x << 4) | (uint32_t)h; }
    if (n == 3) x = ((x >> 8) & 0xF) * 0x110000u + ((x >> 4) & 0xF) * 0x1100u + (x & 0xF) * 0x11u;
    *out = x & 0xFFFFFFu;
    return true;
}
static bool parse_anchor(const char* v, int* out) {
    static const char* names[9] = { "top-left", "top-center", "top-right", "center-left", "center",
                                    "center-right", "bottom-left", "bottom-center", "bottom-right" };
    for (int i = 0; i < 9; i++) if (seqi(v, names[i])) { *out = i; return true; }
    return false;
}

static void bad_value(const char* k, const char* v) {
    SerialLogger::Log("[lock] lockscreen.conf: ignoring ");
    SerialLogger::Log(k);
    SerialLogger::Log(" = ");
    SerialLogger::Log(v);
    SerialLogger::Log(" (default kept)\r\n");
}

static void apply_kv(Config& c, const char* k, const char* v) {
    bool b; int n; uint32_t col;
    bool ok = true;
    if (seq(k, "background")) {
        if (seqi(v, "smoke")) c.bg_mode = BG_SMOKE;
        else if (seqi(v, "color") || seqi(v, "colour")) c.bg_mode = BG_COLOR;
        else if (seqi(v, "image")) c.bg_mode = BG_IMAGE;
        else ok = false;
    }
    else if (seq(k, "background.color")) { if (parse_color(v, &col)) c.bg_color = col; else ok = false; }
    else if (seq(k, "background.image")) { if (v[0] == '/' && slen(v) < (int)sizeof(c.bg_image)) scpy(c.bg_image, v, sizeof(c.bg_image)); else if (v[0]) ok = false; }
    else if (seq(k, "background.fill")) {
        if (seqi(v, "fill")) c.fill = FILL_FILL;
        else if (seqi(v, "fit")) c.fill = FILL_FIT;
        else if (seqi(v, "stretch")) c.fill = FILL_STRETCH;
        else if (seqi(v, "center") || seqi(v, "centre")) c.fill = FILL_CENTER;
        else if (seqi(v, "tile")) c.fill = FILL_TILE;
        else ok = false;
    }
    else if (seq(k, "background.blur")) { if (parse_int(v, 0, 64, &n)) c.lock_blur = n; else ok = false; }
    else if (seq(k, "login.blur"))      { if (parse_int(v, 0, 64, &n)) c.login_blur = n; else ok = false; }
    else if (seq(k, "background.dim"))  { if (parse_int(v, 0, 90, &n)) c.dim = n; else ok = false; }
    else if (seq(k, "smoke.speed"))     { if (parse_int(v, 0, 400, &n)) c.smoke_speed = n; else ok = false; }
    else if (seq(k, "smoke.color"))     { if (parse_color(v, &col)) c.smoke_tint = col; else ok = false; }
    else if (seq(k, "smoke.base"))      { if (parse_color(v, &col)) c.smoke_base = col; else ok = false; }
    else if (seq(k, "clock.show"))      { if (parse_bool(v, &b)) c.clock_show = b; else ok = false; }
    else if (seq(k, "clock.position"))  { if (!parse_anchor(v, &c.clock_pos)) ok = false; }
    else if (seq(k, "clock.format")) {
        if (seqi(v, "24h") || seqi(v, "24")) c.clock_24h = true;
        else if (seqi(v, "12h") || seqi(v, "12")) c.clock_24h = false;
        else ok = false;
    }
    else if (seq(k, "clock.seconds"))   { if (parse_bool(v, &b)) c.clock_seconds = b; else ok = false; }
    else if (seq(k, "clock.size"))      { if (parse_int(v, 24, 200, &n)) c.clock_size = n; else ok = false; }
    else if (seq(k, "date.show"))       { if (parse_bool(v, &b)) c.date_show = b; else ok = false; }
    else if (seq(k, "date.format"))     { if (v[0] && slen(v) < (int)sizeof(c.date_format)) scpy(c.date_format, v, sizeof(c.date_format)); else ok = false; }
    else if (seq(k, "date.size"))       { if (parse_int(v, 8, 60, &n)) c.date_size = n; else ok = false; }
    else if (seq(k, "login.position")) {
        if (seqi(v, "center") || seqi(v, "centre")) c.login_pos = LOGIN_CENTER;
        else if (seqi(v, "left")) c.login_pos = LOGIN_LEFT;
        else if (seqi(v, "right")) c.login_pos = LOGIN_RIGHT;
        else ok = false;
    }
    else if (seq(k, "accent"))          { if (parse_color(v, &col)) c.accent = col; else ok = false; }
    else if (seq(k, "accent.from_user")){ if (parse_bool(v, &b)) c.user_accent = b; else ok = false; }
    else if (seq(k, "animations"))      { if (parse_bool(v, &b)) c.animations = b; else ok = false; }
    else if (seq(k, "animation.speed")) { if (parse_int(v, 25, 400, &n)) c.anim_speed = n; else ok = false; }
    else if (seq(k, "hint"))            { if (slen(v) < (int)sizeof(c.hint)) scpy(c.hint, v, sizeof(c.hint)); else ok = false; }
    else if (seq(k, "signature"))       { if (parse_bool(v, &b)) c.signature = b; else ok = false; }
    else ok = false;
    if (!ok) bad_value(k, v);
}

// split one line into key / value: trims, drops a trailing '# comment' (a
// '#' right after '=' or a space is a colour, not a comment) and quotes.
static bool split_line(const char* line, int n, char* k, int kmax, char* v, int vmax) {
    int i = 0;
    while (i < n && (line[i] == ' ' || line[i] == '\t')) i++;
    if (i >= n || line[i] == '#' || line[i] == ';' || line[i] == '[') return false;
    int ki = 0;
    while (i < n && line[i] != '=' && ki < kmax - 1) { k[ki++] = line[i++]; }
    if (i >= n || line[i] != '=') return false;
    while (ki > 0 && (k[ki - 1] == ' ' || k[ki - 1] == '\t')) ki--;
    k[ki] = 0;
    i++;
    while (i < n && (line[i] == ' ' || line[i] == '\t')) i++;
    int vi = 0;
    bool quoted = (i < n && line[i] == '"');
    if (quoted) {
        i++;
        while (i < n && line[i] != '"' && vi < vmax - 1) v[vi++] = line[i++];
    } else {
        int start = i;
        while (i < n && vi < vmax - 1) {
            // a comment starts at '#' preceded by whitespace (not the value's first char)
            if (line[i] == '#' && i > start && (line[i - 1] == ' ' || line[i - 1] == '\t')) break;
            // '# words' right after '=' is a comment on an empty value; '#RRGGBB' is a colour
            if (line[i] == '#' && i == start && (i + 1 >= n || line[i + 1] == ' ' || line[i + 1] == '\t')) break;
            v[vi++] = line[i++];
        }
        while (vi > 0 && (v[vi - 1] == ' ' || v[vi - 1] == '\t' || v[vi - 1] == '\r')) vi--;
    }
    v[vi] = 0;
    return ki > 0;
}

static char g_cfg_buf[8192];

void LoadConfig(Config& c) {
    Defaults(c);
    int n = KVFS::ReadFile(ConfigPath(), g_cfg_buf, sizeof(g_cfg_buf) - 1);
    if (n <= 0) {
        // first run: write the documented defaults where the user will look for them.
        KVFS::WriteString(ConfigPath(), ExampleConfig());
        SerialLogger::Log("[lock] wrote the default /etc/kurono/lockscreen.conf\r\n");
        ApplyUiOverrides(c);
        return;
    }
    g_cfg_buf[n] = 0;
    int ls = 0;
    for (int i = 0; i <= n; i++) {
        if (i == n || g_cfg_buf[i] == '\n') {
            char k[48], v[160];
            if (split_line(g_cfg_buf + ls, i - ls, k, sizeof(k), v, sizeof(v))) apply_kv(c, k, v);
            ls = i + 1;
        }
    }
    ApplyUiOverrides(c);
}

// settings > appearance > lock screen writes "lock.<key>" into ui.conf (the
// page also runs as a ring-3 program, which only reaches ui.conf); those win
// over the file.
void ApplyUiOverrides(Config& c) {
    static const char* keys[] = { "background", "background.color", "background.blur", "background.dim",
                                  "smoke.speed", "clock.format", "clock.seconds", "clock.position",
                                  "date.show", "login.position", "animations", "signature", "accent" };
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        char full[48];
        int p = 0;
        const char* pre = "lock.";
        while (*pre && p < 47) full[p++] = *pre++;
        for (const char* q = keys[i]; *q && p < 47; q++) full[p++] = *q;
        full[p] = 0;
        const char* v = UIConfig::Str(full, nullptr);
        if (v && v[0]) apply_kv(c, keys[i], v);
    }
}

bool SetKey(const char* key, const char* value) {
    static char out[8192];
    int n = KVFS::ReadFile(ConfigPath(), g_cfg_buf, sizeof(g_cfg_buf) - 1);
    if (n <= 0) { scpy(g_cfg_buf, ExampleConfig(), sizeof(g_cfg_buf)); n = slen(g_cfg_buf); }
    g_cfg_buf[n] = 0;
    int o = 0, ls = 0;
    bool done = false;
    auto put = [&](const char* s, int len) {
        for (int j = 0; j < len && o < (int)sizeof(out) - 2; j++) out[o++] = s[j];
    };
    for (int i = 0; i <= n; i++) {
        if (i == n || g_cfg_buf[i] == '\n') {
            int len = i - ls;
            char k[48], v[160];
            if (!done && split_line(g_cfg_buf + ls, len, k, sizeof(k), v, sizeof(v)) && seq(k, key)) {
                put(key, slen(key)); put(" = ", 3); put(value, slen(value));
                done = true;
            } else {
                put(g_cfg_buf + ls, len);
            }
            if (i < n) put("\n", 1);
            ls = i + 1;
        }
    }
    if (!done) {
        if (o > 0 && out[o - 1] != '\n') put("\n", 1);
        put(key, slen(key)); put(" = ", 3); put(value, slen(value)); put("\n", 1);
    }
    out[o] = 0;
    return KVFS::WriteString(ConfigPath(), out) >= 0;
}

// target
static uint32_t* g_buf = nullptr;
static int g_pitch = 0, g_tw = 0, g_th = 0;
static int g_cx0 = 0, g_cy0 = 0, g_cx1 = 0, g_cy1 = 0;

void SetTarget(uint32_t* buf, int pitch_px, int w, int h) {
    g_buf = buf; g_pitch = pitch_px; g_tw = w; g_th = h;
    ResetClip();
}
uint32_t* TargetBuf() { return g_buf; }
void SetClip(int x0, int y0, int x1, int y1) {
    g_cx0 = x0 < 0 ? 0 : x0; g_cy0 = y0 < 0 ? 0 : y0;
    g_cx1 = x1 > g_tw ? g_tw : x1; g_cy1 = y1 > g_th ? g_th : y1;
}
void ResetClip() { g_cx0 = 0; g_cy0 = 0; g_cx1 = g_tw; g_cy1 = g_th; }

// blend rgb over *d at a (0..256).
static inline void blend(uint32_t* d, uint32_t rgb, int a) {
    if (a <= 0) return;
    if (a >= 256) { *d = 0xFF000000u | rgb; return; }
    uint32_t dv = *d;
    uint32_t inv = 256u - (uint32_t)a;
    uint32_t rb = ((rgb & 0xFF00FFu) * (uint32_t)a + (dv & 0xFF00FFu) * inv) >> 8;
    uint32_t g  = ((rgb & 0x00FF00u) * (uint32_t)a + (dv & 0x00FF00u) * inv) >> 8;
    *d = 0xFF000000u | (rb & 0xFF00FFu) | (g & 0x00FF00u);
}

// a constant colour over a span, alpha 0..256 (simd for long runs).
static inline void span(uint32_t* d, int n, uint32_t rgb, int a) {
    if (n <= 0 || a <= 0) return;
    if (n >= 16) {
        int a255 = (a * 255 + 128) >> 8;
        if (a255 >= 255) { BlitSIMD::Fill(d, (size_t)n, 0xFF000000u | rgb); return; }
        if (a255 >= 1) { BlitSIMD::BlendConst(d, (size_t)n, 0xFF000000u | rgb, (uint8_t)a255); return; }
        return;
    }
    for (int i = 0; i < n; i++) blend(d + i, rgb, a);
}

void Scrim(uint32_t rgb, int alpha) {
    if (alpha <= 0) return;
    if (!g_buf) { Graphics::FillRectAlpha(0, 0, Graphics::GetWidth(), Graphics::GetHeight(), (uint8_t)(alpha > 255 ? 255 : alpha), rgb); return; }
    int a = alpha >= 255 ? 256 : alpha;
    for (int y = g_cy0; y < g_cy1; y++) span(g_buf + (size_t)y * g_pitch + g_cx0, g_cx1 - g_cx0, rgb, a);
}

// text
static const int TT_FACE0 = 3;   // faces 3..6 in the stb glue
static bool g_face_ok[4] = { false, false, false, false };
static bool g_text_init = false;

void TextInit() {
    if (g_text_init) return;
    g_text_init = true;
    const uint8_t* st[4] = { _binary_rhd_Black_otf_start, _binary_rhd_Bold_otf_start,
                             _binary_rhd_SemiBold_otf_start, _binary_rhd_Medium_otf_start };
    const uint8_t* en[4] = { _binary_rhd_Black_otf_end, _binary_rhd_Bold_otf_end,
                             _binary_rhd_SemiBold_otf_end, _binary_rhd_Medium_otf_end };
    for (int i = 0; i < 4; i++) {
        if (st[i] && en[i] && en[i] > st[i])
            g_face_ok[i] = tt_init_face(TT_FACE0 + i, st[i], (int)(en[i] - st[i])) != 0;
    }
    SerialLogger::Log(g_face_ok[0] && g_face_ok[3] ? "[lock] red hat display faces OK\r\n"
                                                   : "[lock] red hat display missing, using inter\r\n");
}

struct GlyphE {
    uint32_t key;        // face(3) | size q2 (13) | cp (16): 0 = empty
    uint8_t* bmp;
    int16_t w, h, xo, yo;
    int32_t adv;         // 26.6
};
static const int GCACHE = 1024;   // power of two
static GlyphE g_gc[GCACHE];
static int g_gc_used = 0;

static unsigned char g_gamma[256];
static bool g_gamma_ready = false;

static void gcache_flush() {
    for (int i = 0; i < GCACHE; i++) {
        if (g_gc[i].key && g_gc[i].bmp) tt_free_bitmap(g_gc[i].bmp);
        g_gc[i].key = 0; g_gc[i].bmp = nullptr;
    }
    g_gc_used = 0;
}

static int face_index(int face) {
    if (face < 0 || face > 3) face = 3;
    if (g_face_ok[face]) return TT_FACE0 + face;
    // a missing weight borrows a loaded one, else inter (face 1 = semibold)
    for (int i = 0; i < 4; i++) if (g_face_ok[i]) return TT_FACE0 + i;
    return (face <= 2) ? 1 : 0;
}

static GlyphE* glyph(int face, float px, unsigned int cp) {
    int q = (int)(px * 4.0f + 0.5f);
    if (q < 1) q = 1;
    if (q > 8191) q = 8191;
    if (cp > 0xFFFF) cp = '?';
    uint32_t key = ((uint32_t)(face + 1) << 29) | ((uint32_t)q << 16) | cp;
    uint32_t h = (key * 2654435761u) >> 22;   // 10 bits
    for (int probe = 0; probe < GCACHE; probe++) {
        GlyphE* e = &g_gc[(h + (uint32_t)probe) & (GCACHE - 1)];
        if (e->key == key) return e;
        if (e->key == 0) {
            if (g_gc_used > GCACHE * 3 / 4) { gcache_flush(); return glyph(face, px, cp); }
            int gw = 0, gh = 0, xo = 0, yo = 0, ad = 0;
            float pq = (float)q * 0.25f;
            unsigned char* b = tt_raster_face(face_index(face), cp, pq, &gw, &gh, &xo, &yo, &ad);
            if (b && pq < 26.0f) {
                // small sizes: the same mid-tone lift the ui font uses
                if (!g_gamma_ready) {
                    for (int i = 0; i < 256; i++) { int v = i + (i * (255 - i)) / 340; g_gamma[i] = (unsigned char)(v > 255 ? 255 : v); }
                    g_gamma_ready = true;
                }
                for (int i = 0; i < gw * gh; i++) b[i] = g_gamma[b[i]];
            }
            if (ad <= 0) ad = (int)(pq * 0.5f * 64.0f);
            e->key = key; e->bmp = b; e->w = (int16_t)gw; e->h = (int16_t)gh;
            e->xo = (int16_t)xo; e->yo = (int16_t)yo; e->adv = ad;
            g_gc_used++;
            return e;
        }
    }
    gcache_flush();
    return glyph(face, px, cp);
}

static inline unsigned int utf8_next(const char*& p) {
    unsigned char c = (unsigned char)*p;
    if (c < 0x80) { p++; return c; }
    unsigned int cp = 0; int n = 0;
    if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 1; }
    else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 2; }
    else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; n = 3; }
    else { p++; return '?'; }
    p++;
    for (int i = 0; i < n; i++) {
        if ((*p & 0xC0) != 0x80) return '?';
        cp = (cp << 6) | (*p & 0x3F); p++;
    }
    return cp;
}

int Measure(int face, float px, const char* s) {
    if (!s) return 0;
    if (!FontTTF::ok && !g_face_ok[0]) return FontTTF::Measure(px, s);
    int pen = 0; unsigned int prev = 0;
    const char* p = s;
    while (*p) {
        unsigned int cp = utf8_next(p);
        if (!cp) break;
        GlyphE* g = glyph(face, px, cp);
        if (prev) pen += tt_kern_face(face_index(face), prev, cp, (float)((int)(px * 4.0f + 0.5f)) * 0.25f);
        pen += g->adv;
        prev = cp;
    }
    return (pen + 32) >> 6;
}

int Ascent(int face, float px) { return tt_ascent_face(face_index(face), px); }

int Text(int face, int x, int y, float px, const char* s, uint32_t rgb, int alpha) {
    if (!s || alpha <= 0) return 0;
    rgb &= 0xFFFFFFu;
    if (alpha > 255) alpha = 255;
    if (!g_buf || (!FontTTF::ok && !g_face_ok[0])) {
        if (alpha < 40) return Measure(face, px, s);
        return FontTTF::DrawString(x, y, px, s, 0xFF000000u | rgb);
    }
    float pq = (float)((int)(px * 4.0f + 0.5f)) * 0.25f;
    int fi = face_index(face);
    int pen = x * 64; unsigned int prev = 0;
    int a256 = alpha + (alpha >> 7);   // 255 -> 256
    const char* p = s;
    while (*p) {
        unsigned int cp = utf8_next(p);
        if (!cp) break;
        GlyphE* g = glyph(face, px, cp);
        if (prev) pen += tt_kern_face(fi, prev, cp, pq);
        if (g->bmp && g->w > 0 && g->h > 0) {
            int ox = ((pen + 32) >> 6) + g->xo;
            int oy = y + g->yo;
            int xs = g_cx0 - ox, xe = g_cx1 - ox, ys = g_cy0 - oy, ye = g_cy1 - oy;
            if (xs < 0) xs = 0;
            if (ys < 0) ys = 0;
            if (xe > g->w) xe = g->w;
            if (ye > g->h) ye = g->h;
            for (int yy = ys; yy < ye; yy++) {
                const uint8_t* row = g->bmp + (size_t)yy * g->w;
                uint32_t* d = g_buf + (size_t)(oy + yy) * g_pitch + ox;
                for (int xx = xs; xx < xe; xx++) {
                    int c = row[xx];
                    if (!c) continue;
                    blend(d + xx, rgb, ((c + (c >> 7)) * a256) >> 8);
                }
            }
        }
        pen += g->adv;
        prev = cp;
    }
    return ((pen + 32) >> 6) - x;
}

int TextCenter(int face, int cx, int y, float px, const char* s, uint32_t rgb, int alpha) {
    int w = Measure(face, px, s);
    Text(face, cx - w / 2, y, px, s, rgb, alpha);
    return w;
}

// shapes
// clip a float box to the active clip, as whole pixels.
static bool box(float x0, float y0, float x1, float y1, int& ix0, int& iy0, int& ix1, int& iy1) {
    ix0 = ifloor(x0); iy0 = ifloor(y0); ix1 = iceil(x1); iy1 = iceil(y1);
    if (ix0 < g_cx0) ix0 = g_cx0;
    if (iy0 < g_cy0) iy0 = g_cy0;
    if (ix1 > g_cx1) ix1 = g_cx1;
    if (iy1 > g_cy1) iy1 = g_cy1;
    return ix0 < ix1 && iy0 < iy1;
}

static inline int a256_of(int alpha) { if (alpha <= 0) return 0; if (alpha >= 255) return 256; return alpha; }

void Round(float x, float y, float w, float h, float r, uint32_t rgb, int alpha) {
    if (w <= 0.0f || h <= 0.0f || alpha <= 0) return;
    rgb &= 0xFFFFFFu;
    if (!g_buf) {
        Graphics::FillRectAlpha((int)x, (int)y, (int)w, (int)h, (uint8_t)(alpha > 255 ? 255 : alpha), rgb);
        return;
    }
    if (r > w * 0.5f) r = w * 0.5f;
    if (r > h * 0.5f) r = h * 0.5f;
    if (r < 0.0f) r = 0.0f;
    int A = a256_of(alpha);
    int ix0, iy0, ix1, iy1;
    if (!box(x, y, x + w, y + h, ix0, iy0, ix1, iy1)) return;
    float x1 = x + w, y1 = y + h;
    for (int iy = iy0; iy < iy1; iy++) {
        uint32_t* row = g_buf + (size_t)iy * g_pitch;
        float py = (float)iy + 0.5f;
        // vertical coverage of this row (soft top / bottom edge)
        float cv = fminf_((float)iy + 1.0f, y1) - fmaxf_((float)iy, y);
        cv = clamp01(cv);
        bool corner_row = (py < y + r) || (py > y1 - r);
        if (!corner_row) {
            // partial left column(s), the covered run, partial right column(s)
            int a_mid = (int)((float)A * cv + 0.5f);
            int f0 = iceil(x), f1 = ifloor(x1);
            int e0 = f0 < ix1 ? f0 : ix1;
            for (int ix = ix0; ix < e0; ix++) {
                float ch = clamp01(fminf_((float)ix + 1.0f, x1) - fmaxf_((float)ix, x));
                blend(row + ix, rgb, (int)((float)a_mid * ch + 0.5f));
            }
            int s0 = f0 > ix0 ? f0 : ix0, s1 = f1 < ix1 ? f1 : ix1;
            if (s1 > s0) span(row + s0, s1 - s0, rgb, a_mid);
            int r0 = f1 > f0 ? f1 : f0;
            if (r0 < ix0) r0 = ix0;
            for (int ix = r0; ix < ix1; ix++) {
                float ch = clamp01(fminf_((float)ix + 1.0f, x1) - fmaxf_((float)ix, x));
                blend(row + ix, rgb, (int)((float)a_mid * ch + 0.5f));
            }
            continue;
        }
        float ccy = (py < y + r) ? (y + r) : (y1 - r);
        float dy = py - ccy;
        for (int ix = ix0; ix < ix1; ix++) {
            float px = (float)ix + 0.5f;
            float cov;
            if (px < x + r || px > x1 - r) {
                float ccx = (px < x + r) ? (x + r) : (x1 - r);
                float dx = px - ccx;
                float d = fsqrt(dx * dx + dy * dy) - r;
                cov = clamp01(0.5f - d);
            } else {
                cov = cv;
            }
            if (cov <= 0.0f) continue;
            blend(row + ix, rgb, (int)((float)A * cov + 0.5f));
        }
    }
}

void RoundOutline(float x, float y, float w, float h, float r, float t, uint32_t rgb, int alpha) {
    if (w <= 0.0f || h <= 0.0f || alpha <= 0 || !g_buf) return;
    rgb &= 0xFFFFFFu;
    if (r > w * 0.5f) r = w * 0.5f;
    if (r > h * 0.5f) r = h * 0.5f;
    int A = a256_of(alpha);
    int ix0, iy0, ix1, iy1;
    if (!box(x - 1, y - 1, x + w + 1, y + h + 1, ix0, iy0, ix1, iy1)) return;
    float hx = w * 0.5f, hy = h * 0.5f, cx = x + hx, cy = y + hy;
    for (int iy = iy0; iy < iy1; iy++) {
        uint32_t* row = g_buf + (size_t)iy * g_pitch;
        float qy = fabsf_((float)iy + 0.5f - cy) - (hy - r);
        bool mid_row = qy < -t - 1.0f;
        for (int ix = ix0; ix < ix1; ix++) {
            float qx = fabsf_((float)ix + 0.5f - cx) - (hx - r);
            if (mid_row && qx < -t - 1.0f) { int j = ifloor(cx + (hx - r) - t - 1.0f) - 1; if (j > ix) ix = j; continue; }
            float ox = fmaxf_(qx, 0.0f), oy = fmaxf_(qy, 0.0f);
            float d = fsqrt(ox * ox + oy * oy) + fminf_(fmaxf_(qx, qy), 0.0f) - r;   // rounded box sdf
            float cov = clamp01(0.5f - (fabsf_(d + t * 0.5f) - t * 0.5f));
            if (cov > 0.0f) blend(row + ix, rgb, (int)((float)A * cov + 0.5f));
        }
    }
}

void Circle(float cx, float cy, float r, uint32_t rgb, int alpha) {
    if (r <= 0.0f || alpha <= 0) return;
    rgb &= 0xFFFFFFu;
    if (!g_buf) { Graphics::FillCircle((int)cx, (int)cy, (int)r, 0xFF000000u | rgb); return; }
    int A = a256_of(alpha);
    int ix0, iy0, ix1, iy1;
    if (!box(cx - r - 1, cy - r - 1, cx + r + 1, cy + r + 1, ix0, iy0, ix1, iy1)) return;
    float rin = r - 0.75f;
    for (int iy = iy0; iy < iy1; iy++) {
        uint32_t* row = g_buf + (size_t)iy * g_pitch;
        float dy = (float)iy + 0.5f - cy;
        float dy2 = dy * dy;
        // fully covered run inside
        int in0 = 1, in1 = 0;
        if (rin > 0.0f && dy2 < rin * rin) {
            float hw = fsqrt(rin * rin - dy2);
            in0 = iceil(cx - hw - 0.5f); in1 = ifloor(cx + hw - 0.5f) + 1;
            if (in0 < ix0) in0 = ix0;
            if (in1 > ix1) in1 = ix1;
        }
        for (int ix = ix0; ix < ix1; ix++) {
            if (ix == in0 && in1 > in0) { span(row + in0, in1 - in0, rgb, A); ix = in1 - 1; continue; }
            float dx = (float)ix + 0.5f - cx;
            float d = fsqrt(dx * dx + dy2) - r;
            float cov = clamp01(0.5f - d);
            if (cov > 0.0f) blend(row + ix, rgb, (int)((float)A * cov + 0.5f));
        }
    }
}

void Ring(float cx, float cy, float r, float t, uint32_t rgb, int alpha) {
    if (r <= 0.0f || alpha <= 0 || !g_buf) return;
    rgb &= 0xFFFFFFu;
    int A = a256_of(alpha);
    int ix0, iy0, ix1, iy1;
    if (!box(cx - r - 1, cy - r - 1, cx + r + 1, cy + r + 1, ix0, iy0, ix1, iy1)) return;
    float mid = r - t * 0.5f, ht = t * 0.5f;
    float inner = r - t - 1.0f;
    for (int iy = iy0; iy < iy1; iy++) {
        uint32_t* row = g_buf + (size_t)iy * g_pitch;
        float dy = (float)iy + 0.5f - cy;
        for (int ix = ix0; ix < ix1; ix++) {
            float dx = (float)ix + 0.5f - cx;
            float dd = dx * dx + dy * dy;
            if (inner > 0.0f && dd < inner * inner) continue;
            float d = fabsf_(fsqrt(dd) - mid) - ht;
            float cov = clamp01(0.5f - d);
            if (cov > 0.0f) blend(row + ix, rgb, (int)((float)A * cov + 0.5f));
        }
    }
}

void Line(float x0, float y0, float x1, float y1, float t, uint32_t rgb, int alpha) {
    if (alpha <= 0 || !g_buf) return;
    rgb &= 0xFFFFFFu;
    int A = a256_of(alpha);
    float ht = t * 0.5f;
    int ix0, iy0, ix1, iy1;
    if (!box(fminf_(x0, x1) - ht - 1, fminf_(y0, y1) - ht - 1, fmaxf_(x0, x1) + ht + 1, fmaxf_(y0, y1) + ht + 1,
             ix0, iy0, ix1, iy1)) return;
    float vx = x1 - x0, vy = y1 - y0;
    float vv = vx * vx + vy * vy;
    float inv = vv > 1e-6f ? 1.0f / vv : 0.0f;
    for (int iy = iy0; iy < iy1; iy++) {
        uint32_t* row = g_buf + (size_t)iy * g_pitch;
        float py = (float)iy + 0.5f;
        for (int ix = ix0; ix < ix1; ix++) {
            float px = (float)ix + 0.5f;
            float h = clamp01(((px - x0) * vx + (py - y0) * vy) * inv);
            float ex = px - x0 - vx * h, ey = py - y0 - vy * h;
            float d = fsqrt(ex * ex + ey * ey) - ht;
            float cov = clamp01(0.5f - d);
            if (cov > 0.0f) blend(row + ix, rgb, (int)((float)A * cov + 0.5f));
        }
    }
}

void Arc(float cx, float cy, float r, float t, float a0, float a1, uint32_t rgb, int alpha) {
    if (alpha <= 0 || !g_buf) return;
    rgb &= 0xFFFFFFu;
    const float TAU = 6.28318531f;
    int A = a256_of(alpha);
    float spanr = a1 - a0;
    if (spanr <= 0.0f) return;
    if (spanr > TAU) spanr = TAU;
    a0 = a0 - TAU * (float)ifloor(a0 / TAU);
    int ix0, iy0, ix1, iy1;
    if (!box(cx - r - 1, cy - r - 1, cx + r + 1, cy + r + 1, ix0, iy0, ix1, iy1)) return;
    float mid = r - t * 0.5f, ht = t * 0.5f;
    for (int iy = iy0; iy < iy1; iy++) {
        uint32_t* row = g_buf + (size_t)iy * g_pitch;
        float dy = (float)iy + 0.5f - cy;
        for (int ix = ix0; ix < ix1; ix++) {
            float dx = (float)ix + 0.5f - cx;
            float dist = fsqrt(dx * dx + dy * dy);
            float cov = clamp01(0.5f - (fabsf_(dist - mid) - ht));
            if (cov <= 0.0f) continue;
            float ang = fatan2(dy, dx);
            float rel = ang - a0;
            rel -= TAU * (float)ifloor(rel / TAU);
            if (rel > spanr) continue;
            // soft ends, in pixels along the arc
            float e = fminf_(rel, spanr - rel) * mid;
            cov *= clamp01(e + 0.5f);
            if (cov > 0.0f) blend(row + ix, rgb, (int)((float)A * cov + 0.5f));
        }
    }
}

void ImageCircle(const uint32_t* src, int sw, int sh, float cx, float cy, float r, int alpha) {
    if (!src || sw <= 0 || sh <= 0 || r <= 0.0f || alpha <= 0 || !g_buf) return;
    int A = a256_of(alpha);
    int ix0, iy0, ix1, iy1;
    if (!box(cx - r - 1, cy - r - 1, cx + r + 1, cy + r + 1, ix0, iy0, ix1, iy1)) return;
    // centre-crop to a square, nearest sample (the avatar is small)
    int side = sw < sh ? sw : sh;
    int sx0 = (sw - side) / 2, sy0 = (sh - side) / 2;
    float scale = (float)side / (2.0f * r);
    for (int iy = iy0; iy < iy1; iy++) {
        uint32_t* row = g_buf + (size_t)iy * g_pitch;
        float dy = (float)iy + 0.5f - cy;
        int sy = sy0 + (int)((dy + r) * scale);
        if (sy < 0) sy = 0;
        if (sy >= sh) sy = sh - 1;
        for (int ix = ix0; ix < ix1; ix++) {
            float dx = (float)ix + 0.5f - cx;
            float d = fsqrt(dx * dx + dy * dy) - r;
            float cov = clamp01(0.5f - d);
            if (cov <= 0.0f) continue;
            int sx = sx0 + (int)((dx + r) * scale);
            if (sx < 0) sx = 0;
            if (sx >= sw) sx = sw - 1;
            uint32_t c = src[(size_t)sy * sw + sx];
            if (scale > 1.4f) {                  // drawn smaller than it is: four samples, or thin lines break up
                int k = (int)(scale * 0.5f + 0.5f), x2 = sx + k < sw ? sx + k : sx, y2 = sy + k < sh ? sy + k : sy;
                uint32_t q[4] = { c, src[(size_t)sy * sw + x2], src[(size_t)y2 * sw + sx], src[(size_t)y2 * sw + x2] }, r2 = 0, g2 = 0, b2 = 0;
                for (int i = 0; i < 4; i++) { r2 += (q[i] >> 16) & 255; g2 += (q[i] >> 8) & 255; b2 += q[i] & 255; }
                c = ((r2 >> 2) << 16) | ((g2 >> 2) << 8) | (b2 >> 2);
            }
            blend(row + ix, c & 0xFFFFFFu, (int)((float)A * cov + 0.5f));
        }
    }
}

// images
uint32_t* LoadImage(const char* path, int* ow, int* oh) {
    *ow = 0; *oh = 0;
    if (!path || path[0] != '/') return nullptr;
    int sz = KVFS::GetFileSize(path);
    if (sz <= 0 || sz > 48 * 1024 * 1024) return nullptr;
    uint8_t* raw = (uint8_t*)PMM::AllocBytes((size_t)sz);
    if (!raw) return nullptr;
    int got = KVFS::ReadFile(path, raw, (uint32_t)sz);
    uint32_t* out = nullptr;
    if (got > 0) {
        MediaDecoder::Image img = MediaDecoder::DecodeMemory(raw, (size_t)got);
        if (img.valid && img.data && img.width > 0 && img.height > 0 && img.width <= 16384 && img.height <= 16384) {
            size_t n = (size_t)img.width * (size_t)img.height;
            out = (uint32_t*)PMM::AllocBytes(n * 4u);
            if (out) {
                const uint8_t* s = img.data;
                for (size_t i = 0; i < n; i++) {
                    uint32_t r = s[i * 4 + 0], g = s[i * 4 + 1], b = s[i * 4 + 2];
                    if (img.order == 1) { uint32_t t = r; r = b; b = t; }
                    out[i] = (r << 16) | (g << 8) | b;
                }
                *ow = img.width; *oh = img.height;
            }
        }
        if (img.valid) MediaDecoder::FreeImage(img);
    }
    PMM::FreeBytes(raw, (size_t)sz);
    return out;
}

void FreeImage(uint32_t* px, int w, int h) {
    if (px && w > 0 && h > 0) PMM::FreeBytes(px, (size_t)w * (size_t)h * 4u);
}

// the lock screen background smoke: a tiled gradient noise sampled through a
// drifting warp at low resolution, then upscaled with a palette lookup. the refresh
// is spread over frames so a high frame rate never pays for the whole screen.
static const int CELL = 8;
static const int TEX = 256;            // noise texture side, power of two

static Config   g_cfg;
static int      g_W = 0, g_H = 0;
static uint32_t* g_bg = nullptr;       // W*H cached background
static size_t   g_bg_bytes = 0;
static uint16_t* g_tex = nullptr;      // TEX*TEX noise
static uint16_t* g_field = nullptr;    // gw*gh 8.8 intensity
static uint8_t* g_vig = nullptr;       // gw*gh vignette 0..255
static uint8_t* g_frow = nullptr;      // per field row: computed this sweep
static int      g_gw = 0, g_gh = 0;
static uint32_t g_lut[256];
static uint32_t g_avg = 0x15120F;
// image mode buffers
static uint32_t* g_sharp = nullptr;
static uint32_t* g_soft = nullptr;
static float    g_img_mix = -1.0f;
// sweep state
static int      g_sweep_band = 0, g_sweep_slices = 1;
static float    g_sweep_t = 0.0f, g_sweep_soft = 1.0f;
static uint64_t g_t0 = 0;
static bool     g_have_t0 = false;
static bool     g_bg_valid = false;

static void* alloc_z(size_t n) {
    void* p = PMM::AllocBytes(n);
    if (p) { uint8_t* b = (uint8_t*)p; for (size_t i = 0; i < n; i++) b[i] = 0; }
    return p;
}

static uint32_t mix_rgb(uint32_t a, uint32_t b, float t) {
    t = clamp01(t);
    int ar = (a >> 16) & 255, ag = (a >> 8) & 255, ab = a & 255;
    int br = (b >> 16) & 255, bg = (b >> 8) & 255, bb = b & 255;
    int r = ar + (int)((float)(br - ar) * t + 0.5f);
    int g = ag + (int)((float)(bg - ag) * t + 0.5f);
    int bl = ab + (int)((float)(bb - ab) * t + 0.5f);
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)bl;
}
static uint32_t dim_rgb(uint32_t c, int dim) {
    int k = 100 - dim;
    return ((((c >> 16) & 255) * k / 100) << 16) | ((((c >> 8) & 255) * k / 100) << 8) | ((c & 255) * k / 100);
}

static uint32_t hash2(int x, int y, int seed) {
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u + (uint32_t)seed * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}

// tileable gradient noise, period cells over the texture.
static void add_octave(float* acc, int cells, float amp, int seed) {
    static const float GX[16] = { 1.0f, 0.92388f, 0.70711f, 0.38268f, 0.0f, -0.38268f, -0.70711f, -0.92388f,
                                  -1.0f, -0.92388f, -0.70711f, -0.38268f, 0.0f, 0.38268f, 0.70711f, 0.92388f };
    static const float GY[16] = { 0.0f, 0.38268f, 0.70711f, 0.92388f, 1.0f, 0.92388f, 0.70711f, 0.38268f,
                                  0.0f, -0.38268f, -0.70711f, -0.92388f, -1.0f, -0.92388f, -0.70711f, -0.38268f };
    float cs = (float)TEX / (float)cells;
    for (int y = 0; y < TEX; y++) {
        float fy = (float)y / cs;
        int cy = (int)fy; float ty = fy - (float)cy;
        float sy = ty * ty * ty * (ty * (ty * 6.0f - 15.0f) + 10.0f);
        for (int x = 0; x < TEX; x++) {
            float fx = (float)x / cs;
            int cx = (int)fx; float tx = fx - (float)cx;
            float sx = tx * tx * tx * (tx * (tx * 6.0f - 15.0f) + 10.0f);
            float v[4];
            for (int k = 0; k < 4; k++) {
                int ox = k & 1, oy = k >> 1;
                int gx = (cx + ox) % cells, gy = (cy + oy) % cells;
                uint32_t h = hash2(gx, gy, seed) & 15u;
                v[k] = GX[h] * (tx - (float)ox) + GY[h] * (ty - (float)oy);
            }
            float a = v[0] + (v[1] - v[0]) * sx;
            float b = v[2] + (v[3] - v[2]) * sx;
            acc[y * TEX + x] += (a + (b - a) * sy) * amp;
        }
    }
}

static bool build_texture() {
    if (g_tex) return true;
    float* acc = (float*)alloc_z((size_t)TEX * TEX * sizeof(float));
    if (!acc) return false;
    add_octave(acc, 4, 1.00f, 11);
    add_octave(acc, 8, 0.50f, 23);
    add_octave(acc, 16, 0.20f, 37);
    add_octave(acc, 32, 0.07f, 51);
    float mn = 1e9f, mx = -1e9f;
    for (int i = 0; i < TEX * TEX; i++) { if (acc[i] < mn) mn = acc[i]; if (acc[i] > mx) mx = acc[i]; }
    g_tex = (uint16_t*)PMM::AllocBytes((size_t)TEX * TEX * 2u);
    if (g_tex) {
        float k = (mx > mn) ? 65535.0f / (mx - mn) : 0.0f;
        for (int i = 0; i < TEX * TEX; i++) g_tex[i] = (uint16_t)((acc[i] - mn) * k);
    }
    PMM::FreeBytes(acc, (size_t)TEX * TEX * sizeof(float));
    return g_tex != nullptr;
}

// bilinear texture sample, 0..1, wrapping.
static inline float tex(float u, float v) {
    int iu = ifloor(u), iv = ifloor(v);
    float fu = u - (float)iu, fv = v - (float)iv;
    int x0 = iu & (TEX - 1), y0 = iv & (TEX - 1);
    int x1 = (x0 + 1) & (TEX - 1), y1 = (y0 + 1) & (TEX - 1);
    float a = g_tex[y0 * TEX + x0], b = g_tex[y0 * TEX + x1];
    float c = g_tex[y1 * TEX + x0], d = g_tex[y1 * TEX + x1];
    float t = a + (b - a) * fu;
    float s = c + (d - c) * fu;
    return (t + (s - t) * fv) * (1.0f / 65535.0f);
}

static void build_lut() {
    uint32_t base = g_cfg.smoke_base, tint = g_cfg.smoke_tint;
    for (int i = 0; i < 256; i++) {
        float t = (float)i / 255.0f;
        t = t * (1.25f - 0.25f * t);     // lift the mid tones: smoke, not ink
        g_lut[i] = 0xFF000000u | dim_rgb(mix_rgb(base, tint, t), g_cfg.dim);
    }
    g_avg = dim_rgb(mix_rgb(base, tint, 0.35f), g_cfg.dim);
}

// one row of the low-res field at smoke time t (seconds), softness soft.
static void field_row(int gy, float t, float soft) {
    float k = 150.0f / (float)g_gw;                 // texture units per cell: ~2 billows across
    float detail = 0.30f * (1.0f - soft * 0.85f);
    float lo = 0.22f - 0.10f * soft, hi = 0.86f + 0.10f * soft;
    float inv = 1.0f / (hi - lo);
    float v = (float)gy * k;
    uint16_t* out = g_field + (size_t)gy * g_gw;
    const uint8_t* vig = g_vig + (size_t)gy * g_gw;
    for (int gx = 0; gx < g_gw; gx++) {
        float u = (float)gx * k;
        // warp field: slow, large
        float q1 = tex(u * 0.45f + t * 1.10f, v * 0.45f + t * 0.35f);
        float q2 = tex(u * 0.45f + 91.0f - t * 0.80f, v * 0.45f + 37.0f + t * 0.55f);
        float wx = (q1 - 0.5f) * 90.0f, wy = (q2 - 0.5f) * 70.0f;
        float d1 = tex(u + wx + t * 2.2f, v + wy - t * 0.6f);
        float d = d1;
        if (detail > 0.01f) {
            float d2 = tex(u * 2.3f + wy * 0.7f - t * 3.4f + 17.0f, v * 2.3f + wx * 0.7f + t * 0.9f + 53.0f);
            d = d1 * (1.0f - detail) + d2 * detail;
        }
        float s = clamp01((d - lo) * inv);
        s = s * s * (3.0f - 2.0f * s);
        float I = s * (float)vig[gx] * (1.0f / 255.0f);
        int q = (int)(I * 65280.0f);                 // 8.8, max 255.0
        if (q < 0) q = 0;
        if (q > 65280) q = 65280;
        out[gx] = (uint16_t)q;
    }
}

static const int BAYER4[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };

// upscale bg rows [y0,y1) from the field.
static void upscale_rows(int y0, int y1) {
    static int32_t lrow[1024];
    if (g_gw > 1024) return;
    for (int y = y0; y < y1; y++) {
        // cell centres sit at gx*CELL; rows between two field rows
        int r0 = y / CELL;
        int fy = ((y % CELL) * 256) / CELL;
        if (r0 >= g_gh - 1) { r0 = g_gh - 2; fy = 256; }
        const uint16_t* a = g_field + (size_t)r0 * g_gw;
        const uint16_t* b = a + g_gw;
        for (int i = 0; i < g_gw; i++) lrow[i] = (int32_t)a[i] * 256 + ((int32_t)b[i] - (int32_t)a[i]) * fy;   // 8.16
        uint32_t* d = g_bg + (size_t)y * g_W;
        const int* bay = BAYER4 + (y & 3) * 4;
        int x = 0;
        for (int c = 0; c < g_gw - 1 && x < g_W; c++) {
            int32_t acc = lrow[c];
            int32_t step = (lrow[c + 1] - lrow[c]) / CELL;
            int xe = x + CELL;
            if (xe > g_W) xe = g_W;
            for (; x < xe; x++) {
                int idx = (acc + bay[x & 3] * 4096) >> 16;
                if (idx > 255) idx = 255;
                d[x] = g_lut[idx];
                acc += step;
            }
        }
        for (; x < g_W; x++) d[x] = d[x - 1];
    }
}

// image mode: scale src into dst (W*H) with the fill mode.
static void place_image(const uint32_t* src, int sw, int sh, uint32_t* dst) {
    uint32_t bgc = g_cfg.bg_color;
    for (size_t i = 0; i < (size_t)g_W * g_H; i++) dst[i] = bgc;
    int fm = g_cfg.fill;
    if (fm == FILL_TILE) {
        for (int y = 0; y < g_H; y++)
            for (int x = 0; x < g_W; x++) dst[(size_t)y * g_W + x] = src[(size_t)(y % sh) * sw + (x % sw)];
        return;
    }
    float dw, dh;
    if (fm == FILL_STRETCH) { dw = (float)g_W; dh = (float)g_H; }
    else if (fm == FILL_CENTER) { dw = (float)sw; dh = (float)sh; }
    else {
        float kx = (float)g_W / (float)sw, ky = (float)g_H / (float)sh;
        float k = (fm == FILL_FIT) ? fminf_(kx, ky) : fmaxf_(kx, ky);
        dw = (float)sw * k; dh = (float)sh * k;
    }
    float ox = ((float)g_W - dw) * 0.5f, oy = ((float)g_H - dh) * 0.5f;
    float sx = (float)sw / dw, sy = (float)sh / dh;
    for (int y = 0; y < g_H; y++) {
        float fy = ((float)y + 0.5f - oy) * sy - 0.5f;
        if (fy < -0.5f || fy > (float)sh - 0.5f) continue;
        int y0 = ifloor(fy); float ty = fy - (float)y0;
        int y1 = y0 + 1;
        if (y0 < 0) y0 = 0;
        if (y1 >= sh) y1 = sh - 1;
        if (y0 >= sh) y0 = sh - 1;
        int wy = (int)(ty * 256.0f);
        for (int x = 0; x < g_W; x++) {
            float fx = ((float)x + 0.5f - ox) * sx - 0.5f;
            if (fx < -0.5f || fx > (float)sw - 0.5f) continue;
            int x0 = ifloor(fx); float tx = fx - (float)x0;
            int x1 = x0 + 1;
            if (x0 < 0) x0 = 0;
            if (x1 >= sw) x1 = sw - 1;
            if (x0 >= sw) x0 = sw - 1;
            int wx = (int)(tx * 256.0f);
            uint32_t p00 = src[(size_t)y0 * sw + x0], p01 = src[(size_t)y0 * sw + x1];
            uint32_t p10 = src[(size_t)y1 * sw + x0], p11 = src[(size_t)y1 * sw + x1];
            uint32_t o = 0;
            for (int sh_ = 0; sh_ <= 16; sh_ += 8) {
                int a = (p00 >> sh_) & 255, b = (p01 >> sh_) & 255, c = (p10 >> sh_) & 255, e = (p11 >> sh_) & 255;
                int t = a * 256 + (b - a) * wx, s = c * 256 + (e - c) * wx;
                int v = (t * 256 + (s - t) * wy) >> 16;
                o |= (uint32_t)(v & 255) << sh_;
            }
            dst[(size_t)y * g_W + x] = o;
        }
    }
}

// a soft copy: box-downscale by 4, three box blurs, bilinear back up.
static void soften(const uint32_t* src, uint32_t* dst, int radius) {
    if (radius <= 0) { for (size_t i = 0; i < (size_t)g_W * g_H; i++) dst[i] = src[i]; return; }
    const int F = 4;
    int sw = (g_W + F - 1) / F, sh = (g_H + F - 1) / F;
    size_t n = (size_t)sw * sh;
    uint32_t* a = (uint32_t*)PMM::AllocBytes(n * 4u);
    uint32_t* b = (uint32_t*)PMM::AllocBytes(n * 4u);
    if (!a || !b) {
        if (a) PMM::FreeBytes(a, n * 4u);
        if (b) PMM::FreeBytes(b, n * 4u);
        for (size_t i = 0; i < (size_t)g_W * g_H; i++) dst[i] = src[i];
        return;
    }
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++) {
            uint32_t r = 0, g = 0, bl = 0, c = 0;
            for (int yy = y * F; yy < y * F + F && yy < g_H; yy++)
                for (int xx = x * F; xx < x * F + F && xx < g_W; xx++) {
                    uint32_t p = src[(size_t)yy * g_W + xx];
                    r += (p >> 16) & 255; g += (p >> 8) & 255; bl += p & 255; c++;
                }
            if (!c) c = 1;
            a[(size_t)y * sw + x] = ((r / c) << 16) | ((g / c) << 8) | (bl / c);
        }
    int rr = radius / F;
    if (rr < 1) rr = 1;
    for (int pass = 0; pass < 3; pass++) {
        // horizontal a -> b, vertical b -> a
        for (int y = 0; y < sh; y++) {
            const uint32_t* s = a + (size_t)y * sw;
            uint32_t* d = b + (size_t)y * sw;
            int sr = 0, sg = 0, sb = 0, cnt = 0;
            for (int x = -rr; x <= rr; x++) { int xx = x < 0 ? 0 : (x >= sw ? sw - 1 : x); sr += (s[xx] >> 16) & 255; sg += (s[xx] >> 8) & 255; sb += s[xx] & 255; cnt++; }
            for (int x = 0; x < sw; x++) {
                d[x] = ((uint32_t)(sr / cnt) << 16) | ((uint32_t)(sg / cnt) << 8) | (uint32_t)(sb / cnt);
                int xo = x - rr; if (xo < 0) xo = 0;
                int xi = x + rr + 1; if (xi >= sw) xi = sw - 1;
                sr += ((s[xi] >> 16) & 255) - ((s[xo] >> 16) & 255);
                sg += ((s[xi] >> 8) & 255) - ((s[xo] >> 8) & 255);
                sb += (s[xi] & 255) - (s[xo] & 255);
            }
        }
        for (int x = 0; x < sw; x++) {
            int sr = 0, sg = 0, sb = 0, cnt = 0;
            for (int y = -rr; y <= rr; y++) { int yy = y < 0 ? 0 : (y >= sh ? sh - 1 : y); uint32_t p = b[(size_t)yy * sw + x]; sr += (p >> 16) & 255; sg += (p >> 8) & 255; sb += p & 255; cnt++; }
            for (int y = 0; y < sh; y++) {
                a[(size_t)y * sw + x] = ((uint32_t)(sr / cnt) << 16) | ((uint32_t)(sg / cnt) << 8) | (uint32_t)(sb / cnt);
                int yo = y - rr; if (yo < 0) yo = 0;
                int yi = y + rr + 1; if (yi >= sh) yi = sh - 1;
                uint32_t pi = b[(size_t)yi * sw + x], po = b[(size_t)yo * sw + x];
                sr += ((pi >> 16) & 255) - ((po >> 16) & 255);
                sg += ((pi >> 8) & 255) - ((po >> 8) & 255);
                sb += (pi & 255) - (po & 255);
            }
        }
    }
    for (int y = 0; y < g_H; y++) {
        float fy = ((float)y + 0.5f) / F - 0.5f;
        int y0 = ifloor(fy); int wy = (int)((fy - (float)y0) * 256.0f);
        int y1 = y0 + 1;
        if (y0 < 0) y0 = 0;
        if (y1 >= sh) y1 = sh - 1;
        for (int x = 0; x < g_W; x++) {
            float fx = ((float)x + 0.5f) / F - 0.5f;
            int x0 = ifloor(fx); int wx = (int)((fx - (float)x0) * 256.0f);
            int x1 = x0 + 1;
            if (x0 < 0) x0 = 0;
            if (x1 >= sw) x1 = sw - 1;
            uint32_t p00 = a[(size_t)y0 * sw + x0], p01 = a[(size_t)y0 * sw + x1];
            uint32_t p10 = a[(size_t)y1 * sw + x0], p11 = a[(size_t)y1 * sw + x1];
            uint32_t o = 0;
            for (int s_ = 0; s_ <= 16; s_ += 8) {
                int q0 = (p00 >> s_) & 255, q1 = (p01 >> s_) & 255, q2 = (p10 >> s_) & 255, q3 = (p11 >> s_) & 255;
                int t = q0 * 256 + (q1 - q0) * wx, s = q2 * 256 + (q3 - q2) * wx;
                o |= (uint32_t)(((t * 256 + (s - t) * wy) >> 16) & 255) << s_;
            }
            dst[(size_t)y * g_W + x] = o;
        }
    }
    PMM::FreeBytes(a, n * 4u);
    PMM::FreeBytes(b, n * 4u);
}

static void dim_buffer(uint32_t* p) {
    if (g_cfg.dim <= 0) { for (size_t i = 0; i < (size_t)g_W * g_H; i++) p[i] |= 0xFF000000u; return; }
    int k = (100 - g_cfg.dim) * 256 / 100;
    for (size_t i = 0; i < (size_t)g_W * g_H; i++) {
        uint32_t c = p[i];
        uint32_t rb = ((c & 0xFF00FFu) * (uint32_t)k >> 8) & 0xFF00FFu;
        uint32_t g = ((c & 0x00FF00u) * (uint32_t)k >> 8) & 0x00FF00u;
        p[i] = 0xFF000000u | rb | g;
    }
}

void BgFree() {
    if (g_bg) PMM::FreeBytes(g_bg, g_bg_bytes);
    if (g_sharp) PMM::FreeBytes(g_sharp, g_bg_bytes);
    if (g_soft) PMM::FreeBytes(g_soft, g_bg_bytes);
    g_bg = g_sharp = g_soft = nullptr;
    if (g_field) PMM::FreeBytes(g_field, (size_t)g_gw * g_gh * 2u);
    if (g_vig) PMM::FreeBytes(g_vig, (size_t)g_gw * g_gh);
    if (g_frow) PMM::FreeBytes(g_frow, (size_t)g_gh);
    g_field = nullptr; g_vig = nullptr; g_frow = nullptr;
    g_bg_bytes = 0; g_W = g_H = 0; g_gw = g_gh = 0;
    g_bg_valid = false;
    // the noise texture is 128 kb and reused by the next lock
}

static void sweep_full(float t, float soft) {
    for (int gy = 0; gy < g_gh; gy++) field_row(gy, t, soft);
    upscale_rows(0, g_H);
}

bool BgInit(const Config& c, int w, int h, bool themed) {
    if (w <= 0 || h <= 0) return false;
    BgFree();
    g_cfg = c;
    g_W = w; g_H = h;
    g_bg_bytes = (size_t)w * (size_t)h * 4u;
    g_bg = (uint32_t*)PMM::AllocBytes(g_bg_bytes);
    if (!g_bg) { g_bg_bytes = 0; SerialLogger::Log("[lock] no ram for the background, plain colour\r\n"); return false; }
    g_have_t0 = false;
    g_img_mix = -1.0f;
    build_lut();

    if (themed) {
        ThemeWall::Fill(g_bg,w,h);
        g_cfg.bg_mode = BG_COLOR;
        g_bg_valid = true;
        return true;
    }
    int mode = c.bg_mode;
    if (mode == BG_IMAGE) {
        int iw = 0, ih = 0;
        uint32_t* img = LoadImage(c.bg_image, &iw, &ih);
        if (!img) {
            SerialLogger::Log("[lock] background.image could not be read, using the smoke\r\n");
            mode = BG_SMOKE;
        } else {
            g_sharp = (uint32_t*)PMM::AllocBytes(g_bg_bytes);
            g_soft = (uint32_t*)PMM::AllocBytes(g_bg_bytes);
            if (!g_sharp || !g_soft) {
                if (g_sharp) PMM::FreeBytes(g_sharp, g_bg_bytes);
                if (g_soft) PMM::FreeBytes(g_soft, g_bg_bytes);
                g_sharp = g_soft = nullptr;
                place_image(img, iw, ih, g_bg);
                dim_buffer(g_bg);
            } else {
                place_image(img, iw, ih, g_bg);           // scratch
                soften(g_bg, g_sharp, c.login_blur);
                soften(g_bg, g_soft, c.lock_blur);
                dim_buffer(g_sharp);
                dim_buffer(g_soft);
                for (size_t i = 0; i < (size_t)w * h; i++) g_bg[i] = g_soft[i];
                g_img_mix = 1.0f;
            }
            // the average colour (sampled) for the fallbacks
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (size_t i = 0; i < (size_t)w * h; i += 997) { uint32_t p = g_bg[i]; r += (p >> 16) & 255; g += (p >> 8) & 255; b += p & 255; n++; }
            if (n) g_avg = ((r / n) << 16) | ((g / n) << 8) | (b / n);
            FreeImage(img, iw, ih);
            g_cfg.bg_mode = BG_IMAGE;
            g_bg_valid = true;
            return true;
        }
    }
    if (mode == BG_COLOR) {
        uint32_t col = 0xFF000000u | dim_rgb(c.bg_color, c.dim);
        BlitSIMD::Fill(g_bg, (size_t)w * h, col);
        g_avg = col & 0xFFFFFFu;
        g_cfg.bg_mode = BG_COLOR;
        g_bg_valid = true;
        return true;
    }
    // smoke
    g_cfg.bg_mode = BG_SMOKE;
    g_gw = w / CELL + 2;
    g_gh = h / CELL + 2;
    if (!build_texture() || g_gw > 1024) {
        BlitSIMD::Fill(g_bg, (size_t)w * h, 0xFF000000u | g_avg);
        g_cfg.bg_mode = BG_COLOR;
        g_bg_valid = true;
        return true;
    }
    g_field = (uint16_t*)alloc_z((size_t)g_gw * g_gh * 2u);
    g_vig = (uint8_t*)alloc_z((size_t)g_gw * g_gh);
    g_frow = (uint8_t*)alloc_z((size_t)g_gh);
    if (!g_field || !g_vig || !g_frow) {
        BlitSIMD::Fill(g_bg, (size_t)w * h, 0xFF000000u | g_avg);
        g_cfg.bg_mode = BG_COLOR;
        g_bg_valid = true;
        return true;
    }
    // the light falls from above and the corners sink: the smoke reads as a
    // room, not wallpaper.
    for (int gy = 0; gy < g_gh; gy++) {
        float ny = (float)(gy * CELL) / (float)h;
        for (int gx = 0; gx < g_gw; gx++) {
            float nx = (float)(gx * CELL) / (float)w;
            float dx = (nx - 0.5f) * 2.0f, dy = (ny - 0.42f) * 2.0f;
            float r2 = dx * dx * 0.55f + dy * dy * 0.45f;
            float v = (1.0f - 0.30f * ny) * (1.0f - 0.45f * clamp01(r2 * 0.8f));
            g_vig[(size_t)gy * g_gw + gx] = (uint8_t)(clamp01(v) * 255.0f);
        }
    }
    g_sweep_band = 0; g_sweep_slices = 1;
    sweep_full(0.0f, 1.0f);
    g_bg_valid = true;
    return true;
}

static float soft_of(float blur01) {
    float lb = (float)g_cfg.login_blur, kb = (float)g_cfg.lock_blur;
    return clamp01((lb + (kb - lb) * clamp01(blur01)) / 64.0f);
}

bool BgTick(uint64_t now_ms, float blur01, int slices) {
    if (!g_bg_valid) return false;
    if (g_cfg.bg_mode == BG_IMAGE) {
        if (!g_sharp || !g_soft) return false;
        float m = clamp01(blur01);
        int q = (int)(m * 255.0f + 0.5f);
        int qp = (int)(g_img_mix * 255.0f + 0.5f);
        if (q == qp) return false;
        g_img_mix = m;
        size_t n = (size_t)g_W * g_H;
        BlitSIMD::Copy(g_bg, g_sharp, n);
        if (q >= 255) BlitSIMD::Copy(g_bg, g_soft, n);
        else if (q > 0) BlitSIMD::BlendSrcConstA(g_bg, g_soft, n, (uint8_t)q);
        return true;
    }
    if (g_cfg.bg_mode != BG_SMOKE) return false;
    if (!g_have_t0) { g_t0 = now_ms; g_have_t0 = true; }
    if (slices < 1) slices = 1;
    if (slices > 16) slices = 16;
    if (g_sweep_band == 0) {
        g_sweep_slices = slices;
        g_sweep_t = (float)(now_ms - g_t0) * 0.001f * (float)g_cfg.smoke_speed * 0.01f * 0.55f;   // slow drift
        g_sweep_soft = soft_of(blur01);
        for (int i = 0; i < g_gh; i++) g_frow[i] = 0;
    }
    if (g_cfg.smoke_speed == 0 && g_sweep_band == 0) {
        // still smoke: only a softness change needs a new frame
        static float s_last_soft = -1.0f;
        if (s_last_soft == g_sweep_soft) return false;
        s_last_soft = g_sweep_soft;
    }
    int band_h = (g_H + g_sweep_slices - 1) / g_sweep_slices;
    int y0 = g_sweep_band * band_h, y1 = y0 + band_h;
    if (y1 > g_H) y1 = g_H;
    if (y0 < y1) {
        int r0 = y0 / CELL, r1 = (y1 - 1) / CELL + 1;
        if (r1 >= g_gh) r1 = g_gh - 1;
        for (int r = r0; r <= r1; r++) if (!g_frow[r]) { field_row(r, g_sweep_t, g_sweep_soft); g_frow[r] = 1; }
        upscale_rows(y0, y1);
    }
    g_sweep_band++;
    if (g_sweep_band >= g_sweep_slices) g_sweep_band = 0;
    return true;
}

void BgRenderAt(uint64_t t_ms, float blur01) {
    if (!g_bg_valid) return;
    if (g_cfg.bg_mode == BG_SMOKE) {
        sweep_full((float)t_ms * 0.001f * (float)g_cfg.smoke_speed * 0.01f * 0.55f, soft_of(blur01));
        g_sweep_band = 0;
    } else if (g_cfg.bg_mode == BG_IMAGE) {
        g_img_mix = -1.0f;
        BgTick(0, blur01, 1);
    }
}

void BgBlit() {
    if (!g_buf) return;
    if (!g_bg_valid || !g_bg) {
        for (int y = 0; y < g_th; y++) BlitSIMD::Fill(g_buf + (size_t)y * g_pitch, (size_t)g_tw, 0xFF000000u | g_avg);
        return;
    }
    int w = g_tw < g_W ? g_tw : g_W, h = g_th < g_H ? g_th : g_H;
    for (int y = 0; y < h; y++) BlitSIMD::Copy(g_buf + (size_t)y * g_pitch, g_bg + (size_t)y * g_W, (size_t)w);
    for (int y = 0; y < g_th; y++) if (g_tw > w) BlitSIMD::Fill(g_buf + (size_t)y * g_pitch + w, (size_t)(g_tw - w), 0xFF000000u | g_avg);
    for (int y = h; y < g_th; y++) BlitSIMD::Fill(g_buf + (size_t)y * g_pitch, (size_t)w, 0xFF000000u | g_avg);
}

const uint32_t* BgPixels() { return g_bg_valid ? g_bg : nullptr; }
uint32_t BgAverage() { return g_avg; }

}

// end of file.

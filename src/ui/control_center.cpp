// the control center. it has quick tiles, brightness, volume, now playing when
// something plays, a more row and a footer with settings, lock and power. network,
// sound and power open as pages inside it.
#include "../system/backlight.h"   // panel backlight
#include "../system/audio_devices.h"   // per-device volume
#include "control_center.h"
#include "night_light.h"   // warm tint state, strength, schedule
#include "magnifier.h"     // the Magnifier tile
#include "../drivers/graphics.h"
#include "../drivers/audio.h"
#include "../drivers/audio_mixer.h"
#include "../drivers/audio_apps.h"   // per-app mixer list (mixer)
#include "mixer_glyph.h"
#include "../system/kos.h"   // boot cmdline for the screenshot flag below
#include "../drivers/keyboard.h"
#include "../drivers/mouse.h"
#include "../drivers/outputs.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../drivers/display_mgr.h"
#include "../net/network.h"
#include "../system/ui_config.h"
#include "../system/screenshot.h"
#include "../system/power.h"
#include "../system/battery.h"        // real level and estimate (batt pair)
#include "../system/power_saver.h"    // the Battery Saver toggle (batt pair)
#include "../fs/kvfs.h"
#include "../apps/media_player.h"
#include "../apps/system_settings.h"
#include "../linux/linux_drivers.h"
#include "../ui/desktop.h"
#include "../ui/font.h"
#include "../ui/kss.h"
#include "../ui/modern_draw.h"
#include "../ui/notification.h"
#include "../ui/perf_hud.h"
#include "../ui/wm_motion.h"
#include "../system/screen_power.h"
#include "../ui/style.h"
#include "theme_shell.h"

// state
bool ControlCenter::open = false;
int  ControlCenter::screen_w = 0;
int  ControlCenter::screen_h = 0;
int  ControlCenter::panel_x = 0;
int  ControlCenter::panel_y = 0;
int  ControlCenter::panel_w = 360;
int  ControlCenter::panel_h = 420;

namespace {

// file helpers use the same geometry the class exposes.
static int& screen_w = ControlCenter::screen_w;
static int& screen_h = ControlCenter::screen_h;
static int& panel_x = ControlCenter::panel_x;
static int& panel_y = ControlCenter::panel_y;
static int& panel_w = ControlCenter::panel_w;
static int& panel_h = ControlCenter::panel_h;

constexpr int CC_W = 360;
constexpr int PAD = 16;
constexpr int GAP = 8;
constexpr int TILE_H = 58;
constexpr int SLIDE_H = 34;       // one slider row.
constexpr int MIX_ROWS = 6;       // per-app rows the sound page shows (mixer)
constexpr int NET_ROWS = 6;       // networks the network page lists (cc)
constexpr int OUT_ROWS = 4;       // output devices the sound page lists (cc)

struct Rect {
    int x, y, w, h;
    bool hit(int mx, int my) const { return w > 0 && h > 0 && mx >= x && mx < x + w && my >= y && my < y + h; }
    bool hot() const { return hit(Mouse::mx, Mouse::my); }
};

struct CenterColors {
    uint32_t panel, panel2, card, card_hi, chip, text, dim, line, track;
    uint32_t accent, on_accent, danger, success, warn;
    bool dark;
};

enum Page { PG_MAIN = 0, PG_NET, PG_SOUND, PG_POWER };

enum FocusId {
    F_NONE = 0,
    F_NET = 10, F_DND, F_BT, F_AIR,                 // the four tiles
    F_DARK = 20, F_NIGHT, F_MAG, F_SHOT, F_REC, F_PERF,   // behind "More"
    F_BRIGHT = 40,                                  // + display row
    F_VOLUME = 50, F_MUTE, F_SOUND,
    F_MEDIA_PREV = 60, F_MEDIA_PLAY, F_MEDIA_NEXT,
    F_MORE = 70,
    F_SETTINGS = 80, F_LOCK, F_POWER,
    F_BACK = 100, F_LINK,                           // every page
    F_WIFI_SW = 110, F_SCAN, F_PASS, F_JOIN, F_CANCEL,
    F_NETROW = 120,                                 // + network
    F_OUTROW = 140,                                 // + output device
    F_MIXVOL = 150, F_MIXMUTE = 160,                // + app row (mixer)
    F_SLEEP = 180, F_RESTART, F_SHUTDOWN,
};

enum PowerAction { PA_NONE = 0, PA_SLEEP, PA_RESTART, PA_SHUTDOWN };
enum IconKind {
    IC_WIFI, IC_ETHERNET, IC_BLUETOOTH, IC_AIRPLANE, IC_MOON, IC_CONTRAST, IC_NIGHT,
    IC_MAGNIFY, IC_CAMERA, IC_RECORD, IC_STOP, IC_PULSE, IC_BATTERY, IC_SUN,
    IC_SPEAKER, IC_MUTE, IC_GEAR, IC_LOCK, IC_POWER, IC_RESTART, IC_CHECK,
    IC_PLAY, IC_PAUSE, IC_NEXT, IC_PREV,
};

struct Layout {
    Rect panel;
    // main page
    Rect tile[4]; int tile_id[4]; int tile_n;
    Rect sliders;                                   // the card around the slider rows
    Rect bright[OUTPUT_MAX]; int bright_slot[OUTPUT_MAX]; int bright_n;
    Rect vol, mute, sound;
    Rect media, media_btn[3];
    Rect more;
    Rect extra[6]; int extra_id[6]; int extra_n;
    Rect foot[3];                                   // settings, lock, power
    // pages
    Rect back, wifi_sw, link, scan, eth;
    Rect row[NET_ROWS]; int row_n;                  // networks, outputs or power actions
    Rect pass, join, cancel;
    int  label_y, label2_y, note_y;
    Rect mix_row[MIX_ROWS], mix_vol[MIX_ROWS], mix_mute[MIX_ROWS]; int mix_n;
    char mix_name[MIX_ROWS][40];                    // who each row was when the layout was built (mixer)
};

struct FocusItem { int id; Rect r; };

FocusItem g_focus[64];
int g_focus_count = 0;
Layout g_L;
bool g_layout_valid = false;

int  g_out_idx = 0;
int  g_anchor_x = 0, g_anchor_y = 0;
bool g_top_anchor = true;
bool g_spring_init = false;
WMMotion::Spring1 g_spring;
uint32_t g_last_ms = 0;

int  g_focus_cur = F_NONE;
bool g_focus_visible = false;
int  g_key_activate = F_NONE;
int  g_key_adjust = F_NONE;
int  g_key_adjust_dir = 0;
bool g_key_held[KEY_WAKE + 1] = {};

int  g_page = PG_MAIN;
uint32_t g_page_ms = 0;          // when the page last changed: its content fades in (cc)
bool g_more = false;             // the "More" toggles are shown (cc)
int  g_drag_slider = F_NONE;

bool g_bt_present = false;
bool g_bt_on = false;

char g_wifi_ssid[NET_MAX_SSID] = {0};
char g_wifi_pass[64] = {0};
int  g_wifi_pass_len = 0;
bool g_wifi_pass_focus = false;
bool g_wifi_secure_wait = false;

bool g_recording = false;
bool g_night_light = false;
bool g_focus_mode = false;
bool g_airplane = false;
uint32_t g_rec_start_ms = 0;
uint32_t g_rec_last_capture_ms = 0;
int g_rec_frames = 0;
char g_rec_dir[64] = {0};

// kurono.ccdemo=...+wifi: three pretend networks for the screenshot rig, so the
// list and the password page can be seen in QEMU, which has no radio. (cc)
bool g_demo_wifi = false;
WiFiNetwork g_demo_nets[3];

inline uint32_t NowMs() { return Timer::GetRealMs(); }

static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static int absc(int v) { return v < 0 ? -v : v; }
static int slen(const char* s) { int n = 0; if (s) while (s[n]) n++; return n; }
static void scpy(char* d, const char* s, int cap) {
    if (!d || cap <= 0) return;
    int i = 0;
    if (s) while (s[i] && i < cap - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}
static void sapp(char* d, const char* s, int cap) {
    if (!d || cap <= 0) return;
    int n = slen(d);
    int i = 0;
    if (s) while (s[i] && n < cap - 1) d[n++] = s[i++];
    d[n] = 0;
}
static void intstr(int v, char* b, int cap) {
    if (!b || cap < 2) { if (b && cap > 0) b[0] = 0; return; }
    if (v < 0) { b[0] = '-'; intstr(-v, b + 1, cap - 1); return; }
    char t[16]; int n = 0;
    do { t[n++] = (char)('0' + (v % 10)); v /= 10; } while (v && n < 15);
    int i = 0;
    while (n > 0 && i < cap - 1) b[i++] = t[--n];
    b[i] = 0;
}
static bool starts_with(const char* s, const char* p) {
    if (!s || !p) return false;
    while (*p) { if (*s != *p) return false; s++; p++; }
    return true;
}
static bool seq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static int luma(uint32_t c) {
    return (int)((((c >> 16) & 0xFF) * 299 + ((c >> 8) & 0xFF) * 587 + (c & 0xFF) * 114) / 1000);
}
static uint32_t mixc(uint32_t a, uint32_t b, int t) {
    if (t <= 0) return a | 0xFF000000u;
    if (t >= 255) return b | 0xFF000000u;
    return MDraw::Mix(a, b, t);
}

static CenterColors ThemeNow() {
    CenterColors t;
    if (Theme::Active()) {
        const auto& p = Theme::C();
        t.dark = Theme::Dark();
        t.panel = Theme::Opaque(p.panel); t.panel2 = Theme::Opaque(p.panel2);
        t.card = p.card; t.card_hi = p.sel;
        t.chip = mixc(t.card,p.text,28);
        t.text = p.text; t.dim = p.text2; t.line = p.text;
        t.track = mixc(p.card,p.text,65);
        t.accent = p.accent; t.on_accent = p.accentInk;
        t.success = p.ok; t.danger = p.danger; t.warn = p.focus;
        return t;
    }
    const char* ap = UIConfig::Str("ui.appearance", "dark");
    bool light = ap && (ap[0] == 'l' || ap[0] == 'L');
    t.dark = !light;
    t.accent = UIConfig::Color("theme.accent", 0xFF0A84FF) | 0xFF000000u;
    t.on_accent = luma(t.accent) > 186 ? 0xFF1C1C1E : 0xFFFFFFFFu;
    t.danger = light ? 0xFFE5342B : 0xFFFF6B61;
    t.success = light ? 0xFF2DA44E : 0xFF32D74B;
    t.warn = light ? 0xFFD97706 : 0xFFFFB340;
    if (light) {
        t.panel = 0xFFF7F7F9;  t.panel2 = 0xFFEFEFF2;
        t.card = 0xFFFFFFFF;   t.card_hi = 0xFFF0F0F4;
        t.chip = 0xFFE4E4EA;
        t.text = 0xFF1C1C1E;   t.dim = 0xFF73737B;
        t.line = 0xFF000000;   t.track = 0xFFDADAE0;
    } else {
        t.panel = 0xFF27282F;  t.panel2 = 0xFF212228;
        t.card = 0xFF31323A;   t.card_hi = 0xFF3A3B44;
        t.chip = 0xFF43444E;
        t.text = 0xFFF2F3F8;   t.dim = 0xFF9A9CA8;
        t.line = 0xFFFFFFFF;   t.track = 0xFF4A4B55;
    }
    return t;
}

static uint32_t fade(uint32_t c, const CenterColors& t, int a) {
    if (a >= 255) return c;
    if (a <= 0) return t.panel;
    return mixc(t.panel, c, a);
}
static int alpha_fade(int a, int mul) { return (a * mul) / 255; }

static void AddFocus(int id, const Rect& r) {
    if (id == F_NONE || r.w <= 0 || r.h <= 0) return;
    if (g_focus_count >= (int)(sizeof(g_focus) / sizeof(g_focus[0]))) return;
    g_focus[g_focus_count].id = id;
    g_focus[g_focus_count].r = r;
    g_focus_count++;
}
static const FocusItem* FindFocus(int id) {
    for (int i = 0; i < g_focus_count; i++) if (g_focus[i].id == id) return &g_focus[i];
    return nullptr;
}

// small ui helpers
static const char* fit_text(char* buf, int cap, float px, const char* s, int maxw, bool bold = false) {
    if (!buf || cap <= 0) return "";
    if (!s) { buf[0] = 0; return buf; }
    scpy(buf, s, cap);
    if (FontTTF::MeasureText(px, buf, bold) <= maxw) return buf;
    int n = slen(buf);
    while (n > 0) {
        n--;
        int p = n;
        if (p > cap - 4) p = cap - 4;
        buf[p] = '.'; buf[p + 1] = '.'; buf[p + 2] = '.'; buf[p + 3] = 0;
        if (FontTTF::MeasureText(px, buf, bold) <= maxw) break;
    }
    return buf;
}
static void txt(int x, int y, float px, const char* s, uint32_t c, bool bold = false) {
    if (s && s[0]) FontTTF::DrawText(x, y, px, s, c, bold);
}
static void txt_center(int cx, int y, float px, const char* s, uint32_t c, bool bold = false) {
    if (!s || !s[0]) return;
    int w = FontTTF::MeasureText(px, s, bold);
    FontTTF::DrawText(cx - w / 2, y, px, s, c, bold);
}
static void txt_right(int rx, int y, float px, const char* s, uint32_t c, bool bold = false) {
    if (!s || !s[0]) return;
    int w = FontTTF::MeasureText(px, s, bold);
    FontTTF::DrawText(rx - w, y, px, s, c, bold);
}
// top of a line of text of size px centred in a box of height h (cc)
static int mid_y(int y, int h, float px) { return y + (h - (int)(px * 1.3f)) / 2; }

// icon painting. tiny vector glyphs on top of the drawing primitives so the
// tiles stay crisp in both themes and every size.
static inline void ipx(int x, int y, uint32_t c, int a) {
    if (a <= 0) return;
    Graphics::BlendPixel(x, y, (uint8_t)((c >> 16) & 0xFF), (uint8_t)((c >> 8) & 0xFF),
                         (uint8_t)(c & 0xFF), (uint8_t)(a > 255 ? 255 : a));
}
static void idisc(int cx, int cy, int r, uint32_t c, int a) {
    if (r <= 0) { ipx(cx, cy, c, a); return; }
    for (int dy = -r; dy <= r; dy++) {
        int q = r * r - dy * dy;
        int dx = 0;
        while ((dx + 1) * (dx + 1) <= q) dx++;
        for (int x = -dx; x <= dx; x++) ipx(cx + x, cy + dy, c, a);
    }
}
static void iline(int x0, int y0, int x1, int y1, uint32_t c, int a, int th = 2) {
    int dx = x1 - x0, dy = y1 - y0;
    int steps = absc(dx) > absc(dy) ? absc(dx) : absc(dy);
    if (steps <= 0) { idisc(x0, y0, th / 2, c, a); return; }
    for (int i = 0; i <= steps; i++) {
        int x = x0 + (dx * i) / steps;
        int y = y0 + (dy * i) / steps;
        if (th <= 1) ipx(x, y, c, a);
        else idisc(x, y, th / 2, c, a);
    }
}
static void iarc(int cx, int cy, int r, float a0, float a1, uint32_t c, int a, int th = 2) {
    if (r <= 1) return;
    int steps = r * 3;
    if (steps < 8) steps = 8;
    for (int i = 0; i <= steps; i++) {
        float t = a0 + (a1 - a0) * ((float)i / (float)steps);
        int x = cx + (int)(WMMotion::Cos(t) * (float)r + (t >= 0 ? 0.5f : -0.5f));
        int y = cy + (int)(WMMotion::Sin(t) * (float)r + (t >= 0 ? 0.5f : -0.5f));
        if (th <= 1) ipx(x, y, c, a);
        else idisc(x, y, th / 2, c, a);
    }
}
static void ioutline(int x, int y, int w, int h, int r, uint32_t c, int a, int th = 2) {
    if (w <= 0 || h <= 0) return;
    iline(x + r, y, x + w - r, y, c, a, th);
    iline(x + r, y + h - 1, x + w - r, y + h - 1, c, a, th);
    iline(x, y + r, x, y + h - r, c, a, th);
    iline(x + w - 1, y + r, x + w - 1, y + h - r, c, a, th);
    if (r > 0) {
        iarc(x + r, y + r, r, 3.14159265f, 4.71238898f, c, a, th);
        iarc(x + w - r - 1, y + r, r, 4.71238898f, 6.2831853f, c, a, th);
        iarc(x + r, y + h - r - 1, r, 1.57079633f, 3.14159265f, c, a, th);
        iarc(x + w - r - 1, y + h - r - 1, r, 0.0f, 1.57079633f, c, a, th);
    }
}
// a chevron of half-size s centred on (cx, cy): dir 0 right, 1 left, 2 down, 3 up (cc)
static void chevron(int cx, int cy, int s, int dir, uint32_t c, int a) {
    int h = s / 2;
    if (dir == 0)      { iline(cx - h, cy - s, cx + h, cy, c, a); iline(cx + h, cy, cx - h, cy + s, c, a); }
    else if (dir == 1) { iline(cx + h, cy - s, cx - h, cy, c, a); iline(cx - h, cy, cx + h, cy + s, c, a); }
    else if (dir == 2) { iline(cx - s, cy - h, cx, cy + h, c, a); iline(cx, cy + h, cx + s, cy - h, c, a); }
    else               { iline(cx - s, cy + h, cx, cy - h, c, a); iline(cx, cy - h, cx + s, cy + h, c, a); }
}

static void DrawIcon(int kind, int x, int y, int s, uint32_t c, uint32_t bg, int a) {
    if (s < 8) return;
    int cx = x + s / 2, cy = y + s / 2;
    int u = s / 16;
    if (u < 1) u = 1;
    int th = (s >= 20) ? 2 : 1;
    switch (kind) {
    case IC_WIFI: {
        int base = y + (s * 12) / 16;
        iarc(cx, base, (s * 7) / 16, 3.9f, 5.53f, c, a, th);
        iarc(cx, base, (s * 5) / 16, 3.9f, 5.53f, c, a, th);
        iarc(cx, base, (s * 3) / 16, 3.9f, 5.53f, c, a, th);
        idisc(cx, base - u / 2, u, c, a);
        break;
    }
    case IC_ETHERNET: {   // a wired tree: one box above, two below (cc)
        int b = (s * 4) / 16;
        int lx = x + (s * 4) / 16, rx = x + (s * 12) / 16, my = cy;
        MDraw::RoundRect(cx - b / 2, y + (s * 2) / 16, b, b, 1, c, a);
        iline(cx, y + (s * 2) / 16 + b, cx, my, c, a, th);
        iline(lx, my, rx, my, c, a, th);
        iline(lx, my, lx, y + (s * 10) / 16, c, a, th);
        iline(rx, my, rx, y + (s * 10) / 16, c, a, th);
        MDraw::RoundRect(lx - b / 2, y + (s * 10) / 16, b, b, 1, c, a);
        MDraw::RoundRect(rx - b / 2, y + (s * 10) / 16, b, b, 1, c, a);
        break;
    }
    case IC_BLUETOOTH: {
        int top = y + (s * 3) / 16, bot = y + (s * 13) / 16;
        iline(cx, top, cx, bot, c, a, th);
        iline(cx, top, cx + (s * 3) / 16, y + (s * 6) / 16, c, a, th);
        iline(cx + (s * 3) / 16, y + (s * 6) / 16, cx - (s * 3) / 16, y + (s * 10) / 16, c, a, th);
        iline(cx, bot, cx + (s * 3) / 16, y + (s * 10) / 16, c, a, th);
        iline(cx + (s * 3) / 16, y + (s * 10) / 16, cx - (s * 3) / 16, y + (s * 6) / 16, c, a, th);
        break;
    }
    case IC_AIRPLANE:   // nose up: fuselage, swept wings, small tail (cc)
        MDraw::RoundRect(cx - 1, y + (s * 2) / 16, 3, (s * 12) / 16, 1, c, a);
        for (int k = 0; k < 2; k++) {
            iline(cx, y + (s * 6) / 16 + k, cx - (s * 7) / 16, y + (s * 10) / 16 + k, c, a, th);
            iline(cx, y + (s * 6) / 16 + k, cx + (s * 7) / 16, y + (s * 10) / 16 + k, c, a, th);
        }
        iline(cx, y + (s * 12) / 16, cx - (s * 3) / 16, y + (s * 14) / 16, c, a, th);
        iline(cx, y + (s * 12) / 16, cx + (s * 3) / 16, y + (s * 14) / 16, c, a, th);
        break;
    case IC_MOON:
        idisc(cx, cy, (s * 6) / 16, c, a);
        idisc(cx + (s * 3) / 16, cy - (s * 2) / 16, (s * 5) / 16, bg, a);
        break;
    case IC_CONTRAST: {   // a ring with its left half filled (cc)
        int r = (s * 6) / 16;
        iarc(cx, cy, r, 0.0f, 6.2831853f, c, a, th);
        for (int dy = -r; dy <= r; dy++) {
            int q = r * r - dy * dy, dx = 0;
            while ((dx + 1) * (dx + 1) <= q) dx++;
            for (int xx = -dx; xx <= 0; xx++) ipx(cx + xx, cy + dy, c, a);
        }
        break;
    }
    case IC_NIGHT: {      // a low sun on the horizon (cc)
        int hy = y + (s * 11) / 16;
        iline(x + (s * 2) / 16, hy, x + (s * 14) / 16, hy, c, a, th);
        iarc(cx, hy, (s * 4) / 16, 3.14159265f, 6.2831853f, c, a, th);
        iline(cx, y + (s * 2) / 16, cx, y + (s * 4) / 16, c, a, th);
        iline(x + (s * 3) / 16, y + (s * 6) / 16, x + (s * 4) / 16, y + (s * 7) / 16, c, a, th);
        iline(x + (s * 13) / 16, y + (s * 6) / 16, x + (s * 12) / 16, y + (s * 7) / 16, c, a, th);
        break;
    }
    case IC_SUN:
        idisc(cx, cy, (s * 3) / 16, c, a);
        for (int i = 0; i < 8; i++) {
            static const int dxs[8] = { 1, 1, 0, -1, -1, -1, 0, 1 };
            static const int dys[8] = { 0, 1, 1, 1, 0, -1, -1, -1 };
            int r0 = (s * 5) / 16, r1 = (s * 7) / 16;
            iline(cx + dxs[i] * r0, cy + dys[i] * r0, cx + dxs[i] * r1, cy + dys[i] * r1, c, a, th);
        }
        break;
    case IC_MAGNIFY: {   // a lens with a handle and a plus in it
        int lr = (s * 5) / 16;
        int lcx = cx - u, lcy = cy - u;
        iarc(lcx, lcy, lr, 0.0f, 6.2831853f, c, a, th);
        iline(lcx + (lr * 7) / 10 + 1, lcy + (lr * 7) / 10 + 1, cx + (s * 6) / 16, cy + (s * 6) / 16, c, a, th + 1);
        iline(lcx - lr / 2, lcy, lcx + lr / 2, lcy, c, a, th);
        iline(lcx, lcy - lr / 2, lcx, lcy + lr / 2, c, a, th);
        break;
    }
    case IC_CAMERA: {
        int w = (s * 12) / 16, h = (s * 9) / 16;
        int bx = cx - w / 2, by = cy - h / 2 + u;
        ioutline(bx, by, w, h, 2, c, a, th);
        iarc(cx, cy + u, (s * 3) / 16, 0.0f, 6.2831853f, c, a, th);
        iline(cx - (s * 2) / 16, by - u, cx + (s * 2) / 16, by - u, c, a, th);
        break;
    }
    case IC_RECORD:
        iarc(cx, cy, (s * 6) / 16, 0.0f, 6.2831853f, c, a, th);
        idisc(cx, cy, (s * 3) / 16, c, a);
        break;
    case IC_STOP:
        Graphics::FillRect(cx - (s * 3) / 16, cy - (s * 3) / 16, (s * 6) / 16, (s * 6) / 16, c);
        break;
    case IC_PULSE:
        iline(x + (s * 2) / 16, cy, x + (s * 5) / 16, cy, c, a, th);
        iline(x + (s * 5) / 16, cy, x + (s * 7) / 16, y + (s * 4) / 16, c, a, th);
        iline(x + (s * 7) / 16, y + (s * 4) / 16, x + (s * 9) / 16, y + (s * 12) / 16, c, a, th);
        iline(x + (s * 9) / 16, y + (s * 12) / 16, x + (s * 11) / 16, cy, c, a, th);
        iline(x + (s * 11) / 16, cy, x + (s * 14) / 16, cy, c, a, th);
        break;
    case IC_BATTERY: {
        int w = (s * 11) / 16, h = (s * 6) / 16;
        int bx = cx - w / 2, by = cy - h / 2;
        ioutline(bx, by, w, h, 2, c, a, th);
        Graphics::FillRect(bx + w, cy - u, u * 2, u * 2, c);
        Graphics::FillRect(bx + 2, by + 2, (w * 6) / 10, h - 4, c);
        break;
    }
    case IC_SPEAKER:
        Graphics::FillRect(x + (s * 3) / 16, cy - (s * 2) / 16, (s * 3) / 16, (s * 4) / 16, c);
        iline(x + (s * 6) / 16, cy - (s * 2) / 16, x + (s * 9) / 16, cy - (s * 5) / 16, c, a, th);
        iline(x + (s * 6) / 16, cy + (s * 2) / 16, x + (s * 9) / 16, cy + (s * 5) / 16, c, a, th);
        iline(x + (s * 9) / 16, cy - (s * 5) / 16, x + (s * 9) / 16, cy + (s * 5) / 16, c, a, th);
        iarc(cx + (s * 2) / 16, cy, (s * 4) / 16, 5.7f, 6.8f, c, a, th);
        iarc(cx + (s * 2) / 16, cy, (s * 6) / 16, 5.7f, 6.8f, c, a, th);
        break;
    case IC_MUTE:
        Graphics::FillRect(x + (s * 3) / 16, cy - (s * 2) / 16, (s * 3) / 16, (s * 4) / 16, c);
        iline(x + (s * 6) / 16, cy - (s * 2) / 16, x + (s * 9) / 16, cy - (s * 5) / 16, c, a, th);
        iline(x + (s * 6) / 16, cy + (s * 2) / 16, x + (s * 9) / 16, cy + (s * 5) / 16, c, a, th);
        iline(x + (s * 9) / 16, cy - (s * 5) / 16, x + (s * 9) / 16, cy + (s * 5) / 16, c, a, th);
        iline(x + (s * 11) / 16, cy - (s * 3) / 16, x + (s * 15) / 16, cy + (s * 3) / 16, c, a, th);
        iline(x + (s * 15) / 16, cy - (s * 3) / 16, x + (s * 11) / 16, cy + (s * 3) / 16, c, a, th);
        break;
    case IC_GEAR: {   // a solid wheel with a hole and eight short teeth (cc)
        int r = (s * 5) / 16;
        for (int i = 0; i < 8; i++) {
            float an = (float)i * 0.785398f;
            int ex = cx + (int)(WMMotion::Cos(an) * (float)((s * 7) / 16));
            int ey = cy + (int)(WMMotion::Sin(an) * (float)((s * 7) / 16));
            iline(cx, cy, ex, ey, c, a, 3);
        }
        idisc(cx, cy, r, c, a);
        idisc(cx, cy, (s * 2) / 16, bg, a);
        break;
    }
    case IC_LOCK: {
        int bw = (s * 10) / 16, bh = (s * 7) / 16;
        int bx = cx - bw / 2, by = y + (s * 8) / 16;
        int sr = (s * 3) / 16;
        iarc(cx, y + (s * 6) / 16, sr, 3.14159265f, 6.2831853f, c, a, th);
        iline(cx - sr, y + (s * 6) / 16, cx - sr, by, c, a, th);
        iline(cx + sr, y + (s * 6) / 16, cx + sr, by, c, a, th);
        MDraw::RoundRect(bx, by, bw, bh, 2, c, a);
        break;
    }
    case IC_POWER:
        iarc(cx, cy, (s * 5) / 16, 2.1f, 7.1f, c, a, th);
        iline(cx, y + (s * 2) / 16, cx, cy - (s * 1) / 16, c, a, th);
        break;
    case IC_RESTART:
        iarc(cx, cy, (s * 5) / 16, 0.8f, 5.5f, c, a, th);
        iline(cx + (s * 4) / 16, cy - (s * 4) / 16, cx + (s * 6) / 16, cy - (s * 6) / 16, c, a, th);
        iline(cx + (s * 6) / 16, cy - (s * 6) / 16, cx + (s * 7) / 16, cy - (s * 3) / 16, c, a, th);
        break;
    case IC_CHECK:
        iline(cx - (s * 4) / 16, cy, cx - (s * 1) / 16, cy + (s * 3) / 16, c, a, th);
        iline(cx - (s * 1) / 16, cy + (s * 3) / 16, cx + (s * 5) / 16, cy - (s * 4) / 16, c, a, th);
        break;
    case IC_PLAY:
        iline(x + (s * 5) / 16, y + (s * 3) / 16, x + (s * 12) / 16, cy, c, a, th);
        iline(x + (s * 12) / 16, cy, x + (s * 5) / 16, y + (s * 13) / 16, c, a, th);
        iline(x + (s * 5) / 16, y + (s * 3) / 16, x + (s * 5) / 16, y + (s * 13) / 16, c, a, th);
        break;
    case IC_PAUSE:
        Graphics::FillRect(x + (s * 5) / 16, y + (s * 3) / 16, (s * 2) / 16, (s * 10) / 16, c);
        Graphics::FillRect(x + (s * 9) / 16, y + (s * 3) / 16, (s * 2) / 16, (s * 10) / 16, c);
        break;
    case IC_NEXT:
        iline(x + (s * 4) / 16, y + (s * 4) / 16, x + (s * 9) / 16, cy, c, a, th);
        iline(x + (s * 9) / 16, cy, x + (s * 4) / 16, y + (s * 12) / 16, c, a, th);
        Graphics::FillRect(x + (s * 10) / 16, y + (s * 4) / 16, (s * 2) / 16, (s * 8) / 16, c);
        break;
    case IC_PREV:
        iline(x + (s * 12) / 16, y + (s * 4) / 16, x + (s * 7) / 16, cy, c, a, th);
        iline(x + (s * 7) / 16, cy, x + (s * 12) / 16, y + (s * 12) / 16, c, a, th);
        Graphics::FillRect(x + (s * 4) / 16, y + (s * 4) / 16, (s * 2) / 16, (s * 8) / 16, c);
        break;
    default: break;
    }
}

// drawing blocks shared by every page: no outlines, one accent, the card
// fill is the only chrome. (cc)
static void card(const Rect& r, const CenterColors& t, int a, bool hover, int rad = 14) {
    if (Theme::Active()) {
        if (Theme::Cur().center == Theme::Center::Rows && !hover) return;
        rad = Theme::Cur().r_ctl;
    }
    MDraw::RoundRect(r.x, r.y, r.w, r.h, rad, hover ? t.card_hi : t.card, alpha_fade(a, t.dark ? 235 : 250));
}
// a round icon disc: accent when on, a quiet chip when off (colour eases) (cc)
static void disc(uint32_t anim_id, int cx, int cy, int rad, IconKind ic, bool on, const CenterColors& t, int a) {
    uint32_t bg = KSS::Anim::Color(0xCC010000u + anim_id, on ? t.accent : t.chip, 160, KSS::Anim::OutCubic);
    MDraw::Circle(cx, cy, rad, bg, a);
    int is = rad + 2;
    DrawIcon(ic, cx - is / 2, cy - is / 2, is, on ? t.on_accent : t.text, bg, a);
}
// an icon-only button: no fill until hovered (cc)
static void icon_button(const Rect& r, IconKind ic, uint32_t ink, const CenterColors& t, int a, bool filled) {
    bool hot = r.hot();
    if (filled || hot) MDraw::RoundRect(r.x, r.y, r.w, r.h, r.h / 2, hot ? t.card_hi : t.card, alpha_fade(a, 235));
    int s = r.h >= 32 ? 18 : 16;
    DrawIcon(ic, r.x + (r.w - s) / 2, r.y + (r.h - s) / 2, s, ink, hot ? t.card_hi : t.card, a);
}
static void Switch(int x, int y, bool on, const CenterColors& t, int a, uint32_t anim_id) {
    int w = 42, h = 24;
    float pos = KSS::Anim::Float(0xCC500000u + anim_id, on ? 1.0f : 0.0f, 170, KSS::Anim::OutCubic);
    uint32_t bg = mixc(t.track, t.accent, (int)(pos * 255.0f));
    MDraw::RoundRect(x, y, w, h, h / 2, bg, alpha_fade(a, 245));
    int kx = x + 3 + (int)(pos * (float)(w - h));
    MDraw::Circle(kx + (h - 6) / 2, y + h / 2, (h - 6) / 2, 0xFFFFFFFFu, a);
}
// a slider in its hit rect: thin track, accent fill, white knob (cc)
static void slider(const Rect& r, int pct, const CenterColors& t, int a) {
    if (Theme::Active()) {
        const auto& d = Theme::Cur();
        bool ruled = d.depth == Theme::Depth::Hairline;
        bool flat = d.icons == Theme::Icons::Flat;
        int cy = r.y + r.h/2, h = ruled ? 2 : d.center == Theme::Center::Rows ? 3 : 7;
        int kx = r.x + (r.w * clampi(pct,0,100))/100;
        if (ruled) for (int i = 0; i <= 40; ++i)
            Graphics::FillRectAlpha(r.x+i*r.w/40,cy+5,1,i%5 ? 3 : 6,a,t.dim);
        MDraw::RoundRect(r.x,cy-h/2,r.w,h,h/2,t.track,a);
        if (kx > r.x) MDraw::RoundRect(r.x,cy-h/2,kx-r.x,h,h/2,t.accent,a);
        MDraw::Circle(kx,cy,flat ? 10 : 8,t.text,a);
        MDraw::Circle(kx,cy,flat ? 8 : 6,ruled ? Theme::C().focus : t.panel,a);
        if (ruled) MDraw::Circle(kx,cy,2,t.panel,a);
        return;
    }
    int ty = r.y + r.h / 2 - 3;
    MDraw::RoundRect(r.x, ty, r.w, 6, 3, t.track, alpha_fade(a, 235));
    int fw = (r.w * clampi(pct, 0, 100)) / 100;
    if (fw > 0) MDraw::RoundRect(r.x, ty, fw, 6, 3, t.accent, a);
    int kx = clampi(r.x + fw, r.x + 8, r.x + r.w - 8);
    MDraw::Circle(kx, ty + 3, 9, t.dark ? 0x40000000u : 0xFFC8C8D0u, alpha_fade(a, 120));
    MDraw::Circle(kx, ty + 3, 8, 0xFFFFFFFFu, a);
}
// a list row: optional icon, label, optional dim value on the right (cc)
static void list_row(const Rect& r, IconKind ic, bool icon, const char* label, uint32_t ink,
                     const CenterColors& t, int a, bool bold = false) {
    if (r.hot()) MDraw::RoundRect(r.x, r.y, r.w, r.h, 10, t.card_hi, alpha_fade(a, 235));
    int tx = r.x + 12;
    if (icon) { DrawIcon(ic, r.x + 10, r.y + (r.h - 18) / 2, 18, ink, t.card_hi, a); tx = r.x + 38; }
    char b[48];
    fit_text(b, sizeof(b), 13.0f, label, r.w - (tx - r.x) - 36, bold);
    txt(tx, mid_y(r.y, r.h, 13.0f), 13.0f, b, ink, bold);
}
static void link_row(const Rect& r, const char* label, const CenterColors& t, int a) {
    card(r, t, a, r.hot(), 10);
    txt(r.x + 12, mid_y(r.y, r.h, 12.5f), 12.5f, label, t.text);
    chevron(r.x + r.w - 16, r.y + r.h / 2, 4, 0, t.dim, a);
}
static void section_label(int x, int y, const char* s, const CenterColors& t) {
    txt(x + 2, y, 11.5f, s, t.dim, true);
}

static void DrawFocusRing(const CenterColors& t, int a) {
    if (!g_focus_visible || g_focus_cur == F_NONE) return;
    const FocusItem* f = FindFocus(g_focus_cur);
    if (!f) return;
    int r = f->r.h / 2 < 14 ? f->r.h / 2 + 2 : 14;
    MDraw::RoundOutline(f->r.x - 3, f->r.y - 3, f->r.w + 6, f->r.h + 6, r, t.accent, alpha_fade(a, 235));
}

// subsystem helpers
static const LinuxDriver* driver_by_prefix(const char* const* pfx, int n) {
    LinuxDriver* d = LinuxDriverFramework::GetDrivers();
    int count = LinuxDriverFramework::GetDriverCount();
    for (int i = 0; i < count; i++) {
        if (!d[i].state || d[i].state == LDRV_UNLOADED) continue;
        for (int p = 0; p < n; p++) {
            if (starts_with(d[i].name, pfx[p])) return &d[i];
        }
    }
    return nullptr;
}
static void refresh_bt() {
    static const char* pfx[] = { "bluetooth_", "bluetooth", "bt", "hci" };
    const LinuxDriver* d = driver_by_prefix(pfx, 4);
    g_bt_present = d != nullptr;
    g_bt_on = d && d->state == LDRV_ACTIVE && d->bound;
}
static void apply_bt(bool on) {
    static const char* pfx[] = { "bluetooth_", "bluetooth", "bt", "hci" };
    const LinuxDriver* found = driver_by_prefix(pfx, 4);
    if (!found) return;
    char name[LDRV_MAX_NAME];
    scpy(name, found->name, sizeof(name));
    if (on) {
        if (LinuxDriverFramework::LoadDriver(name) != 0) {
            NotificationManager::Post("Bluetooth", "Adapter could not be started",
                                      NotificationManager::ICON_WARNING, 2600);
        }
    } else {
        LinuxDriverFramework::UnloadDriver(name);
    }
    g_bt_on = LinuxDriverFramework::FindDriver(name) &&
              LinuxDriverFramework::FindDriver(name)->state == LDRV_ACTIVE &&
              LinuxDriverFramework::FindDriver(name)->bound;
}

static int get_brightness(int slot) {
    int v = Graphics::GetOutputBrightness(slot);
    if (v <= 0) v = 100;
    return clampi(v, 10, 100);
}
static void persist_brightness(int slot) {
    char key[32]; key[0] = 0;
    scpy(key, "display.brightness", sizeof(key));
    if (slot > 0) {
        char num[8]; intstr(slot, num, sizeof(num));
        sapp(key, ".", sizeof(key)); sapp(key, num, sizeof(key));
    }
    UIConfig::SetInt(key, get_brightness(slot), true);
    UIConfig::Save();
}
static void set_brightness(int slot, int pct) {
    pct = clampi(pct, 10, 100);
    if (Graphics::GetOutputBrightness(slot) == pct) return;
    Graphics::SetOutputBrightness(slot, pct);
    if (slot == 0) {
        DisplayManager::SetBrightness((uint8_t)((pct * 255) / 100));
        Backlight::Set(pct);   // legacy pair, or the bxt layout with kurono.backlight=1
    }
}
static void persist_volume() {
    UIConfig::SetInt("audio.master_volume", AudioMixer::GetMasterVolume(), true);
    UIConfig::Save();
}
static void apply_volume(int pct) {
    pct = clampi(pct, 0, 100);
    AudioMixer::SetMasterVolume(pct);
    if (Audio::IsAvailable()) Audio::SetMasterVolume(pct);
}
static void toggle_mute() {
    bool m = !AudioMixer::GetMasterMute();
    AudioMixer::SetMasterMute(m);
    if (Audio::IsAvailable()) Audio::SetMuted(m);
}

// the panel already asked which action, so this is the user's own request. hand it to
// the one power worker instead of saving or rebooting on the compositor thread, where a
// full snapshot would freeze the desktop and look like a hang.
static void execute_power_action(int action) {
    if (action == PA_NONE) return;
    ControlCenter::Close();
    PowerManager::Action a = action == PA_SLEEP ? PowerManager::ACTION_SLEEP
                           : action == PA_RESTART ? PowerManager::ACTION_RESTART
                                                  : PowerManager::ACTION_SHUTDOWN;
    if (!PowerManager::Request(a, "control center")) {
        NotificationManager::Post("Power", "Another power action is already running",
                                  NotificationManager::ICON_WARNING, 3200);
    }
    Graphics::MarkUIDirty();
}

static void record_stop();
static void record_start() {
    SerialLogger::Log("[cc] record start\r\n");
    uint32_t ms = NowMs();
    char num[16]; intstr((int)ms, num, sizeof(num));
    scpy(g_rec_dir, "/home/user/screenrec_", sizeof(g_rec_dir));
    sapp(g_rec_dir, num, sizeof(g_rec_dir));
    KVFS::Mkdirs(g_rec_dir);
    g_recording = true;
    g_rec_start_ms = ms;
    g_rec_last_capture_ms = ms;
    g_rec_frames = 0;
    Graphics::RequestFrameAt(ms + 1);
    NotificationManager::Post("Screen recording", "Saving frames to /home/user",
                              NotificationManager::ICON_SUCCESS, 2400);
}
static void record_capture_if_due() {
    if (!g_recording) return;
    uint32_t now = NowMs();
    if (now - g_rec_last_capture_ms < 500) return;
    g_rec_last_capture_ms = now;
    char path[96];
    scpy(path, g_rec_dir, sizeof(path));
    char num[16]; intstr(g_rec_frames, num, sizeof(num));
    sapp(path, "/frame_", sizeof(path));
    if (g_rec_frames < 10) sapp(path, "00", sizeof(path));
    else if (g_rec_frames < 100) sapp(path, "0", sizeof(path));
    sapp(path, num, sizeof(path));
    sapp(path, ".bmp", sizeof(path));
    if (Screenshot::CaptureScaledToBMP(path, 512)) g_rec_frames++;
    if (g_rec_frames >= 120) {
        record_stop();
        return;
    }
    Graphics::RequestFrameAt(now + 500);
}
static void record_stop() {
    if (!g_recording) return;
    SerialLogger::Log("[cc] record stop\r\n");
    g_recording = false;
    char path[96];
    scpy(path, g_rec_dir, sizeof(path));
    sapp(path, "/recording.txt", sizeof(path));
    char line[128];
    scpy(line, "kurono screen recording, frames=", sizeof(line));
    char num[16]; intstr(g_rec_frames, num, sizeof(num));
    sapp(line, num, sizeof(line));
    sapp(line, ", interval_ms=500, size=512\r\n", sizeof(line));
    KVFS::WriteFile(path, line, (uint32_t)slen(line));
    NotificationManager::Post("Screen recording", "Recording stopped",
                              NotificationManager::ICON_INFO, 2400);
}
static void toggle_recording() {
    SerialLogger::Log(g_recording ? "[cc] rec toggle -> stop\r\n" : "[cc] rec toggle -> start\r\n");
    if (g_recording) record_stop();
    else record_start();
    Graphics::MarkUIDirty();
    Graphics::RequestFrameAt(NowMs() + 1);
}

static bool is_dark() {
    if (Theme::Active()) return Theme::Dark();
    const char* ap = UIConfig::Str("ui.appearance", "dark");
    return !(ap && (ap[0] == 'l' || ap[0] == 'L'));
}
static void toggle_dark() {
    UIConfig::Set("ui.appearance", is_dark() ? "light" : "dark");
    UIConfig::Save();
    UIStyle::Apply();
    Graphics::MarkUIDirty();
    Graphics::RequestFrameAt(NowMs() + 1);
}
static void toggle_night() {
    NightLight::Toggle();   // strength + schedule live in ui/night_light
    g_night_light = NightLight::IsOn();
    Graphics::MarkUIDirty();
}
static void toggle_focus_mode() {
    g_focus_mode = !NotificationManager::DoNotDisturbManual();
    if (g_focus_mode) {
        // post before the gate closes, or the toast itself would be held.
        NotificationManager::Post("Do Not Disturb", "Notifications are held",
                                  NotificationManager::ICON_INFO, 2200);
        NotificationManager::SetDoNotDisturb(true);
    } else {
        int held = NotificationManager::HeldCount();
        NotificationManager::SetDoNotDisturb(false);
        char body[64];
        if (held > 0) {
            char n[16]; intstr(held, n, sizeof(n));
            scpy(body, n, sizeof(body));
            sapp(body, held == 1 ? " notification was held" : " notifications were held", sizeof(body));
        } else {
            scpy(body, "Notifications are back", sizeof(body));
        }
        NotificationManager::Post("Do Not Disturb off", body,
                                  NotificationManager::ICON_SUCCESS, 3000);
    }
    UIConfig::SetInt("ui.dnd", g_focus_mode ? 1 : 0, true);
    UIConfig::Save();
    Graphics::MarkUIDirty();
}
static void toggle_airplane() {
    g_airplane = !g_airplane;
    if (g_airplane) {
        WiFi::Disable();
        if (g_bt_present && g_bt_on) apply_bt(false);
        NotificationManager::Post("Airplane mode", "Wireless radios are off",
                                  NotificationManager::ICON_INFO, 2400);
    } else {
        if (WiFi::DetectedLink() == WiFi::LINK_WIFI) WiFi::Enable();
        if (g_bt_present) apply_bt(true);
        NotificationManager::Post("Airplane mode", "Wireless radios are back",
                                  NotificationManager::ICON_SUCCESS, 2400);
    }
    UIConfig::SetInt("network.airplane", g_airplane ? 1 : 0, true);
    UIConfig::Save();
}

// wi-fi, through the pretend list when the screenshot rig asked for it (cc)
static bool wifi_present() { return g_demo_wifi || WiFi::DetectedLink() == WiFi::LINK_WIFI; }
static bool wifi_on() {
    if (g_demo_wifi) return true;
    return wifi_present() && WiFi::GetState() != WIFI_OFF && !g_airplane;
}
static int wifi_count() { return g_demo_wifi ? 3 : WiFi::GetNetworkCount(); }
static WiFiNetwork* wifi_nets() { return g_demo_wifi ? g_demo_nets : WiFi::GetNetworks(); }
static bool wifi_join(const char* ssid, const char* pass) {
    if (g_demo_wifi) { (void)ssid; (void)pass; return true; }
    return WiFi::Connect(ssid, pass);
}

// a network the store already knows joins with its saved passphrase.
static bool wifi_is_saved(const char* ssid) {
    int n = WiFi::SavedCount();
    char nm[40];
    for (int i = 0; i < n; i++) {
        if (!WiFi::SavedAt(i, nm, (int)sizeof(nm), nullptr, nullptr)) continue;
        if (seq(nm, ssid)) return true;
    }
    return false;
}

static void set_page(int pg, int focus);
static void wifi_begin_connect(const WiFiNetwork& net) {
    scpy(g_wifi_ssid, net.ssid, sizeof(g_wifi_ssid));
    g_wifi_secure_wait = (net.security != WIFI_OPEN) && !wifi_is_saved(net.ssid);
    g_wifi_pass[0] = 0;
    g_wifi_pass_len = 0;
    if (!g_wifi_secure_wait) {
        if (!wifi_join(net.ssid, "")) {
            NotificationManager::Post("Wi-Fi", "Could not join this network",
                                      NotificationManager::ICON_WARNING, 3000);
        }
        set_page(PG_MAIN, F_NET);
    } else {
        g_wifi_pass_focus = true;
        set_page(PG_NET, F_PASS);
    }
}
static void wifi_end_password() {
    // the typed passphrase is not kept here (the store has its own copy).
    for (int i = 0; i < (int)sizeof(g_wifi_pass); i++) ((volatile char*)g_wifi_pass)[i] = 0;
    g_wifi_pass_len = 0;
    g_wifi_pass_focus = false;
    g_wifi_secure_wait = false;
}
static void wifi_submit_password() {
    if (!g_wifi_ssid[0]) return;
    if (!wifi_join(g_wifi_ssid, g_wifi_pass)) {
        NotificationManager::Post("Wi-Fi", "Could not join this network",
                                  NotificationManager::ICON_WARNING, 3000);
        wifi_end_password();
        set_page(PG_NET, F_BACK);
    } else {
        NotificationManager::Post("Wi-Fi", g_wifi_ssid, NotificationManager::ICON_SUCCESS, 2400);
        wifi_end_password();
        set_page(PG_MAIN, F_NET);
    }
}

// layout
static bool media_shown() { return MediaPlayerApp::NowPlayingActive(); }

static int layout_main(int x, int y, int w, int room) {
    Layout& L = g_L;
    // the four tiles: network, do not disturb, bluetooth (or dark mode when
    // there is no adapter) and airplane mode (cc)
    refresh_bt();
    L.tile_n = 4;
    L.tile_id[0] = F_NET; L.tile_id[1] = F_DND;
    L.tile_id[2] = g_bt_present ? F_BT : F_DARK; L.tile_id[3] = F_AIR;
    auto style = Theme::Active() ? Theme::Cur().center : Theme::Center::Tiles;
    bool compact = Theme::Active() && room < 550 && g_more;
    int cols = style == Theme::Center::Rows ? 1 : style == Theme::Center::Dials ? 4 : 2;
    int gap = cols == 2 ? GAP : 2;
    int th = cols == 2 ? (compact ? 48 : TILE_H) : cols == 4 ? 94 : compact ? 26 : 43;
    for (int i = 0; i < 4; i++) {
        int l = i%cols * (w+gap)/cols;
        int right = (i%cols+1) * (w+gap)/cols-gap;
        L.tile[i] = { x+l, y+i/cols*(th+gap), right-l, th };
        AddFocus(L.tile_id[i], L.tile[i]);
    }
    y += (4/cols)*(th+gap)-gap+12;

    // brightness per live display, then volume, in one card (cc)
    int nlive = 0;
    int slots[OUTPUT_MAX] = {0};
    if (Outputs::Multi()) {
        for (int i = 0; i < Outputs::Total() && nlive < OUTPUT_MAX; i++)
            if (Outputs::IsLive(i)) slots[nlive++] = i;
    }
    if (nlive <= 0) { slots[0] = 0; nlive = 1; }
    L.bright_n = nlive;
    L.sliders = { x, y, w, 8 + (nlive + 1) * SLIDE_H + 8 };
    int ry = y + 8;
    for (int i = 0; i < nlive; i++, ry += SLIDE_H) {
        L.bright[i] = { x + 46, ry + 5, w - 92, 24 };
        L.bright_slot[i] = slots[i];
        AddFocus(F_BRIGHT + i, L.bright[i]);
    }
    L.mute  = { x + 8, ry + 1, 32, 32 };
    L.vol   = { x + 46, ry + 5, w - 92, 24 };
    L.sound = { x + w - 40, ry + 1, 32, 32 };
    AddFocus(F_MUTE, L.mute);
    AddFocus(F_VOLUME, L.vol);
    AddFocus(F_SOUND, L.sound);
    y += L.sliders.h + 12;

    // now playing, only while the player has something (cc)
    if (media_shown()) {
        L.media = { x, y, w, 56 };
        int bx = x + w - 10 - 3 * 32;
        for (int i = 0; i < 3; i++) {
            L.media_btn[i] = { bx + i * 32, y + 12, 32, 32 };
            AddFocus(F_MEDIA_PREV + i, L.media_btn[i]);
        }
        y += 56 + 12;
    }

    // the bottom row: "More" on the left (the toggles people reach for less
    // often open under it), the battery, then settings / lock / power (cc)
    L.more = { x, y, 88, 36 };
    AddFocus(F_MORE, L.more);
    for (int i = 0; i < 3; i++) {
        L.foot[i] = { x + w - 36 - (2 - i) * 42, y, 36, 36 };
        AddFocus(F_SETTINGS + i, L.foot[i]);
    }
    y += 36;
    if (g_more) {
        y += 10;
        static const int ids[6] = { F_NIGHT, F_MAG, F_SHOT, F_REC, F_PERF, F_DARK };
        L.extra_n = 0;
        if (g_bt_present) L.extra_id[L.extra_n++] = F_DARK;
        for (int i = 0; i < 5; i++) L.extra_id[L.extra_n++] = ids[i];
        int ew = (w - 2 * GAP) / 3;
        for (int i = 0; i < L.extra_n; i++) {
            L.extra[i] = { x + (i % 3) * (ew + GAP), y + (i / 3) * (64 + GAP), i % 3 == 2 ? w - 2 * (ew + GAP) : ew, 64 };
            AddFocus(L.extra_id[i], L.extra[i]);
        }
        int rows = (L.extra_n + 2) / 3;
        y += rows * 64 + (rows - 1) * GAP;
    }
    return y;
}

static int layout_header(int x, int y, int w) {
    Layout& L = g_L;
    L.back = { x, y, 32, 32 };
    AddFocus(F_BACK, L.back);
    if (g_page == PG_NET && wifi_present() && !g_wifi_secure_wait) {
        L.wifi_sw = { x + w - 46, y + 4, 44, 24 };
        AddFocus(F_WIFI_SW, L.wifi_sw);
    }
    return y + 32 + 12;
}

static int layout_net(int x, int y, int w) {
    Layout& L = g_L;
    if (g_wifi_secure_wait) {
        L.label_y = y; y += 24;
        L.pass = { x, y, w, 38 }; y += 38 + 12;
        int bw = (w - GAP) / 2;
        L.cancel = { x, y, bw, 36 };
        L.join = { x + bw + GAP, y, w - bw - GAP, 36 };
        AddFocus(F_PASS, L.pass);
        AddFocus(F_CANCEL, L.cancel);
        AddFocus(F_JOIN, L.join);
        return y + 36;
    }
    NetworkInterface* eth = Network::GetInterface("eth0");
    bool eth_up = eth && eth->state == NIC_UP;
    if (!wifi_present() || eth_up) { L.eth = { x, y, w, 48 }; y += 48 + 10; }
    L.row_n = 0;
    if (wifi_present() && wifi_on()) {
        int n = wifi_count();
        if (n > NET_ROWS) n = NET_ROWS;
        L.row_n = n;
        for (int i = 0; i < n; i++, y += 40) {
            L.row[i] = { x, y, w, 38 };
            AddFocus(F_NETROW + i, L.row[i]);
        }
    }
    if (L.row_n == 0) { L.note_y = y; y += 26; }
    y += 8;
    bool scan = wifi_present() && wifi_on();
    L.link = { x, y, scan ? w - 84 : w, 36 };
    AddFocus(F_LINK, L.link);
    if (scan) { L.scan = { x + w - 76, y, 76, 36 }; AddFocus(F_SCAN, L.scan); }
    return y + 36;
}

static int layout_sound(int x, int y, int w, int room) {
    Layout& L = g_L;
    int y0 = y;
    // the output list only when there is a choice, as in Settings (cc)
    int n = AudioDevices::OutputCount();
    if (n > OUT_ROWS) n = OUT_ROWS;
    if (n < 2) n = 0;
    L.row_n = n;
    if (n) {
        L.label_y = y; y += 22;
        for (int i = 0; i < n; i++, y += 36) {
            L.row[i] = { x, y, w, 34 };
            AddFocus(F_OUTROW + i, L.row[i]);
        }
        y += 10;
    }
    L.label2_y = y; y += 22;
    int apps = AudioApps::Count();
    int fit = (room - (y - y0) - 10 - 36) / 50;   // keep the link row on screen
    if (apps > fit) apps = fit;
    if (apps > MIX_ROWS) apps = MIX_ROWS;
    if (apps < 0) apps = 0;
    L.mix_n = apps;
    for (int i = 0; i < apps; i++, y += 50) {
        Rect row = { x, y, w, 46 };
        L.mix_row[i] = row;
        L.mix_name[i][0] = 0;
        AudioApps::Info(i, L.mix_name[i], (int)sizeof(L.mix_name[i]), nullptr, nullptr, nullptr, nullptr);
        L.mix_vol[i] = { row.x + 38, row.y + 20, row.w - 38 - 42, 22 };
        L.mix_mute[i] = { row.x + row.w - 34, row.y + 15, 32, 32 };
        AddFocus(F_MIXVOL + i, L.mix_vol[i]);
        AddFocus(F_MIXMUTE + i, L.mix_mute[i]);
    }
    if (apps == 0) { L.note_y = y; y += 26; }
    y += 10;
    L.link = { x, y, w, 36 };
    AddFocus(F_LINK, L.link);
    return y + 36;
}

static int layout_power(int x, int y, int w) {
    Layout& L = g_L;
    L.row_n = 3;
    for (int i = 0; i < 3; i++, y += 46) {
        L.row[i] = { x, y, w, 42 };
        AddFocus(F_SLEEP + i, L.row[i]);
    }
    L.note_y = y + 6;
    return y + 28;
}

// lay the page out with its top at py; returns the panel height it needs.
static int layout_content(int px, int py, int room) {
    Layout& L = g_L;
    for (int i = 0; i < (int)sizeof(L); i++) ((uint8_t*)&L)[i] = 0;
    g_focus_count = 0;
    int x = px + PAD, w = panel_w - 2 * PAD, y = py + PAD;
    if (g_page == PG_MAIN) y = layout_main(x, y, w, room);
    else {
        y = layout_header(x, y, w);
        if (g_page == PG_NET) y = layout_net(x, y, w);
        else if (g_page == PG_SOUND) y = layout_sound(x, y, w, room - (y - py) - PAD);
        else y = layout_power(x, y, w);
    }
    return y + PAD - py;
}

static void build_layout() {
    int ox = 0, oy = 0, ow = screen_w, oh = screen_h;
    if (Outputs::Multi()) {
        const Output* o = Outputs::Get(g_out_idx);
        if (!o || !o->connected || o->w <= 0) { o = Outputs::Get(0); g_out_idx = 0; }
        if (o && o->w > 0) { ox = o->x; oy = o->y; ow = o->w; oh = o->h; }
    }
    if (Theme::Active()) {
        auto work = Theme::WorkArea(ow,oh);
        ox += work.x; oy += work.y; ow = work.w; oh = work.h;
    }
    int width = Theme::Active() ? (Theme::Cur().center == Theme::Center::Dials ? 416 : 380) : CC_W;
    panel_w = width < ow - 16 ? width : ow - 16;
    g_top_anchor = g_anchor_y < oy + oh / 2;
    int room = g_top_anchor ? (oy + oh - g_anchor_y - 20) : (g_anchor_y - oy - 20);
    if (Theme::Active()) g_top_anchor = Theme::Cur().bar != Theme::Bar::Bottom;
    if (room < 240 || Theme::Active()) room = oh - 16;
    // measure, then place: the panel is as tall as its page (cc)
    int h = layout_content(0, 0, room);
    panel_h = h < room ? h : room;
    panel_x = clampi(g_anchor_x - panel_w / 2, ox + 8, ox + ow - panel_w - 8);
    panel_y = g_top_anchor ? g_anchor_y + 6 : g_anchor_y - panel_h - 6;
    if (Theme::Active()) panel_y = g_top_anchor ? oy+10 : oy+oh-panel_h-10;
    panel_y = clampi(panel_y, oy + 8, oy + oh - panel_h - 8);
    layout_content(panel_x, panel_y, room);
    g_L.panel = { panel_x, panel_y, panel_w, panel_h };
    g_layout_valid = true;
}

static void ensure_layout() {
    if (!g_layout_valid) build_layout();
}

static void set_page(int pg, int focus) {
    g_page_ms = NowMs();
    g_page = pg;
    g_focus_cur = focus;
    g_layout_valid = false;
    Graphics::MarkUIDirty();
    Graphics::RequestFrameAt(NowMs() + 1);
}

// row i of the sound page's app list, only if it is still the app the layout
// showed (an app that stopped meanwhile shifts the rows: do nothing instead of
// touching its neighbour) (mixer)
static bool mix_row_now(int i, char* nm, int cap, int* vol, bool* muted) {
    if (i < 0 || i >= g_L.mix_n) return false;
    if (!AudioApps::Info(i, nm, cap, vol, muted, nullptr, nullptr)) return false;
    return seq(nm, g_L.mix_name[i]);
}

// activation
static void activate(int id) {
    ensure_layout();
    switch (id) {
    case F_NET:
        g_wifi_secure_wait = false;
        if (!g_demo_wifi && WiFi::DetectedLink() == WiFi::LINK_WIFI &&
            WiFi::GetState() != WIFI_OFF) WiFi::Scan();
        set_page(PG_NET, F_BACK);
        return;
    case F_DND:
        // quiet hours turned Do Not Disturb on: the switch cannot end that, so show the schedule
        if (NotificationManager::DoNotDisturb() && !NotificationManager::DoNotDisturbManual()) {
            ControlCenter::Close();
            SystemSettings::OpenPage("notifications");
        } else toggle_focus_mode();
        return;
    case F_BT:    apply_bt(!g_bt_on); Graphics::MarkUIDirty(); return;
    case F_AIR:   toggle_airplane(); Graphics::MarkUIDirty(); return;
    case F_DARK:  toggle_dark(); return;
    case F_NIGHT: toggle_night(); return;
    case F_MAG:   Magnifier::Toggle(); Graphics::MarkUIDirty(); return;   // saved by the magnifier
    case F_SHOT:
        if (Screenshot::CaptureTimestamped())
            NotificationManager::Post("Screenshot", "Saved to /home/user",
                                      NotificationManager::ICON_SUCCESS, 2400);
        else
            NotificationManager::Post("Screenshot", "Could not save the frame",
                                      NotificationManager::ICON_WARNING, 2400);
        return;
    case F_REC:   toggle_recording(); return;
    case F_PERF:
        // with a battery this is Battery Saver; the overlay stays on f12 (batt pair)
        if (Battery::Present()) PowerSaver::SetManual(!PowerSaver::On());
        else PerfHUD::Toggle();
        Graphics::MarkUIDirty();
        return;
    case F_MUTE:  toggle_mute(); Graphics::MarkUIDirty(); return;
    case F_SOUND: set_page(PG_SOUND, F_BACK); return;
    case F_MEDIA_PREV: MediaPlayerApp::Previous(); return;
    case F_MEDIA_PLAY: MediaPlayerApp::TogglePlayback(); return;
    case F_MEDIA_NEXT: MediaPlayerApp::Next(); return;
    case F_MORE:
        g_more = !g_more;
        g_page_ms = NowMs();
        g_layout_valid = false;
        Graphics::MarkUIDirty();
        return;
    case F_SETTINGS: ControlCenter::Close(); DesktopEnvironment::LaunchSettings(); return;
    case F_LOCK:
        ControlCenter::Close();
        Graphics::MarkUIDirty();
        // from the top of the frame loop: here the gui lock is held, and the lock
        // screen would keep it for as long as the machine stays locked.
        ScreenPower::RequestLock();
        return;
    case F_POWER: set_page(PG_POWER, F_BACK); return;
    case F_BACK: {
        int from = g_page;
        if (from == PG_NET && g_wifi_secure_wait) { wifi_end_password(); set_page(PG_NET, F_BACK); return; }
        set_page(PG_MAIN, from == PG_NET ? F_NET : from == PG_SOUND ? F_SOUND : F_POWER);
        return;
    }
    case F_LINK: {
        const char* pg = g_page == PG_NET ? "network" : "audio";
        ControlCenter::Close();
        SystemSettings::OpenPage(pg);
        return;
    }
    case F_WIFI_SW:
        if (g_demo_wifi) return;
        if (WiFi::DetectedLink() != WiFi::LINK_WIFI) return;
        if (WiFi::GetState() == WIFI_OFF) { WiFi::Enable(); WiFi::Scan(); }
        else WiFi::Disable();
        g_layout_valid = false;
        Graphics::MarkUIDirty();
        return;
    case F_SCAN:
        if (!g_demo_wifi) WiFi::Scan();
        g_layout_valid = false;
        Graphics::MarkUIDirty();
        return;
    case F_PASS: g_wifi_pass_focus = true; Graphics::MarkUIDirty(); return;
    case F_JOIN: wifi_submit_password(); return;
    case F_CANCEL: wifi_end_password(); set_page(PG_NET, F_BACK); return;
    case F_SLEEP: case F_RESTART: case F_SHUTDOWN:
        execute_power_action(id == F_SLEEP ? PA_SLEEP : id == F_RESTART ? PA_RESTART : PA_SHUTDOWN);
        return;
    default: break;
    }
    if (id >= F_NETROW && id < F_NETROW + NET_ROWS) {
        int idx = id - F_NETROW;
        WiFiNetwork* nets = wifi_nets();
        if (nets && idx < wifi_count()) wifi_begin_connect(nets[idx]);
        return;
    }
    if (id >= F_OUTROW && id < F_OUTROW + OUT_ROWS) {
        char nm[24]; bool act = false;
        if (AudioDevices::OutputInfo(id - F_OUTROW, nm, (int)sizeof(nm), nullptr, 0, &act, nullptr) &&
            !act && !AudioDevices::SelectOutput(nm))   // applies its remembered volume
            NotificationManager::Post("Sound", "That output is not available",
                                      NotificationManager::ICON_WARNING, 2400);
        g_layout_valid = false;
        Graphics::MarkUIDirty();
        return;
    }
    if (id >= F_MIXMUTE && id < F_MIXMUTE + MIX_ROWS) {
        char nm[40]; bool mu = false;
        if (mix_row_now(id - F_MIXMUTE, nm, (int)sizeof(nm), nullptr, &mu))
            AudioApps::SetMute(nm, !mu);
        Graphics::MarkUIDirty();
        return;
    }
}

// focus + keyboard
static int focus_index_of(int id) {
    for (int i = 0; i < g_focus_count; i++) if (g_focus[i].id == id) return i;
    return -1;
}
static void focus_step(int dir) {
    if (g_focus_count <= 0) { g_focus_cur = F_NONE; return; }
    int idx = focus_index_of(g_focus_cur);
    if (idx < 0) idx = dir > 0 ? -1 : 0;
    idx = (idx + (dir > 0 ? 1 : g_focus_count - 1)) % g_focus_count;
    g_focus_cur = g_focus[idx].id;
    g_focus_visible = true;
    Graphics::MarkUIDirty();
}
static void focus_spatial(int dx, int dy) {
    if (g_focus_count <= 0) return;
    const FocusItem* cur = FindFocus(g_focus_cur);
    if (!cur) { focus_step(1); return; }
    int cx = cur->r.x + cur->r.w / 2, cy = cur->r.y + cur->r.h / 2;
    int best = -1, best_score = 0x7FFFFFFF;
    for (int i = 0; i < g_focus_count; i++) {
        if (g_focus[i].id == g_focus_cur) continue;
        int x = g_focus[i].r.x + g_focus[i].r.w / 2;
        int y = g_focus[i].r.y + g_focus[i].r.h / 2;
        int ddx = x - cx, ddy = y - cy;
        int primary = dx ? ddx * dx : ddy * dy;
        if (primary <= 2) continue;
        int secondary = dx ? absc(ddy) : absc(ddx);
        int score = primary * 8 + secondary;
        if (score < best_score) { best_score = score; best = i; }
    }
    if (best >= 0) { g_focus_cur = g_focus[best].id; g_focus_visible = true; Graphics::MarkUIDirty(); }
    else focus_step(dx + dy > 0 ? 1 : -1);
}
static bool focus_is_slider(int id) {
    return (id >= F_BRIGHT && id < F_BRIGHT + OUTPUT_MAX) || id == F_VOLUME ||
           (id >= F_MIXVOL && id < F_MIXVOL + MIX_ROWS);
}
// move a slider to pct (abs) or by dir * 5 (rel); persist when done (cc)
static void slider_set(int id, int pct, bool rel, bool persist) {
    ensure_layout();
    if (id >= F_BRIGHT && id < F_BRIGHT + OUTPUT_MAX) {
        int idx = id - F_BRIGHT;
        if (idx >= g_L.bright_n) return;
        int slot = g_L.bright_slot[idx];
        set_brightness(slot, rel ? get_brightness(slot) + pct : pct);
        if (persist) persist_brightness(slot);
    } else if (id == F_VOLUME) {
        apply_volume(rel ? AudioMixer::GetMasterVolume() + pct : pct);
        if (persist) persist_volume();
    } else if (id >= F_MIXVOL && id < F_MIXVOL + MIX_ROWS) {
        char nm[40]; int vol = 100;
        if (mix_row_now(id - F_MIXVOL, nm, (int)sizeof(nm), &vol, nullptr))
            AudioApps::SetVolume(nm, clampi(rel ? vol + pct : pct, 0, 100), persist);
    }
    Graphics::MarkUIDirty();
}

}  // namespace

void ControlCenter::ExecutePowerActionForTest(int action) {
    execute_power_action(action);
}

bool ControlCenter::CapturesKeyboard() {
    return open;
}

bool ControlCenter::HandleKeyEvent(int key, bool shift, bool ctrl, bool alt, bool pressed) {
    (void)ctrl; (void)alt;
    if (!open) return false;
    if (key < 0 || key > KEY_WAKE) return true;
    bool was = g_key_held[key];
    g_key_held[key] = pressed;
    if (!pressed) return true;
    ensure_layout();
    bool typing = g_page == PG_NET && g_wifi_pass_focus && g_focus_cur == F_PASS;

    if (key == KEY_ESC) {
        if (g_page != PG_MAIN) { g_key_activate = F_BACK; Graphics::RequestFrameAt(NowMs() + 1); }
        else ControlCenter::Close();
        return true;
    }
    if (key == KEY_TAB) { focus_step(shift ? -1 : 1); return true; }
    if (key == KEY_UP || key == KEY_DOWN) { focus_spatial(0, key == KEY_DOWN ? 1 : -1); return true; }
    if (key == KEY_LEFT || key == KEY_RIGHT) {
        int dir = key == KEY_RIGHT ? 1 : -1;
        if (focus_is_slider(g_focus_cur)) { g_key_adjust = g_focus_cur; g_key_adjust_dir = dir; }
        else if (!typing) focus_spatial(dir, 0);
        return true;
    }
    if (key == KEY_ENTER || (key == KEY_SPACE && !typing)) {
        if (was) return true;
        if (g_focus_cur != F_NONE) {
            g_key_activate = typing ? F_JOIN : g_focus_cur;
            Graphics::MarkUIDirty();
            Graphics::RequestFrameAt(NowMs() + 1);
        }
        return true;
    }
    if (key == KEY_BACKSPACE || key == KEY_DELETE) {
        if (typing && g_wifi_pass_len > 0) {
            g_wifi_pass[--g_wifi_pass_len] = 0;
            Graphics::MarkUIDirty();
        }
        return true;
    }
    if ((key == KEY_HOME || key == KEY_END) && focus_is_slider(g_focus_cur)) {
        int lo = g_focus_cur < F_VOLUME ? 10 : 0;
        slider_set(g_focus_cur, key == KEY_END ? 100 : lo, false, true);
    }
    return true;
}

bool ControlCenter::HandleChar(char c) {
    if (!open) return false;
    if (g_page == PG_NET && g_wifi_pass_focus && g_focus_cur == F_PASS && c >= 32 && c < 127 && g_wifi_pass_len < (int)sizeof(g_wifi_pass) - 1) {
        g_wifi_pass[g_wifi_pass_len++] = c;
        g_wifi_pass[g_wifi_pass_len] = 0;
        Graphics::MarkUIDirty();
    }
    return true;
}

static int slider_pct_from_mouse(const Rect& track, int mx) {
    if (track.w <= 0) return 0;
    return clampi(((mx - track.x) * 100) / track.w, 0, 100);
}
static const Rect* slider_rect(int id) {
    const FocusItem* f = FindFocus(id);
    return f ? &f->r : nullptr;
}
static void update_drag(int mx) {
    ensure_layout();
    const Rect* r = slider_rect(g_drag_slider);
    if (r) slider_set(g_drag_slider, slider_pct_from_mouse(*r, mx), false, false);
}

// drawing
static void draw_tile(const Rect& r, int id, const CenterColors& t, int a) {
    bool on = false;
    IconKind ic = IC_WIFI;
    const char* label = "";
    char sub[48]; sub[0] = 0;
    switch (id) {
    case F_NET: {
        if (wifi_present()) {
            label = "Wi-Fi";
            on = wifi_on();
            WiFiNetwork* n = WiFi::GetConnectedNetwork();
            if (!on) scpy(sub, "Off", sizeof(sub));
            else if (!g_demo_wifi && WiFi::GetState() == WIFI_CONNECTED && n && n->ssid[0]) scpy(sub, n->ssid, sizeof(sub));
            else if (WiFi::Recovering()) scpy(sub, "Reconnecting...", sizeof(sub));
            else if (WiFi::GetState() == WIFI_CONNECTING) scpy(sub, "Connecting...", sizeof(sub));
            else scpy(sub, "Not connected", sizeof(sub));
        } else {
            NetworkInterface* eth = Network::GetInterface("eth0");
            on = eth && eth->state == NIC_UP;
            ic = IC_ETHERNET;
            label = "Ethernet";
            scpy(sub, on ? "Connected" : "Offline", sizeof(sub));
        }
        break;
    }
    case F_DND:
        ic = IC_MOON; label = "Do Not Disturb";
        on = NotificationManager::DoNotDisturb();   // the switch, or quiet hours
        if (on && !NotificationManager::DoNotDisturbManual()) scpy(sub, "Quiet hours", sizeof(sub));
        else if (on && NotificationManager::HeldCount() > 0) {
            char n[16]; intstr(NotificationManager::HeldCount(), n, sizeof(n));
            scpy(sub, n, sizeof(sub)); sapp(sub, " held", sizeof(sub));
        } else scpy(sub, on ? "On" : "Off", sizeof(sub));
        break;
    case F_BT:   ic = IC_BLUETOOTH; label = "Bluetooth"; on = g_bt_on; scpy(sub, on ? "On" : "Off", sizeof(sub)); break;
    case F_DARK: ic = IC_CONTRAST;  label = "Dark Mode"; on = t.dark;  scpy(sub, on ? "On" : "Off", sizeof(sub)); break;
    case F_AIR:  ic = IC_AIRPLANE;  label = "Airplane";  on = g_airplane; scpy(sub, on ? "On" : "Off", sizeof(sub)); break;
    default: break;
    }
    if (Theme::Active()) {
        const auto& d = Theme::Cur();
        int cx = r.x+r.w/2, cy = r.y+r.h/2;
        if (d.center == Theme::Center::Rows) {
            if (r.hot()) card(r,t,a,true);
            DrawIcon(ic,r.x+10,cy-9,18,t.text,t.panel,a);
            txt(r.x+43,cy-9,14,label,t.text,true);
            Switch(r.x+r.w-52,cy-12,on,t,a,id);
        } else if (d.center == Theme::Center::Dials) {
            cy = r.y+34;
            if (r.hot()) MDraw::RoundRect(r.x,r.y,r.w,r.h,d.r_ctl,t.card_hi,a);
            if (d.depth == Theme::Depth::Hairline) {
                for (int i = 0; i < 32; ++i) {
                    float angle = i*0.19634954f;
                    float dx = WMMotion::Cos(angle), dy = WMMotion::Sin(angle);
                    int outer = i%4 ? 30 : 32;
                    iline(cx+27*dx,cy+27*dy,cx+outer*dx,cy+outer*dy,on?Theme::C().focus:t.dim,a,1);
                }
            }
            disc(id,cx,cy,24,ic,on,t,a);
            ThemeShell::Label(r.x,r.y+72,r.w,12,label,t.text,1,true);
        } else {
            uint32_t bg = on ? t.accent : r.hot() ? t.card_hi : t.card;
            uint32_t fg = on ? t.on_accent : t.text;
            MDraw::RoundRect(r.x,r.y,r.w,r.h,d.r_ctl,bg,a);
            if (d.depth == Theme::Depth::Hard)
                MDraw::RoundOutline(r.x,r.y,r.w,r.h,d.r_ctl,Theme::C().edge,a);
            DrawIcon(ic,r.x+13,cy-10,20,fg,bg,a);
            ThemeShell::Label(r.x+43,cy-18,r.w-52,14,label,fg,1);
            ThemeShell::Label(r.x+43,cy+2,r.w-52,13,sub,on ? fg : t.dim);
        }
        return;
    }
    card(r, t, a, r.hot());
    disc((uint32_t)id, r.x + 12 + 17, r.y + r.h / 2, 17, ic, on, t, a);
    int tx = r.x + 56, tw = r.w - 56 - (id == F_NET ? 20 : 8);
    char lb[40], sb[48];
    fit_text(lb, sizeof(lb), 13.0f, label, tw, true);
    fit_text(sb, sizeof(sb), 11.5f, sub, tw);
    txt(tx, r.y + 11, 13.0f, lb, t.text, true);
    txt(tx, r.y + 30, 11.5f, sb, t.dim);
    if (id == F_NET) chevron(r.x + r.w - 14, r.y + r.h / 2, 4, 0, t.dim, a);
}

static void draw_extra(const Rect& r, int id, const CenterColors& t, int a) {
    bool on = false;
    IconKind ic = IC_CONTRAST;
    const char* label = "";
    switch (id) {
    case F_DARK:  ic = IC_CONTRAST; label = "Dark Mode"; on = t.dark; break;
    case F_NIGHT:
        g_night_light = NightLight::IsOn();   // the schedule may have flipped it
        ic = IC_NIGHT; label = "Night Light"; on = g_night_light; break;
    case F_MAG:   ic = IC_MAGNIFY; label = "Magnifier"; on = Magnifier::IsOn(); break;
    case F_SHOT:  ic = IC_CAMERA;  label = "Screenshot"; break;
    case F_REC:   ic = g_recording ? IC_STOP : IC_RECORD; label = g_recording ? "Stop" : "Record"; on = g_recording; break;
    case F_PERF:
        if (Battery::Present()) { ic = IC_BATTERY; label = "Battery Saver"; on = PowerSaver::On(); }
        else { ic = IC_PULSE; label = "Performance"; on = PerfHUD::IsVisible(); }
        break;
    default: break;
    }
    card(r, t, a, r.hot());
    disc((uint32_t)id, r.x + r.w / 2, r.y + 8 + 15, 15, ic, on, t, a);
    char lb[32];
    fit_text(lb, sizeof(lb), 11.5f, label, r.w - 8);
    txt_center(r.x + r.w / 2, r.y + 43, 11.5f, lb, t.text);
}

static void draw_main(const CenterColors& t, int a) {
    const Layout& L = g_L;
    for (int i = 0; i < L.tile_n; i++) draw_tile(L.tile[i], L.tile_id[i], t, a);

    // brightness and volume (cc)
    if (!Theme::Active()) card(L.sliders, t, a, false);   // themes put the sliders on the panel itself
    else if (Theme::Cur().depth == Theme::Depth::Hairline) MDraw::RoundRect(L.sliders.x,L.sliders.y,L.sliders.w,1,0,Theme::Opaque(Theme::C().edge),a/2);
    for (int i = 0; i < L.bright_n; i++) {
        const Rect& r = L.bright[i];
        DrawIcon(IC_SUN, L.sliders.x + 15, r.y + 2, 20, t.dim, t.card, a);
        slider(r, get_brightness(L.bright_slot[i]), t, a);
        if (L.bright_n > 1) {   // more than one display: say which (cc)
            const Output* o = Outputs::Get(L.bright_slot[i]);
            char nm[16];
            if (o && o->name[0]) fit_text(nm, sizeof(nm), 10.5f, o->name, 34);
            else { nm[0] = (char)('1' + L.bright_slot[i]); nm[1] = 0; }
            txt_center(L.sound.x + L.sound.w / 2, mid_y(r.y, r.h, 10.5f), 10.5f, nm, t.dim);
        }
    }
    bool muted = AudioMixer::GetMasterMute();
    icon_button(L.mute, muted ? IC_MUTE : IC_SPEAKER, muted ? t.danger : t.dim, t, a, false);
    slider(L.vol, muted ? 0 : AudioMixer::GetMasterVolume(), t, a);
    if (L.sound.hot()) MDraw::Circle(L.sound.x + 16, L.sound.y + 16, 16, t.card_hi, a);
    chevron(L.sound.x + 17, L.sound.y + 16, 4, 0, t.dim, a);

    // now playing (cc)
    if (L.media.w > 0) {
        card(L.media, t, a, false);
        const char* title = MediaPlayerApp::NowPlayingTitle();
        char tb[64];
        int tw = L.media_btn[0].x - L.media.x - 20;
        fit_text(tb, sizeof(tb), 13.0f, title && title[0] ? title : "Media Player", tw, true);
        txt(L.media.x + 14, L.media.y + 11, 13.0f, tb, t.text, true);
        txt(L.media.x + 14, L.media.y + 30, 11.5f,
            MediaPlayerApp::IsPlayingNow() ? "Playing" : (MediaPlayerApp::IsPausedNow() ? "Paused" : "Ready"), t.dim);
        int prog = MediaPlayerApp::NowPlayingProgress();
        if (prog > 0) MDraw::RoundRect(L.media.x + 14, L.media.y + L.media.h - 6, ((L.media.w - 28) * clampi(prog, 0, 100)) / 100, 2, 1, t.accent, a);
        IconKind bi[3] = { IC_PREV, MediaPlayerApp::IsPlayingNow() ? IC_PAUSE : IC_PLAY, IC_NEXT };
        for (int i = 0; i < 3; i++) icon_button(L.media_btn[i], bi[i], t.text, t, a, false);
    }

    // the bottom row (cc)
    {
        const Rect& r = L.more;
        if (r.hot()) MDraw::RoundRect(r.x, r.y, r.w, r.h, r.h / 2, t.card_hi, alpha_fade(a, 220));
        int ty = mid_y(r.y, r.h, 12.5f);
        txt(r.x + 12, ty, 12.5f, "More", t.dim, true);
        int cx = r.x + 12 + FontTTF::MeasureText(12.5f, "More", true) + 12;
        chevron(cx, r.y + r.h / 2, 4, g_more ? 3 : 2, t.dim, a);
    }
    if (Battery::Present()) {   // the level, right of More; details live in the battery menu (cc)
        int bp = clampi(Battery::Percent(), 0, 100);
        bool low = bp <= PowerSaver::Threshold() && Battery::GetState() == Battery::S_DISCHARGING;
        char pb[16]; intstr(bp, pb, sizeof(pb)); sapp(pb, "%", sizeof(pb));
        int fy = L.foot[0].y;
        int tx = L.foot[0].x - 10 - FontTTF::MeasureText(12.5f, pb, true);
        txt(tx, mid_y(fy, 36, 12.5f), 12.5f, pb, low ? t.warn : t.dim, true);
        DrawIcon(IC_BATTERY, tx - 26, fy + 8, 20, low ? t.warn : t.dim, t.panel, a);
    }
    static const IconKind fic[3] = { IC_GEAR, IC_LOCK, IC_POWER };
    for (int i = 0; i < 3; i++) icon_button(L.foot[i], fic[i], t.text, t, a, true);
    for (int i = 0; i < L.extra_n; i++) draw_extra(L.extra[i], L.extra_id[i], t, a);
}

static void draw_header(const char* title, const CenterColors& t, int a) {
    const Layout& L = g_L;
    if (L.back.hot()) MDraw::Circle(L.back.x + 16, L.back.y + 16, 16, t.card_hi, a);
    chevron(L.back.x + 15, L.back.y + 16, 5, 1, t.text, a);
    txt(L.back.x + 40, mid_y(L.back.y, 32, 16.0f), 16.0f, title, t.text, true);
    if (L.wifi_sw.w > 0) Switch(L.wifi_sw.x, L.wifi_sw.y, wifi_on(), t, a, 0x77);
}

static void draw_net_page(const CenterColors& t, int a) {
    const Layout& L = g_L;
    draw_header(wifi_present() ? "Wi-Fi" : "Network", t, a);
    int x = L.panel.x + PAD, w = L.panel.w - 2 * PAD;
    if (g_wifi_secure_wait) {
        char line[96];
        scpy(line, "Password for ", sizeof(line));
        sapp(line, g_wifi_ssid, sizeof(line));
        char fl[96];
        fit_text(fl, sizeof(fl), 12.5f, line, w - 4);
        txt(x + 2, L.label_y, 12.5f, fl, t.dim);
        Rect f = L.pass;
        card(f, t, a, false, 10);
        int dots = g_wifi_pass_len > 28 ? 28 : g_wifi_pass_len;
        int ty = mid_y(f.y, f.h, 13.0f);
        if (dots) {
            for (int i = 0; i < dots; i++) MDraw::Circle(f.x + 16 + i * 10, f.y + f.h / 2, 3, t.text, a);
        } else txt(f.x + 12, ty, 13.0f, "Password", t.dim);
        if (g_wifi_pass_focus) {
            int cx = dots ? f.x + 16 + dots * 10 - 3 : f.x + 11;
            MDraw::RoundRect(cx, f.y + 9, 2, f.h - 18, 1, t.accent, a);
        }
        card(L.cancel, t, a, L.cancel.hot(), 10);
        txt_center(L.cancel.x + L.cancel.w / 2, mid_y(L.cancel.y, L.cancel.h, 13.0f), 13.0f, "Cancel", t.text, true);
        MDraw::RoundRect(L.join.x, L.join.y, L.join.w, L.join.h, 10,
                         L.join.hot() ? mixc(t.accent, 0xFFFFFFFFu, 30) : t.accent, a);
        txt_center(L.join.x + L.join.w / 2, mid_y(L.join.y, L.join.h, 13.0f), 13.0f, "Join", t.on_accent, true);
        return;
    }
    if (L.eth.w > 0) {
        NetworkInterface* eth = Network::GetInterface("eth0");
        bool up = eth && eth->state == NIC_UP;
        card(L.eth, t, a, false, 10);
        disc(0x78, L.eth.x + 12 + 13, L.eth.y + L.eth.h / 2, 13, IC_ETHERNET, up, t, a);
        txt(L.eth.x + 48, L.eth.y + 8, 13.0f, "Ethernet", t.text, true);
        char ns[48];
        if (up) { scpy(ns, "Connected, ", sizeof(ns)); char ip[32]; Network::IPToString(eth->ip, ip, sizeof(ip)); sapp(ns, ip, sizeof(ns)); }
        else scpy(ns, WiFi::DetectedLink() == WiFi::LINK_ETHERNET ? "Waiting for link" : "Offline", sizeof(ns));
        txt(L.eth.x + 48, L.eth.y + 26, 11.5f, ns, t.dim);
    }
    WiFiNetwork* nets = wifi_nets();
    for (int i = 0; i < L.row_n; i++) {
        const Rect& r = L.row[i];
        const WiFiNetwork& n = nets[i];
        if (r.hot()) MDraw::RoundRect(r.x, r.y, r.w, r.h, 10, t.card_hi, alpha_fade(a, 235));
        int bars = n.signal_strength >= -50 ? 4 : n.signal_strength >= -65 ? 3 :
                   n.signal_strength >= -75 ? 2 : 1;
        int bx = r.x + 12, by = r.y + r.h / 2 + 6;
        for (int b = 0; b < 4; b++) {
            int bh = 4 + b * 3;
            MDraw::RoundRect(bx + b * 5, by - bh, 3, bh, 1, b < bars ? t.text : t.track, a);
        }
        char name[48];
        fit_text(name, sizeof(name), 13.0f, n.ssid, r.w - 90, n.connected);
        txt(r.x + 44, mid_y(r.y, r.h, 13.0f), 13.0f, name, t.text, n.connected);
        if (n.connected) DrawIcon(IC_CHECK, r.x + r.w - 30, r.y + (r.h - 18) / 2, 18, t.accent, t.card_hi, a);
        else if (n.security != WIFI_OPEN) DrawIcon(IC_LOCK, r.x + r.w - 28, r.y + (r.h - 16) / 2, 16, t.dim, t.card_hi, a);
    }
    if (L.row_n == 0) {
        const char* note = !wifi_present() ? "No Wi-Fi adapter"
                         : !wifi_on() ? "Wi-Fi is off"
                         : WiFi::GetState() == WIFI_SCANNING ? "Scanning..." : "No networks found";
        txt(x + 2, L.note_y + 4, 12.5f, note, t.dim);
    }
    link_row(L.link, "Network settings", t, a);
    if (L.scan.w > 0) {
        card(L.scan, t, a, L.scan.hot(), 10);
        txt_center(L.scan.x + L.scan.w / 2, mid_y(L.scan.y, L.scan.h, 12.5f), 12.5f, "Scan", t.text);
    }
}

struct MixOps {
    void round(int x, int y, int w, int h, int r, uint32_t c) { MDraw::RoundRect(x, y, w, h, r, c, 255); }
    void disc(int cx, int cy, int r, uint32_t c) { MDraw::Circle(cx, cy, r, c, 255); }
    void text(int x, int y, float px, const char* s, uint32_t c) { txt(x, y, px, s, c, true); }
};

// output devices, then every app playing sound: icon, name, level, a slider
// with a live meter under it and a mute button (mixer)
static void draw_sound_page(const CenterColors& t, int a) {
    const Layout& L = g_L;
    draw_header("Sound", t, a);
    int x = L.panel.x + PAD;
    if (L.row_n) section_label(x, L.label_y, "Output", t);
    for (int i = 0; i < L.row_n; i++) {
        char lb[48]; bool sel = false;
        if (!AudioDevices::OutputInfo(i, nullptr, 0, lb, (int)sizeof(lb), &sel, nullptr)) continue;
        const Rect& r = L.row[i];
        list_row(r, IC_SPEAKER, true, lb, sel ? t.text : t.dim, t, a, sel);
        if (sel) DrawIcon(IC_CHECK, r.x + r.w - 30, r.y + (r.h - 18) / 2, 18, t.accent, t.card_hi, a);
    }
    section_label(x, L.label2_y, "Apps", t);
    int now_n = AudioApps::Count();
    if (now_n > MIX_ROWS) now_n = MIX_ROWS;
    if (now_n != L.mix_n) { g_layout_valid = false; Graphics::MarkUIDirty(); }   // rows changed: relayout next frame
    if (L.mix_n == 0) txt(x + 2, L.note_y + 4, 12.5f, "No app is playing sound", t.dim);
    bool moving = false;
    for (int i = 0; i < L.mix_n; i++) {
        char nm[40]; int vol = 100, peak = 0; bool mu = false, pl = true;
        if (!AudioApps::Info(i, nm, (int)sizeof(nm), &vol, &mu, &peak, &pl)) continue;
        const Rect& row = L.mix_row[i];
        MixOps ops;
        MixerGlyph::Draw(ops, nm, row.x + 2, row.y + 10, 26);
        char lb[40];
        fit_text(lb, sizeof(lb), 12.5f, nm, row.w - 38 - 90, true);
        txt(row.x + 38, row.y + 2, 12.5f, lb, t.text, true);
        char vv[12];
        if (mu) scpy(vv, "Muted", sizeof(vv));
        else { intstr(vol, vv, sizeof(vv)); sapp(vv, "%", sizeof(vv)); }
        txt_right(L.mix_vol[i].x + L.mix_vol[i].w, row.y + 2, 12.0f, vv, mu ? t.danger : t.dim);
        const Rect& tr = L.mix_vol[i];
        slider(tr, mu ? 0 : vol, t, a);
        // level meter: a hairline under the slider
        int mw = tr.w, my0 = tr.y + tr.h;
        int fw = mu ? 0 : mw * clampi(peak, 0, 100) / 100;
        if (fw > 1) MDraw::RoundRect(tr.x, my0, fw, 2, 1,
                                     peak >= 90 ? t.danger : (peak >= 75 ? t.warn : t.success), a);
        if (peak > 0 && pl && !mu) moving = true;
        icon_button(L.mix_mute[i], mu ? IC_MUTE : IC_SPEAKER, mu ? t.danger : t.dim, t, a, false);
    }
    // the meters move on their own: ask for the next frame while the list is open
    if (moving) Graphics::RequestFrameAt(NowMs() + 33);
    link_row(L.link, "Sound settings", t, a);
}

static void draw_power_page(const CenterColors& t, int a) {
    const Layout& L = g_L;
    draw_header("Power", t, a);
    static const IconKind ic[3] = { IC_MOON, IC_RESTART, IC_POWER };
    static const char* lb[3] = { "Sleep", "Restart", "Shut Down" };
    for (int i = 0; i < 3; i++) {
        const Rect& r = L.row[i];
        card(r, t, a, r.hot(), 10);
        uint32_t ink = i == 2 ? t.danger : t.text;
        DrawIcon(ic[i], r.x + 12, r.y + (r.h - 20) / 2, 20, ink, r.hot() ? t.card_hi : t.card, a);
        txt(r.x + 44, mid_y(r.y, r.h, 13.5f), 13.5f, lb[i], ink, true);
    }
    txt(L.panel.x + PAD + 2, L.note_y, 11.5f, "Open apps close. Unsaved work is lost.", t.dim);
}

static void draw_recording_badge() {
    if (!g_recording) return;
    int ox = 0, oy = 0, ow = screen_w;
    if (Outputs::Multi()) {
        const Output* o = Outputs::Get(0);
        if (o) { ox = o->x; oy = o->y; ow = o->w; }
    }
    uint32_t now = NowMs();
    int sec = (int)((now - g_rec_start_ms) / 1000u);
    char line[32];
    scpy(line, "REC  ", sizeof(line));
    char n[8]; intstr(sec / 60, n, sizeof(n)); sapp(line, n, sizeof(line)); sapp(line, ":", sizeof(line));
    intstr(sec % 60, n, sizeof(n)); if (sec % 60 < 10) sapp(line, "0", sizeof(line)); sapp(line, n, sizeof(line));
    int w = 110, h = 26;
    int x = ox + ow - w - 14;
    int y = oy + 34;
    MDraw::Shadow(x, y, w, h, 10, 8, 4, 80);
    MDraw::RoundRect(x, y, w, h, 10, 0xFF171820, 0xFF171820, 220);
    MDraw::Circle(x + 17, y + h / 2, 5, 0xFFFF453Au, 255);
    txt(x + 30, y + 4, 12.5f, line, 0xFFFFFFFFu, true);
}

// kurono.ccdemo=A+B: screenshot rig only. A few seconds after boot, open the
// Control Center by itself: "1" plain, "more" with the More row open, "mixer"
// on the Sound page, "net" on the network page, "wifi" adds three pretend
// networks, "power" on the Power page, "light"/"dark" the theme (not saved),
// "bottom" anchored at the classic tray, "focus" with the focus ring shown. (cc)
static bool demo_has(const char* v, const char* w) {
    for (const char* p = v; *p; ) {
        const char* q = w;
        const char* s = p;
        while (*q && *s == *q) { s++; q++; }
        if (!*q && (*s == 0 || *s == '+')) return true;
        while (*p && *p != '+') p++;
        if (*p == '+') p++;
    }
    return false;
}
static void demo_tick(uint32_t now) {
    static int state = -1;
    static char val[48];
    if (state < 0) {
        state = 0;
        const char* c = Kos::Cmdline();
        static const char tok[] = "kurono.ccdemo=";
        for (const char* p = c; p && *p; p++) {
            int i = 0;
            while (tok[i] && p[i] == tok[i]) i++;
            if (tok[i] || (p != c && p[-1] != ' ')) continue;
            int k = 0;
            for (const char* s = p + i; *s && *s != ' ' && k < (int)sizeof(val) - 1; s++) val[k++] = *s;
            val[k] = 0;
            state = k > 0 ? 1 : 0;
            break;
        }
        if (state == 1 && demo_has(val, "wifi")) {
            static const char* names[3] = { "Kurono Lab", "Cafe Guest", "Home 5G" };
            static const int sig[3] = { -48, -70, -60 };
            for (int i = 0; i < 3; i++) {
                for (int b = 0; b < (int)sizeof(WiFiNetwork); b++) ((uint8_t*)&g_demo_nets[i])[b] = 0;
                scpy(g_demo_nets[i].ssid, names[i], sizeof(g_demo_nets[i].ssid));
                g_demo_nets[i].signal_strength = sig[i];
                g_demo_nets[i].security = i == 1 ? WIFI_OPEN : WIFI_WPA2;
            }
            g_demo_wifi = true;
        }
    }
    if (state != 1 || ControlCenter::IsOpen()) return;
    if (now <= 14000u) {
        // the desktop idles when nothing is dirty, so Tick would not run
        // again by itself: wake every 500 ms until the demo time. (mixer)
        Graphics::RequestFrameAt(now + 500u);
        return;
    }
    state = 2;
    if (demo_has(val, "light") || demo_has(val, "dark")) {
        UIConfig::Set("ui.appearance", demo_has(val, "light") ? "light" : "dark");
        UIStyle::Apply();
    }
    if (demo_has(val, "bottom")) ControlCenter::OpenAt(screen_w - 110, screen_h - 44);   // the classic tray
    else ControlCenter::Open();
    g_more = demo_has(val, "more");
    g_focus_visible = demo_has(val, "focus");
    if (demo_has(val, "mixer")) set_page(PG_SOUND, F_BACK);
    else if (demo_has(val, "net") || demo_has(val, "wifi")) set_page(PG_NET, F_BACK);
    else if (demo_has(val, "power")) set_page(PG_POWER, F_BACK);
    Graphics::MarkUIDirty();
}

// public api
static bool g_inited = false;

void ControlCenter::Init(int sw, int sh) {
    screen_w = sw;
    screen_h = sh;
    open = false;
    g_page = PG_MAIN;
    g_drag_slider = F_NONE;
    g_recording = false;
    g_layout_valid = false;
    g_spring_init = false;
    WMMotion::SpringSet(g_spring, 0.0f);
    g_last_ms = NowMs();
    if (!g_inited) {
        g_inited = true;
        int prim = clampi(UIConfig::Int("display.brightness", 100), 10, 100);
        char key[40];
        for (int i = 0; i < OUTPUT_MAX; i++) {
            int v = prim;
            if (i > 0) {
                scpy(key, "display.brightness.", sizeof(key));
                char n[8]; intstr(i, n, sizeof(n)); sapp(key, n, sizeof(key));
                v = UIConfig::Int(key, prim);
            }
            Graphics::SetOutputBrightness(i, clampi(v, 10, 100));
        }
        NightLight::Init();
        g_night_light = NightLight::IsOn();
        g_focus_mode = UIConfig::Int("ui.dnd", 0) != 0;
        NotificationManager::SetDoNotDisturb(g_focus_mode);
        g_airplane = UIConfig::Int("network.airplane", 0) != 0;
        if (g_airplane && WiFi::DetectedLink() == WiFi::LINK_WIFI) WiFi::Disable();
        refresh_bt();
        if (g_bt_present && UIConfig::Int("ui.bluetooth", 0)) apply_bt(true);
    }
}

void ControlCenter::OnScreenResize(int sw, int sh) {
    screen_w = sw;
    screen_h = sh;
    g_layout_valid = false;
}

void ControlCenter::Open() {
    int ox = 0, oy = 0, ow = screen_w > 0 ? screen_w : 1024;
    g_out_idx = 0;
    if (Outputs::Multi()) {
        const Output* o = Outputs::Get(0);
        if (o) { ox = o->x; oy = o->y; ow = o->w; }
    }
    OpenAt(ox + ow - 110, oy + 32);
}

void ControlCenter::OpenAt(int anchor_x, int anchor_y) {
    g_anchor_x = anchor_x;
    g_anchor_y = anchor_y;
    g_out_idx = Outputs::Multi() ? Outputs::Nearest(anchor_x, anchor_y) : 0;
    if (!open) {
        g_focus_cur = F_NONE;
        g_focus_visible = false;
        g_page = PG_MAIN;
    }
    open = true;
    if (!g_spring_init) { WMMotion::SpringSet(g_spring, 0.0f); g_spring_init = true; }
    g_spring.t = 1.0f;
    g_layout_valid = false;
    Graphics::RequestFrameAt(NowMs() + 1);
    Graphics::MarkUIDirty();
}

void ControlCenter::ToggleAt(int ax, int ay) {
    if (open) Close();
    else OpenAt(ax, ay);
}

void ControlCenter::Toggle() {
    if (open) Close();
    else Open();
}

void ControlCenter::Close() {
    open = false;
    g_drag_slider = F_NONE;
    if (g_wifi_secure_wait || g_wifi_pass_len) wifi_end_password();
    if (g_spring_init) g_spring.t = 0.0f;
    Graphics::RequestFrameAt(NowMs() + 1);
    Graphics::MarkUIDirty();
}

bool ControlCenter::IsOpen() { return open; }
bool ControlCenter::IsAnimating() {
    if (!g_spring_init) return false;
    return !WMMotion::SpringRest(g_spring, 0.012f);
}
int ControlCenter::GetX() { return panel_x; }
int ControlCenter::GetY() { return panel_y; }
int ControlCenter::GetW() { return panel_w; }
int ControlCenter::GetH() { return panel_h; }

void ControlCenter::Tick() {
    uint32_t now = NowMs();
    uint32_t dt = (g_last_ms == 0) ? 16u : (now - g_last_ms);
    if (dt > 50u) dt = 50u;
    g_last_ms = now;
    if (!g_spring_init) { WMMotion::SpringSet(g_spring, 0.0f); g_spring_init = true; }
    auto spring = Theme::Active() ? Theme::Cur().menu : Theme::SpringP{0.28f,0.82f};
    WMMotion::SpringStep(g_spring, spring.response, spring.damping, (float)dt / 1000.0f);

    demo_tick(now);

    if (g_recording) {
        record_capture_if_due();
        Graphics::RequestFrameAt(now + 500u);
    }
    if (open) {
        uint32_t next = now + 1000u;
        if (MediaPlayerApp::IsPlayingNow()) next = now + 500u;
        Graphics::RequestFrameAt(next);
    }
    if (g_key_adjust != F_NONE) {
        int id = g_key_adjust, dir = g_key_adjust_dir;
        g_key_adjust = F_NONE; g_key_adjust_dir = 0;
        slider_set(id, dir * 5, true, true);
    }
    if (g_key_activate != F_NONE) {
        int id = g_key_activate;
        g_key_activate = F_NONE;
        activate(id);
    }
}

void ControlCenter::Render() {
    Tick();
    if (!open && WMMotion::SpringRest(g_spring, 0.012f)) {
        draw_recording_badge();
        return;
    }
    int tq = (int)(g_spring.x * 255.0f + 0.5f);
    if (tq <= 1) { draw_recording_badge(); return; }
    if (tq > 255) tq = 255;

    build_layout();
    CenterColors t = ThemeNow();
    Layout& L = g_L;

    // the panel draws with helpers that mark nothing, so under the damage scissor it was
    // only drawn once. mark its box every time it is drawn, and mark the previous box too
    // when a page makes it shorter.
    static Rect s_last = { 0, 0, 0, 0 };
    Rect box = { L.panel.x - 48, L.panel.y - 32, L.panel.w + 96, L.panel.h + 96 };
    if (Theme::Active()) box = { L.panel.x-56, L.panel.y-45, L.panel.w+112, L.panel.h+116 };
    if (Graphics::ScissorEnabled()) {
        Graphics::MarkDirty(box.x, box.y, box.w, box.h);
        if (s_last.w > 0 && (s_last.y != box.y || s_last.h != box.h || s_last.x != box.x))
            Graphics::MarkDirty(s_last.x, s_last.y, s_last.w, s_last.h);
    }
    s_last = box;

    // the caster is the panel itself: SoftShadow leaves the caster's inside
    // unshaded, so a caster moved down left a light strip under the panel (cc)
    if (Theme::Active()) ThemeShell::Surface(L.panel.x,L.panel.y,L.panel.w,L.panel.h,tq);
    else {
    WMMotion::SoftShadow((float)L.panel.x, (float)L.panel.y,
                         (float)L.panel.w, (float)L.panel.h, 20.0f, 22.0f, 12.0f,
                         (t.dark ? 150 : 80) * tq / 255, false);
    MDraw::RoundRect(L.panel.x, L.panel.y, L.panel.w, L.panel.h, 20,
                     t.panel, t.panel2, 246 * tq / 255);
    MDraw::RoundOutline(L.panel.x, L.panel.y, L.panel.w, L.panel.h, 20, t.line,
                        (t.dark ? 30 : 16) * tq / 255);

    }
    int ca = (tq - 30) * 255 / 225;
    // a new page (or the More row) fades in over 140 ms (cc)
    uint32_t since = NowMs() - g_page_ms;
    if (since < 140u) {
        ca = ca * (int)(60u + since * 195u / 140u) / 255;
        Graphics::RequestFrameAt(NowMs() + 16);
    }
    ca = clampi(ca, 0, 255);
    CenterColors dt = t;
    if (ca < 255) {
        dt.text = fade(t.text, t, ca);
        dt.dim = fade(t.dim, t, ca);
        dt.accent = fade(t.accent, t, ca);
        dt.on_accent = fade(t.on_accent, t, ca);
        dt.danger = fade(t.danger, t, ca);
        dt.success = fade(t.success, t, ca);
        dt.warn = fade(t.warn, t, ca);
    }
    if (ca > 12) {
        if (g_page == PG_MAIN) draw_main(dt, ca);
        else if (g_page == PG_NET) draw_net_page(dt, ca);
        else if (g_page == PG_SOUND) draw_sound_page(dt, ca);
        else draw_power_page(dt, ca);
        DrawFocusRing(dt, ca);
    }
    if (!open && tq > 1) draw_recording_badge();
}

bool ControlCenter::HandleClick(int mx, int my) {
    if (!open) return false;
    build_layout();
    g_focus_visible = false;
    if (!g_L.panel.hit(mx, my)) {
        Close();
        return true;
    }
    // every control is in the focus list: the first one under the pointer
    // takes the click; a slider starts a drag (cc)
    for (int i = 0; i < g_focus_count; i++) {
        const FocusItem& f = g_focus[i];
        Rect r = f.r;
        if (focus_is_slider(f.id)) { r.x -= 6; r.w += 12; r.y -= 4; r.h += 8; }
        if (!r.hit(mx, my)) continue;
        int id = f.id;
        if (focus_is_slider(id)) {
            g_drag_slider = id;
            g_focus_cur = id;
            update_drag(mx);
            return true;
        }
        if (id != F_PASS && g_page == PG_NET) g_wifi_pass_focus = false;
        g_focus_cur = id;
        activate(id);
        Graphics::MarkUIDirty();
        return true;
    }
    return true;
}

void ControlCenter::HandleMouse(int mx, int my, bool down) {
    (void)my;
    if (!open) return;
    if (!down) {
        // the drag ended: remember the level (mixer: per app)
        if (g_drag_slider != F_NONE) {
            int id = g_drag_slider;
            g_drag_slider = F_NONE;
            const Rect* r = slider_rect(id);
            if (r) slider_set(id, slider_pct_from_mouse(*r, mx), false, true);
        }
        return;
    }
    if (g_drag_slider == F_NONE) return;
    update_drag(mx);
}

// end of file.

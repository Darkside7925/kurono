//  kurono themes: loader, ui.theme, light/dark/auto and shell geometry. the data
//  is /system/themes/*.theme (key=value); the six built-in texts are linked in and
//  written there at boot so third party files can sit beside them.
#include "theme.h"
#include "style.h"
#include "kss.h"
#include "../fs/kvfs.h"
#include "../kernel/heap.h"
#include "../drivers/timer.h"
#include "../kernel/time.h"
#include "../system/ui_config.h"
#include "../drivers/graphics.h"
#include "../drivers/serial.h"

namespace Theme {

namespace {

#include "theme_data.inc"

const int MAX_THEMES = 12;
Def      g_themes[MAX_THEMES];
int      g_count = 0;
int      g_cur = -1;          // index of the applied theme, -1 = kurono
bool     g_dark = true;
bool     g_inited = false;
uint32_t g_gen = 1;
uint32_t g_seen_ver = 0, g_seen_ms = 0;
bool     g_pending = false;
bool     g_booting = false;

bool seq(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
void scopy(char* d, const char* s, int cap) {
    int i = 0;
    for (; s[i] && i < cap - 1; i++) d[i] = s[i];
    d[i] = 0;
}
int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
// #RRGGBB or #AARRGGBB, keeps the old value on junk
void color(uint32_t& out, const char* v) {
    if (*v != '#') return;
    uint32_t r = 0; int n = 0;
    for (v++; *v; v++, n++) { int h = hexv(*v); if (h < 0 || n >= 8) return; r = (r << 4) | (uint32_t)h; }
    if (n == 6) out = 0xFF000000u | r;
    else if (n == 8) out = r;
}
int num(const char* v, int lo, int hi, int def) {
    bool neg = *v == '-';
    if (neg) v++;
    if (*v < '0' || *v > '9') return def;
    long r = 0;
    while (*v >= '0' && *v <= '9' && r < 1000000) r = r * 10 + (*v++ - '0');
    if (neg) r = -r;
    return r < lo ? lo : r > hi ? hi : (int)r;
}
// "180,1000" = 0.18 s response, damping 1.0
void spring(SpringP& s, const char* v) {
    int a = num(v, 20, 2000, 0);
    while (*v && *v != ',') v++;
    if (!a || *v != ',') return;
    int b = num(v + 1, 100, 2000, 0);
    if (!b) return;
    s.response = a / 1000.0f;
    s.damping = b / 1000.0f;
}
// index of v in a "a|b|c" list, else def
int pick(const char* v, const char* list, int def) {
    int idx = 0;
    const char* p = list;
    for (;;) {
        const char* a = v;
        while (*a && *p == *a) { p++; a++; }
        if (!*a && (*p == '|' || !*p)) return idx;
        while (*p && *p != '|') p++;
        if (!*p) return def;
        p++; idx++;
    }
}

const char* const COLOR_KEYS[] = {
    "bg", "win", "win2", "card", "hover", "sel", "panel", "panel2", "line", "edge",
    "text", "text2", "text3", "accent", "accentInk", "focus", "ok", "danger", "shadow",
    "label", "labelInk", "cursor", "cursorLine", "iconInk", "lockInk", "scrim",
    "termBg", "termText", "termHi",
};
const char* const APP_KEYS[APP_SLOTS] = { "files", "term", "set", "calc", "web", "clock", "media", "store" };
static_assert(sizeof(Colors) == sizeof(COLOR_KEYS) / sizeof(COLOR_KEYS[0]) * 4, "colors and keys differ");

// a theme that sets nothing still looks sane: ink's shapes.
void defaults(Def& d) {
    __builtin_memset(&d, 0, sizeof(d));
    for (int m = 0; m < 2; m++) {
        uint32_t* c = (uint32_t*)&d.modes[m];
        uint32_t bg = m ? 0xFF1C1C1Fu : 0xFFF5F5F7u, fg = m ? 0xFFF0F0F2u : 0xFF1C1C1Eu;
        for (unsigned i = 0; i < sizeof(Colors) / 4; i++) c[i] = fg;
        Colors& k = d.modes[m];
        k.bg = k.win = k.win2 = k.card = k.panel = k.panel2 = k.label = k.accentInk = k.cursorLine = k.termBg = bg;
        k.hover = k.sel = m ? 0xFF35353Au : 0xFFE4E4E8u;
        k.line = k.edge = m ? 0x20FFFFFFu : 0x20000000u;
        k.accent = k.focus = 0xFF0A84FFu;
        k.shadow = 0x60000000u; k.scrim = 0;
        k.termBg = k.termText = k.termHi = 0;   // unset: the window's colours, see Reload
    }
    scopy(d.font_ui, "Inter", 16); scopy(d.font_display, "Inter", 16); scopy(d.font_mono, "DJM", 16);
    d.display_weight = 700;
    d.r_win = 12; d.r_ctl = 8; d.r_pop = 16; d.r_tile = 12;
    d.title_h = 40; d.bar_h = 30; d.dock_size = 48; d.frost = 0;
    for (int i = 0; i < APP_SLOTS; i++) d.app_color[i] = 0xFF5A6472u;
    d.snap = {0.18f, 1.0f}; d.menu = {0.16f, 0.92f}; d.pop = {0.28f, 0.72f};
    d.glide = {0.34f, 0.88f}; d.drift = {0.55f, 1.0f}; d.fade = {0.2f, 1.0f};
    d.stagger_ms = 18; d.sw = Switch::Bloom; d.sw_ms = 420; d.order = 100;
}

void set_key(Def& d, const char* k, const char* v) {
    for (int m = 0; m < 2; m++) {
        const char* p = k;
        const char* pre = m ? "dark." : "light.";
        while (*pre && *p == *pre) { p++; pre++; }
        if (*pre) continue;
        for (unsigned i = 0; i < sizeof(Colors) / 4; i++)
            if (seq(p, COLOR_KEYS[i])) { color(((uint32_t*)&d.modes[m])[i], v); return; }
        return;
    }
    if ((k[0] == 'a' && k[1] == 'p' && k[2] == 'p' && k[3] == '.') || (k[0] == 'i' && k[1] == 'n' && k[2] == 'k' && k[3] == '.')) {
        for (int i = 0; i < APP_SLOTS; i++)
            if (seq(k + 4, APP_KEYS[i])) color(k[0] == 'a' ? d.app_color[i] : d.app_ink[i], v);
        return;
    }
    if (seq(k, "id")) scopy(d.id, v, sizeof(d.id));
    else if (seq(k, "name")) scopy(d.name, v, sizeof(d.name));
    else if (seq(k, "line")) scopy(d.line, v, sizeof(d.line));
    else if (seq(k, "order")) d.order = num(v, 0, 999, 100);
    else if (seq(k, "default")) d.default_dark = seq(v, "dark");
    else if (seq(k, "font.ui")) scopy(d.font_ui, v, 16);
    else if (seq(k, "font.display")) scopy(d.font_display, v, 16);
    else if (seq(k, "font.mono")) scopy(d.font_mono, v, 16);
    else if (seq(k, "font.weight")) d.display_weight = num(v, 100, 900, 700);
    else if (seq(k, "font.upper")) d.title_upper = num(v, 0, 1, 0) != 0;
    else if (seq(k, "title.size")) d.title_px = num(v, 10, 22, 14);
    else if (seq(k, "title.ticks")) d.title_ticks = num(v, 0, 1, 0) != 0;
    else if (seq(k, "ctl.close")) color(d.ctl_fill[0], v);
    else if (seq(k, "ctl.min")) color(d.ctl_fill[1], v);
    else if (seq(k, "ctl.max")) color(d.ctl_fill[2], v);
    else if (seq(k, "bar.fill")) color(d.bar_fill, v);
    else if (seq(k, "bar.ink")) color(d.bar_ink, v);
    else if (seq(k, "bar.ws")) color(d.ws_on, v);
    else if (seq(k, "bar.stripe")) d.bar_stripe = num(v, 0, 1, 0) != 0;
    else if (seq(k, "bar.ring")) d.ws_ring = num(v, 0, 1, 0) != 0;
    else if (seq(k, "dock.station")) d.station_ring = num(v, 0, 1, 0) != 0;
    else if (seq(k, "font.tracking")) d.tracking_milli = num(v, -100, 100, 0);
    else if (seq(k, "radius.win")) d.r_win = num(v, 0, 32, 12);
    else if (seq(k, "radius.ctl")) d.r_ctl = num(v, 0, 32, 8);
    else if (seq(k, "radius.pop")) d.r_pop = num(v, 0, 40, 16);
    else if (seq(k, "radius.tile")) d.r_tile = num(v, 0, 48, 12);
    else if (seq(k, "title")) d.title = (Title)pick(v, "left|center|tab|rail", 0);
    else if (seq(k, "controls")) d.controls = (Controls)pick(v, "right|left", 0);
    else if (seq(k, "glyphs")) d.glyphs = (Glyphs)pick(v, "line|dots|squares|words", 0);
    else if (seq(k, "title.height")) d.title_h = num(v, 28, 64, 40);
    else if (seq(k, "focus")) d.focus = (Focus)pick(v, "seam|underline|fill|frame|dot|line", 0);
    else if (seq(k, "bar")) d.bar = (Bar)pick(v, "strip|islands|words|bottom|none", 0);
    else if (seq(k, "bar.height")) d.bar_h = num(v, 24, 56, 30);
    else if (seq(k, "dock")) d.dock = (Dock)pick(v, "pill|shelf|rail|bare|tray", 0);
    else if (seq(k, "dock.edge")) d.dock_edge = (Edge)pick(v, "bottom|left|right", 0);
    else if (seq(k, "dock.size")) d.dock_size = num(v, 28, 72, 48);
    else if (seq(k, "dock.width")) d.dock_width = num(v, 0, 140, 0);
    else if (seq(k, "dock.magnify")) d.dock_magnify = num(v, 0, 1, 0) != 0;
    else if (seq(k, "icons")) d.icons = (Icons)pick(v, "gradient|flat|line|stamp|block", 0);
    else if (seq(k, "depth")) d.depth = (Depth)pick(v, "soft|hard|hairline|wide|outline", 0);
    else if (seq(k, "frost")) d.frost = num(v, 0, 100, 0);
    else if (seq(k, "cc")) d.center = (Center)pick(v, "tiles|rows|dials", 0);
    else if (seq(k, "toast")) d.toast = (Toast)pick(v, "top-right|bottom-right|top-center", 0);
    else if (seq(k, "launcher")) d.launcher = (Launcher)pick(v, "bar|sheet|side", 0);
    else if (seq(k, "lock")) d.lock = (Lock)pick(v, "center|corner|split", 0);
    else if (seq(k, "motion.snap")) spring(d.snap, v);
    else if (seq(k, "motion.menu")) spring(d.menu, v);
    else if (seq(k, "motion.pop")) spring(d.pop, v);
    else if (seq(k, "motion.glide")) spring(d.glide, v);
    else if (seq(k, "motion.drift")) spring(d.drift, v);
    else if (seq(k, "motion.fade")) spring(d.fade, v);
    else if (seq(k, "motion.open")) d.open = (Open)pick(v, "dock|rise|stamp|fade", 0);
    else if (seq(k, "motion.stagger")) d.stagger_ms = num(v, 0, 200, 18);
    else if (seq(k, "switch")) d.sw = (Switch)pick(v, "wipe|bloom|blinds|cut", 1);
    else if (seq(k, "switch.ms")) d.sw_ms = num(v, 0, 1500, 420);
}

// one file's text into the table. a repeated id replaces the earlier one.
void parse(const char* s, int len) {
    static Def d;
    defaults(d);
    char line[256];
    int n = 0;
    for (int i = 0; i <= len; i++) {
        char c = i < len ? s[i] : '\n';
        if (c != '\n') { if (c != '\r' && n < 255) line[n++] = c; continue; }
        line[n] = 0;
        n = 0;
        if (line[0] == '#' || !line[0]) continue;
        char* eq = line;
        while (*eq && *eq != '=') eq++;
        if (!*eq) continue;
        *eq = 0;
        set_key(d, line, eq + 1);
    }
    if (!d.id[0] || seq(d.id, "kurono")) return;
    if (!d.name[0]) scopy(d.name, d.id, sizeof(d.name));
    int at = -1;
    for (int i = 0; i < g_count; i++) if (seq(g_themes[i].id, d.id)) at = i;
    if (at < 0) { if (g_count >= MAX_THEMES) return; at = g_count++; }
    g_themes[at] = d;
}

void load_dir() {
    KVFS::Mkdirs("/system/themes");
    for (const auto& b : g_builtin) {
        char path[64] = "/system/themes/";
        int p = 15;
        for (const char* s = b.id; *s && p < 56; s++) path[p++] = *s;
        for (const char* s = ".theme"; *s; s++) path[p++] = *s;
        path[p] = 0;
        int n = 0;
        while (b.text[n]) n++;
        KVFS::WriteFileStatic(path, b.text, (uint32_t)n);
        parse(b.text, n);
    }
    // other people's themes: data only, everything clamped above
    int count = 0;
    KVFSEntry* e = KVFS::ListCopy("/system/themes", &count);
    static char buf[4096];
    for (int i = 0; e && i < count; i++) {
        int nl = 0;
        while (e[i].name[nl]) nl++;
        if (nl < 7 || !seq(e[i].name + nl - 6, ".theme")) continue;
        bool built = false;
        for (const auto& b : g_builtin) {
            int bl = 0;
            while (b.id[bl] && b.id[bl] == e[i].name[bl]) bl++;
            if (!b.id[bl] && bl == nl - 6) built = true;
        }
        if (built) continue;
        char path[128] = "/system/themes/";
        int p = 15;
        for (int k = 0; k < nl && p < 126; k++) path[p++] = e[i].name[k];
        path[p] = 0;
        int got = KVFS::ReadFile(path, buf, sizeof(buf));
        if (got > 0) parse(buf, got);
    }
    if (e) KernelHeap::Free(e);
    // by order
    for (int i = 1; i < g_count; i++) {
        static Def t;
        t = g_themes[i];
        int j = i - 1;
        while (j >= 0 && g_themes[j].order > t.order) { g_themes[j + 1] = g_themes[j]; j--; }
        g_themes[j + 1] = t;
    }
}

int want_theme() {
    if (seq(UIConfig::Str("ui.style", "modern"), "classic")) return -1;
    const char* id = UIConfig::Str("ui.theme", "kurono");
    for (int i = 0; i < g_count; i++) if (seq(g_themes[i].id, id)) return i;
    return -1;
}

bool want_dark() {
    const char* ap = UIConfig::Str("ui.appearance", "dark");
    if (ap[0] == 'a') {                       // auto: light from 7 to 19
        int h = TimeManager::NowLocalDateTime().h;
        return h < 7 || h >= 19;
    }
    return !(ap[0] == 'l' || ap[0] == 'L');
}

}  // namespace

void Init() {
    g_count = 0;
    load_dir();
    g_inited = true;
    g_cur = -1;
    g_dark = true;
    g_booting = true;      // the shell is not up yet: it reads the theme as it inits
    Reload();
    g_booting = false;
}

// the accent picked in settings, 0 = the theme's own
static uint32_t want_accent() {
    if (!UIConfig::Int("theme.accent_custom", 0)) return 0;
    return UIConfig::Color("theme.accent", 0xFF0A84FF) | 0xFF000000u;
}
static Colors g_cols;
static uint32_t g_accent = 0;

bool Next(const char*& id, bool& dark) {
    const int t = g_inited ? want_theme() : -1;
    if (t < 0) return false;
    id = g_themes[t].id;
    dark = want_dark();
    return true;
}

bool Pending() {
    if (!g_inited) return false;
    uint32_t now = Timer::GetRealMs();
    uint32_t ver = UIConfig::Version();
    if (!g_pending && ver == g_seen_ver && now - g_seen_ms < 2000u) return false;
    g_seen_ver = ver;
    g_seen_ms = now;
    int t = want_theme();
    if (t >= 0 && want_accent() != g_accent) return g_pending = true;
    // light/dark only matters while a theme is on: kurono reads ui.appearance itself
    g_pending = t != g_cur || (t >= 0 && want_dark() != g_dark);
    return g_pending;
}

void Reload() {
    if (!g_inited) return;
    int t = want_theme();
    bool dk = want_dark();
    g_pending = false;
    const uint32_t acc = t >= 0 ? want_accent() : 0;
    if (t == g_cur && dk == g_dark && acc == g_accent) return;
    g_accent = acc;
    bool was = g_cur >= 0;
    g_cur = t;
    g_dark = dk;
    g_gen++;
    if (t >= 0) {
        g_cols = g_themes[t].modes[dk ? 1 : 0];
        if (acc) g_cols.accent = g_cols.focus = acc;
        if (!g_cols.termBg) g_cols.termBg = g_cols.win;
        if (!g_cols.termText) g_cols.termText = g_cols.text;
        if (!g_cols.termHi) g_cols.termHi = g_cols.accent;
    }
    SerialLogger::Log("[theme] ");
    SerialLogger::Log(t >= 0 ? g_themes[t].id : "kurono");
    SerialLogger::Log(dk ? " dark\r\n" : " light\r\n");
    if (!g_booting && (was || t >= 0)) NotifyShell();
}

bool Active() { return g_cur >= 0; }
const Def& Cur() { return g_themes[g_cur >= 0 ? g_cur : 0]; }
const Colors& C() { return g_cur >= 0 ? g_cols : Cur().modes[g_dark ? 1 : 0]; }
bool Dark() { return g_cur >= 0 ? g_dark : want_dark(); }
uint32_t Generation() { return g_gen; }
int Count() { return g_count; }
const Def* At(int i) { return (i >= 0 && i < g_count) ? &g_themes[i] : nullptr; }
const Def* Find(const char* id) {
    for (int i = 0; i < g_count; i++) if (seq(g_themes[i].id, id)) return &g_themes[i];
    return nullptr;
}

bool Set(const char* id, int click_x, int click_y) {
    if (!id || (!seq(id, "kurono") && !Find(id))) return false;
    SetSwitchOrigin(click_x, click_y);
    const Def* d = Find(id);
    // a theme is first shown in the mode it was drawn for
    if (d && !seq(UIConfig::Str("ui.appearance", "dark"), "auto"))
        UIConfig::Set("ui.appearance", d->default_dark ? "dark" : "light", true);
    UIConfig::Set("ui.theme", id, true);
    Graphics::MarkUIDirty();
    return true;
}

Box BarBox(int w, int h) {
    if (!Active()) return {0, 0, w, 0};
    const Def& d = Cur();
    if (d.bar == Bar::None) return {0, 0, 0, 0};
    if (d.bar == Bar::Bottom) return {0, h - d.bar_h, w, d.bar_h};
    return {0, 0, w, d.bar_h};
}

// the strip the dock occupies along its edge, between the bar and the far side
static int dock_thick(const Def& d) {
    if (d.dock_width > 0) return d.dock_width;
    switch (d.dock) {
        case Dock::Pill:  return d.dock_size + 18 + 8;    // padding + float gap
        case Dock::Shelf: return d.dock_size + 16;
        case Dock::Rail:  return d.dock_size + 24;
        case Dock::Bare:  return d.dock_size + 20;
        case Dock::Tray:  return d.dock_size + 18;
    }
    return d.dock_size + 24;
}

Box DockBox(int w, int h) {
    if (!Active()) return {0, h, w, 0};
    const Def& d = Cur();
    int th = dock_thick(d);
    int top = d.bar != Bar::Bottom && d.bar != Bar::None ? d.bar_h : 0;
    int bot = d.bar == Bar::Bottom ? d.bar_h : 0;
    if (d.dock_edge == Edge::Left)  return {0, top, th, h - top - bot};
    if (d.dock_edge == Edge::Right) return {w - th, top, th, h - top - bot};
    return {0, h - bot - th, w, th};
}

Insets ShellInsets() {
    Insets in = {0, 0, 0, 0};
    if (!Active()) return in;
    const Def& d = Cur();
    if (d.bar == Bar::Bottom) in.b += d.bar_h;
    else if (d.bar != Bar::None) in.t += d.bar_h;
    int th = dock_thick(d);
    if (d.dock_edge == Edge::Left) in.l += th;
    else if (d.dock_edge == Edge::Right) in.r += th;
    else in.b += th;
    return in;
}

Box WorkArea(int w, int h) {
    Insets in = ShellInsets();
    return {in.l, in.t, w - in.l - in.r, h - in.t - in.b};
}

Insets Frame() {
    if (!Active()) return {0, 36, 0, 0};
    const Def& d = Cur();
    if (d.title == Title::Rail) return {d.title_h, 0, 0, 0};
    return {0, d.title_h, 0, 0};
}

}

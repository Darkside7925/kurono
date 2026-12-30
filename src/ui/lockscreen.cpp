// the lock screen, sign-in and four-step account wizard. the lock shows a clock over
// slowly drifting smoke, sign-in shows the avatar, password pill and warnings, and a
// correct password raises the desktop from the smoke. all motion is spring-based.

#include "../proc/kernel_processes.h"
#include "../hotswap/hotswap.h"
#include "../system/kswap.h"
#include "kcast.h"   // locking ends every shared stream
#include "lockscreen.h"
#include "theme_shell.h"
#include "live_wallpaper.h"   // pause while locked
#include "lock_fx.h"
#include "boot_anim.h"
#include "wm_motion.h"
#include "font.h"
#include "../drivers/outputs.h"   // lock ui sits on the primary output
#include "../fs/datafs.h"          // sync the data volume before a firmware restart or power-off.
#include "../drivers/graphics.h"
#include "../drivers/rtc.h"
#include "../drivers/timer.h"
#include "../drivers/keyboard.h"
#include "../drivers/mouse.h"
#include "../drivers/serial.h"
#include "../kernel/time.h"
#include "../kernel/pmm.h"
#include "../hal/hal.h"
#include "../system/user_mgmt.h"
#include "../system/input_manager.h"
#include "../system/power.h"
#include "../system/bootcfg.h"
#include "../system/power_saver.h"
#include "../system/screen_power.h"
#include "../system/ui_config.h"
#include "../proc/scheduler.h"
#include "../drivers/usb.h"
#include "blit_simd.h"
#include "frame_pacer.h"
#include "../fs/kvfs.h"
#include "avatar_art.h"   // built-in user pictures, shared with Settings and the setup

using LockFX::F_BLACK;
using LockFX::F_BOLD;
using LockFX::F_SEMI;
using LockFX::F_MEDIUM;
using WMMotion::Spring1;

LockScreen::State LockScreen::current_state = LockScreen::IDLE;

// frame + layout
static int   g_w = 0, g_h = 0;          // the primary output (layout)
static int   g_sw = 0, g_sh = 0;        // the whole screen (background)
static float K = 1.0f;                  // layout scale: 1 at 1080 lines
static LockFX::Config g_cfg;
static bool  g_anim = true;
static float g_speed = 1.0f;
static bool  g_test = false;            // PaintForTest: no hover, no clock reads
static bool  g_running = true;
static bool  g_up = false;

static inline float S(float v) { return v * K; }
static inline float PT(float pt) { return pt * 1.333f * K; }   // config font sizes are points

// springs
static Spring1 s_lock;      // 1 = the clock layer is up
static Spring1 s_login;     // 1 = the sign-in is up
static Spring1 s_blur;      // 1 = the soft lock background
static Spring1 s_exit;      // 0 -> 1 on a good password
static Spring1 s_user;      // the active account, as a float (carousel)
static Spring1 s_wiz;       // the wizard step slide, +-1 -> 0
static Spring1 s_wiz_in;    // the wizard panel
static Spring1 s_popup;     // the power menu
static Spring1 s_hover_btn, s_hover_pw, s_hover_sess, s_caps;

static void spring_set(Spring1& s, float v) { WMMotion::SpringSet(s, v); }
static void spring_go(Spring1& s, float target, float resp, float damp, float dt) {
    s.t = target;
    if (!g_anim) { s.x = target; s.v = 0.0f; return; }
    WMMotion::SpringStep(s, resp / g_speed, damp, dt);
    if (WMMotion::SpringRest(s, 0.0015f)) { s.x = s.t; s.v = 0.0f; }
}
static bool spring_moving(const Spring1& s) { return s.x != s.t || s.v != 0.0f; }
static float clamp01(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }

// login state
static int   g_active_user_idx = 0;
static int   g_login_pw_len = 0;
static char  g_login_pw[64] = {0};
static char  g_login_user[32] = {0};
static int   g_shake_t = 0, g_shake_total = 0;   // ms
static int   g_err_t = 0;                         // ms the error line still shows
static const int ERR_MS = 3200;
static uint64_t g_last_input_ms = 0;
static int   g_blink_t = 0;
static bool  g_blink_on = true;
static int   g_verify_frames = 0;
static bool  g_popup_open = false;
static int   g_popup_hover = -1;
static uint64_t g_breathe0 = 0;

// per-dot pop animation timestamps (ms remaining; 0 = settled)
static int   g_login_dot_pop[64] = {0};
static int   g_reg_pw_dot_pop[64] = {0};
static int   g_reg_cf_dot_pop[64] = {0};
static int   g_reg_pin_dot_pop[16] = {0};
static const int DOT_POP_MS = 220;

// clock + date, refreshed a few times a second
static char  g_clock_str[16] = {0};
static char  g_ampm[4] = {0};
static char  g_date_str[64] = {0};
static uint64_t g_clock_read_ms = 0;

// avatars from the accounts' own pictures, decoded once per Show
struct AvatarImg { bool tried; uint32_t* px; int w, h; };
static AvatarImg g_avatar[UserManager::MAX_USERS];
static uint32_t* g_art[AvatarArt::COUNT];      // the built-in pictures, ART_N a side, painted when first shown
static const int ART_N = 160;

// registration state
struct RegState {
    char username[32];
    char display_name[48];
    char password[64];
    char confirm[64];
    char pin[16];
    int  avatar_id;
    uint32_t accent;
    int  timezone_idx;
    int  language_idx;
    bool auto_login;
    int  active_field;  // depends on step
    int  user_len;
    int  display_len;
    int  pw_len;
    int  cf_len;
    int  pin_len;
};
static RegState g_reg = {};
static bool g_show_password = false;

static const uint32_t ACCENTS[6] = {
    0xFF5C8AFF, 0xFFE74C3C, 0xFF1ABC9C, 0xFFF1C40F, 0xFF9B59B6, 0xFF2ECC71
};
static const char* TIMEZONES[6] = {
    "UTC", "America/Los_Angeles", "America/New_York", "Europe/London", "Asia/Tokyo", "Australia/Sydney"
};
static const char* LANGUAGES[5] = { "en_US", "en_GB", "ja_JP", "fr_FR", "de_DE" };
static const char* DOW[7] = { "Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday" };
static const char* MON[12] = { "January","February","March","April","May","June","July","August","September","October","November","December" };

// small string utils
static int slen(const char* s){ int n=0; while (s && s[n]) n++; return n; }
static void scpy(char* d, const char* s, int max){
    int i=0; if (!d||max<1) return;
    while (s && s[i] && i<max-1){ d[i]=s[i]; i++; }
    d[i]=0;
}
static void int2(int n, char* out){
    if (n < 0) n = 0;
    if (n > 99) n = 99;
    out[0]=(char)('0'+(n/10)%10); out[1]=(char)('0'+n%10); out[2]=0;
}
static void itoa_pos(int n, char* out){
    if (n<=0){ out[0]='0'; out[1]=0; return; }
    char tmp[12]; int i=0; while (n>0 && i<11){ tmp[i++]=(char)('0'+n%10); n/=10; }
    int o=0; while (i>0) out[o++]=tmp[--i]; out[o]=0;
}
static void sapp(char* d, int& p, int max, const char* s){ while (s && *s && p < max - 1) d[p++] = *s++; d[p] = 0; }

static bool point_in(int mx, int my, int x, int y, int w, int h){
    if (w <= 0 || h <= 0) return false;
    return mx>=x && mx<x+w && my>=y && my<y+h;
}

static void mouse_pos(int& mx, int& my){
    if (g_test) { mx = -10000; my = -10000; return; }
    Mouse::GetPosition(mx, my);
}

// clock
// the date line from the configured pattern: dddd ddd dd d MMMM MMM MM M yyyy yy.
static void format_date(const RTC::Date& dr, char* out, int max){
    const char* f = g_cfg.date_format;
    int p = 0; out[0] = 0;
    const char* dn = (dr.dow >= 1 && dr.dow <= 7) ? DOW[dr.dow-1] : "Day";
    const char* mn = (dr.mon >= 1 && dr.mon <= 12) ? MON[dr.mon-1] : "Month";
    char num[8];
    while (*f && p < max - 1){
        int run = 1; while (f[run] == f[0]) run++;
        if (f[0] == 'd'){
            if (run >= 4) sapp(out, p, max, dn);
            else if (run == 3){ char ab[4] = { dn[0], dn[1], dn[2], 0 }; sapp(out, p, max, ab); }
            else if (run == 2){ int2(dr.dom, num); sapp(out, p, max, num); }
            else { itoa_pos(dr.dom, num); sapp(out, p, max, num); }
            f += run > 4 ? 4 : run; continue;
        }
        if (f[0] == 'M'){
            if (run >= 4) sapp(out, p, max, mn);
            else if (run == 3){ char ab[4] = { mn[0], mn[1], mn[2], 0 }; sapp(out, p, max, ab); }
            else if (run == 2){ int2(dr.mon, num); sapp(out, p, max, num); }
            else { itoa_pos(dr.mon, num); sapp(out, p, max, num); }
            f += run > 4 ? 4 : run; continue;
        }
        if (f[0] == 'y' && run >= 2){
            if (run >= 4){ itoa_pos((int)dr.year, num); sapp(out, p, max, num); f += 4; }
            else { int2((int)(dr.year % 100), num); sapp(out, p, max, num); f += 2; }
            continue;
        }
        out[p++] = *f++; out[p] = 0;
    }
}

// returns true when the visible text changed.
static bool refresh_clock(uint64_t now){
    if (g_clock_read_ms && now - g_clock_read_ms < 200) return false;
    g_clock_read_ms = now;
    // local time (the zone and summer time from ui.conf), not the raw cmos clock:
    // the rtc holds utc, so the lock screen showed utc after the setup picked a
    // zone. TimeManager's dow is 1 = monday .. 7 = sunday, DOW[] here starts at
    // sunday like the rtc's register
    RTC::Date dr; RTC::Time tr;
    {
        DateTime lt = TimeManager::NowLocalDateTime();
        dr.year = lt.year; dr.mon = lt.mon; dr.dom = lt.dom; dr.dow = (uint8_t)(lt.dow % 7 + 1);
        tr.h = lt.h; tr.m = lt.m; tr.s = lt.s;
    }
    char c[16]; int p = 0; char t[4];
    int hh = tr.h;
    g_ampm[0] = 0;
    if (!g_cfg.clock_24h){
        scpy(g_ampm, hh >= 12 ? "PM" : "AM", 4);
        hh %= 12; if (hh == 0) hh = 12;
        itoa_pos(hh, t);
    } else int2(hh, t);
    sapp(c, p, 16, t); sapp(c, p, 16, ":");
    int2(tr.m, t); sapp(c, p, 16, t);
    if (g_cfg.clock_seconds){ sapp(c, p, 16, ":"); int2(tr.s, t); sapp(c, p, 16, t); }
    char d[64];
    format_date(dr, d, 64);
    bool changed = false;
    for (int i = 0; i < 16; i++){ if (c[i] != g_clock_str[i]) { changed = true; break; } if (!c[i]) break; }
    for (int i = 0; i < 64; i++){ if (d[i] != g_date_str[i]) { changed = true; break; } if (!d[i]) break; }
    scpy(g_clock_str, c, 16);
    scpy(g_date_str, d, 64);
    return changed;
}

// icons (stroked)
static bool themed_lock;
static float smaller(float a, float b) { return a < b ? a : b; }
static uint32_t g_icon = 0xFFFFFF;   // glyph ink, a theme changes it
static void icon_arrow(float cx, float cy, float s, int a){
    float t = s * 0.14f;
    LockFX::Line(cx - s * 0.42f, cy, cx + s * 0.40f, cy, t, g_icon, a);
    LockFX::Line(cx + s * 0.40f, cy, cx + s * 0.05f, cy - s * 0.34f, t, g_icon, a);
    LockFX::Line(cx + s * 0.40f, cy, cx + s * 0.05f, cy + s * 0.34f, t, g_icon, a);
}
static void icon_key(float cx, float cy, float s, int a){
    float t = s * 0.12f;
    LockFX::Ring(cx - s * 0.26f, cy, s * 0.24f, t, g_icon, a);
    LockFX::Line(cx - s * 0.03f, cy, cx + s * 0.46f, cy, t, g_icon, a);
    LockFX::Line(cx + s * 0.30f, cy, cx + s * 0.30f, cy + s * 0.20f, t, g_icon, a);
    LockFX::Line(cx + s * 0.44f, cy, cx + s * 0.44f, cy + s * 0.16f, t, g_icon, a);
}
static void icon_power(float cx, float cy, float s, int a){
    const float D = 0.0174533f;
    float t = s * 0.12f;
    LockFX::Arc(cx, cy + s * 0.04f, s * 0.42f, t, -55.0f * D, 235.0f * D, g_icon, a);
    LockFX::Line(cx, cy - s * 0.46f, cx, cy - s * 0.02f, t, g_icon, a);
}
static void icon_restart(float cx, float cy, float s, int a){
    const float D = 0.0174533f;
    float t = s * 0.12f, r = s * 0.40f;
    LockFX::Arc(cx, cy, r, t, -40.0f * D, 260.0f * D, g_icon, a);
    float hx = cx + r * WMMotion::Cos(-40.0f * D) - t * 0.3f, hy = cy + r * WMMotion::Sin(-40.0f * D);
    LockFX::Line(hx, hy, hx - s * 0.26f, hy + s * 0.02f, t, g_icon, a);
    LockFX::Line(hx, hy, hx + s * 0.04f, hy + s * 0.26f, t, g_icon, a);
}
static void icon_moon(float cx, float cy, float s, int a){
    const float D = 0.0174533f;
    LockFX::Arc(cx, cy, s * 0.40f, s * 0.12f, 60.0f * D, 330.0f * D, g_icon, a);
    LockFX::Arc(cx + s * 0.18f, cy - s * 0.10f, s * 0.30f, s * 0.10f, 70.0f * D, 220.0f * D, g_icon, a);
}
static void icon_enter(float cx, float cy, float s, int a){
    float t = s * 0.11f;
    LockFX::Line(cx + s * 0.40f, cy - s * 0.38f, cx + s * 0.40f, cy + s * 0.12f, t, g_icon, a);
    LockFX::Line(cx + s * 0.40f, cy + s * 0.12f, cx - s * 0.38f, cy + s * 0.12f, t, g_icon, a);
    LockFX::Line(cx - s * 0.38f, cy + s * 0.12f, cx - s * 0.12f, cy - s * 0.14f, t, g_icon, a);
    LockFX::Line(cx - s * 0.38f, cy + s * 0.12f, cx - s * 0.12f, cy + s * 0.38f, t, g_icon, a);
}
// the session mark: a little window.
static void icon_session(float cx, float cy, float s, int a){
    float t = s * 0.10f;
    LockFX::RoundOutline(cx - s * 0.46f, cy - s * 0.38f, s * 0.92f, s * 0.76f, s * 0.14f, t, g_icon, a);
    LockFX::Line(cx - s * 0.40f, cy - s * 0.14f, cx + s * 0.40f, cy - s * 0.14f, t, g_icon, a);
}

// avatars
// the same eight colours as in Settings: what was picked there is what stands here
static uint32_t avatar_bg(int avatar_id){ return AvatarArt::Colour(avatar_id) & 0xFFFFFF; }
static const uint32_t* art_of(int id){
    if (!AvatarArt::Is(id)) return nullptr;
    uint32_t*& p = g_art[id - AvatarArt::FIRST];
    if (!p) { p = (uint32_t*)PMM::AllocBytes((size_t)ART_N * ART_N * 4u); if (p) AvatarArt::Paint(p, ART_N, id); }
    return p;
}

static void load_avatar(int i){
    if (i < 0 || i >= UserManager::MAX_USERS || g_avatar[i].tried) return;
    g_avatar[i].tried = true;
    User& u = UserManager::users[i];
    if (u.avatar_id != -1 || !u.avatar_path[0]) return;
    // a picture chosen in Settings: one fixed size, nothing to decode
    {
        const int n = AvatarArt::KAV_SIDE;
        uint8_t* b = (uint8_t*)PMM::AllocBytes((size_t)AvatarArt::KAV_BYTES + 4u);
        if (b) {
            int got = KVFS::ReadFile(u.avatar_path, b, AvatarArt::KAV_BYTES + 1);
            const bool ok = AvatarArt::KavOk(b, got);
            uint32_t* sm = ok ? (uint32_t*)PMM::AllocBytes((size_t)n * n * 4u) : nullptr;
            if (sm) {
                const uint32_t* s2 = (const uint32_t*)(b + AvatarArt::KAV_HEAD);
                for (int k = 0; k < n * n; k++) sm[k] = s2[k];
                g_avatar[i].px = sm; g_avatar[i].w = g_avatar[i].h = n;
            }
            PMM::FreeBytes(b, (size_t)AvatarArt::KAV_BYTES + 4u);
            if (ok) return;
        }
    }
    int w = 0, h = 0;
    uint32_t* px = LockFX::LoadImage(u.avatar_path, &w, &h);
    if (!px) return;
    // keep at most 256 px a side
    int side = w < h ? w : h;
    int n = side > 256 ? 256 : side;
    uint32_t* sm = (uint32_t*)PMM::AllocBytes((size_t)n * n * 4u);
    if (sm){
        int x0 = (w - side) / 2, y0 = (h - side) / 2;
        for (int y = 0; y < n; y++)
            for (int x = 0; x < n; x++)
                sm[y * n + x] = px[(size_t)(y0 + y * side / n) * w + (x0 + x * side / n)];
        g_avatar[i].px = sm; g_avatar[i].w = n; g_avatar[i].h = n;
    }
    LockFX::FreeImage(px, w, h);
}

static void free_avatars(){
    for (int i = 0; i < UserManager::MAX_USERS; i++){
        if (g_avatar[i].px) PMM::FreeBytes(g_avatar[i].px, (size_t)g_avatar[i].w * g_avatar[i].h * 4u);
        g_avatar[i].px = nullptr; g_avatar[i].tried = false; g_avatar[i].w = g_avatar[i].h = 0;
    }
    for (uint32_t*& p : g_art) { if (p) PMM::FreeBytes(p, (size_t)ART_N * ART_N * 4u); p = nullptr; }
}

static void draw_avatar_at(float cx, float cy, float r, int user_idx, int avatar_id, const char* name, int alpha){
    if (alpha <= 0 || r < 2.0f) return;
    if (user_idx >= 0 && user_idx < UserManager::MAX_USERS && !g_test) load_avatar(user_idx);
    if (user_idx >= 0 && user_idx < UserManager::MAX_USERS && g_avatar[user_idx].px){
        LockFX::ImageCircle(g_avatar[user_idx].px, g_avatar[user_idx].w, g_avatar[user_idx].h, cx, cy, r, alpha);
        return;
    }
    if (const uint32_t* art = art_of(avatar_id)) { LockFX::ImageCircle(art, ART_N, ART_N, cx, cy, r, alpha); return; }
    uint32_t ink = 0xFFFFFF;
    LockFX::Circle(cx, cy, r, avatar_bg(avatar_id), alpha);
    // a soft top light so the disc reads as a sphere, not a sticker
    char ini[3] = { 0, 0, 0 };
    if (name && name[0]){
        ini[0] = name[0];
        for (int i = 1; name[i]; i++) if (name[i - 1] == ' ' && name[i] != ' ') { ini[1] = name[i]; break; }
    }
    for (int i = 0; i < 2; i++) if (ini[i] >= 'a' && ini[i] <= 'z') ini[i] = (char)(ini[i] - 32);
    if (!ini[0]) ini[0] = '?';
    float fs = r * (ini[1] ? 0.78f : 0.92f);
    int tw = LockFX::Measure(F_BOLD, fs, ini);
    LockFX::Text(F_BOLD, (int)(cx - tw * 0.5f), (int)(cy + fs * 0.36f), fs, ini, ink, alpha);
}

// the lock layer
static void anchor_xy(int anchor, float& x, int& align, float& y_top, float& y_mid, float& y_bot){
    int col = anchor % 3, row = anchor / 3;
    float mx = S(64.0f);
    if (col == 0){ x = mx; align = 0; } else if (col == 1){ x = g_w * 0.5f; align = 1; } else { x = g_w - mx; align = 2; }
    y_top = (row == 0) ? 1.0f : 0.0f; y_mid = (row == 1) ? 1.0f : 0.0f; y_bot = (row == 2) ? 1.0f : 0.0f;
}

static int text_aligned(int face, float x, int align, int y, float px, const char* s, uint32_t rgb, int a){
    int w = LockFX::Measure(face, px, s);
    int tx = align == 0 ? (int)x : (align == 1 ? (int)(x - w * 0.5f) : (int)(x - w));
    LockFX::Text(face, tx, y, px, s, rgb, a);
    return w;
}

static void draw_lock_layer(float vis){
    int a = (int)(vis * 255.0f);
    if (a <= 0) return;
    float lift = (1.0f - vis) * S(70.0f);
    if (g_cfg.clock_show || g_cfg.date_show){
        float fx; int align; float top, mid, bot;
        anchor_xy(g_cfg.clock_pos, fx, align, top, mid, bot);
        float cpx = PT((float)g_cfg.clock_size);
        float dpx = PT((float)g_cfg.date_size);
        float cap = cpx * 0.72f;                       // digit height
        float gap = dpx * 1.25f;
        float block = (g_cfg.clock_show ? cap : 0.0f) + (g_cfg.date_show ? gap + dpx * 0.72f : 0.0f);
        float y0;
        if (top > 0.5f) y0 = g_h * 0.085f;
        else if (mid > 0.5f) y0 = g_h * 0.5f - block * 0.5f;
        else y0 = g_h * 0.86f - block;
        y0 -= lift;
        float base = y0;
        if (g_cfg.clock_show){
            base = y0 + cap;
            int cw = text_aligned(F_BLACK, fx, align, (int)base, cpx, g_clock_str, 0xFFFFFF, a);
            if (g_ampm[0]){
                float apx = cpx * 0.28f;
                int cx0 = align == 0 ? (int)fx : (align == 1 ? (int)(fx - cw * 0.5f) : (int)(fx - cw));
                LockFX::Text(F_BOLD, cx0 + cw + (int)S(8.0f), (int)base, apx, g_ampm, 0xFFFFFF, a * 200 / 255);
            }
        }
        if (g_cfg.date_show){
            float db = g_cfg.clock_show ? base + gap + dpx * 0.60f : y0 + dpx * 0.72f;
            text_aligned(F_SEMI, fx, align, (int)db, dpx, g_date_str, 0xFFFFFF, a * 235 / 255);
        }
    }
    // the prompt: a slow breath so a still screen still feels alive
    if (g_cfg.hint[0]){
        float br = 1.0f;
        if (g_anim && !g_test){
            uint64_t t = Timer::GetRealMs64() - g_breathe0;
            br = 0.78f + 0.22f * (0.5f + 0.5f * WMMotion::Sin((float)(t % 4000) * (6.2831853f / 4000.0f)));
        }
        float px = PT(12.0f);
        int tw = LockFX::Measure(F_MEDIUM, px, g_cfg.hint);
        float isz = S(16.0f), gap = S(8.0f);
        float total = isz + gap + tw;
        float x0 = g_w * 0.5f - total * 0.5f;
        float by = g_h - S(78.0f) - lift * 0.4f;
        int ha = (int)(a * br * 0.92f);
        icon_enter(x0 + isz * 0.5f, by - px * 0.33f, isz, ha);
        LockFX::Text(F_MEDIUM, (int)(x0 + isz + gap), (int)by, px, g_cfg.hint, 0xFFFFFF, ha);
    }
}

// the sign-in
struct LoginHit {
    int pw_x, pw_y, pw_w, pw_h;
    int btn_x, btn_y, btn_w, btn_h;
    int user_x[UserManager::MAX_USERS], user_y[UserManager::MAX_USERS], user_r[UserManager::MAX_USERS];
    int power_x, power_y, power_s;
    int pop_x, pop_y, pop_w, pop_item_h, pop_n;
    int pop_action[3];
    int lay_x, lay_w;            // the keyboard chip, power_y/power_s tall
};
static LoginHit g_hit = {};
// the layout of the session while the chip has switched to english (us)
static char g_layout_was[8] = { 0 };

// click on the keyboard chip: english (us) and back, for a password that was
// set before the layout was changed.
static void toggle_layout(){
    const char* cur = UIConfig::Str("kbd.layout", "us");
    if (!(cur[0] == 'u' && cur[1] == 's' && !cur[2])){
        scpy(g_layout_was, cur, sizeof(g_layout_was));
        UIConfig::Set("kbd.layout", "us", false);
    } else if (g_layout_was[0]){
        UIConfig::Set("kbd.layout", g_layout_was, false);
        g_layout_was[0] = 0;
    }
    SerialLogger::Log("[lock] keyboard layout "); SerialLogger::Log(UIConfig::Str("kbd.layout", "us")); SerialLogger::Log("\r\n");
}

// a critical battery counts down here too: the panel on the desktop is out of
// sight behind the lock screen.
static void draw_battery_warning(){
    if (!PowerSaver::CriticalActive()) return;
    char msg[96];
    int n = 0;
    auto put = [&](const char* s){ while (*s && n < 95) msg[n++] = *s++; msg[n] = 0; };
    PowerSaver::CriticalAction act = PowerSaver::GetCriticalAction();
    put("Battery almost empty. ");
    put(act == PowerSaver::CRIT_SLEEP ? "Sleeping in " : "Shutting down in ");
    int s = PowerSaver::CriticalSeconds();
    char d[4] = { 0 };
    int k = 0;
    if (s >= 10) d[k++] = (char)('0' + s / 10);
    d[k++] = (char)('0' + s % 10);
    put(d); put(" s. Plug in the charger.");
    float px = PT(11.0f);
    float w = (float)LockFX::Measure(F_SEMI, px, msg) + S(36.0f), h = S(36.0f);
    float x = (g_w - w) * 0.5f, y = S(24.0f);
    LockFX::Round(x, y, w, h, h * 0.5f, 0xB3261E, 235);
    LockFX::Text(F_SEMI, (int)(x + S(18.0f)), (int)(y + h * 0.5f + px * 0.36f), px, msg, 0xFFFFFF, 255);
}

static uint32_t accent_rgb(const User* u){
    if (g_cfg.user_accent && u && u->accent_color) return u->accent_color & 0xFFFFFF;
    return g_cfg.accent & 0xFFFFFF;
}

static void draw_dots(float x, float cy, float maxw, int n, const int* pop, float dr, float adv, int a){
    // the newest dots stay visible when the run is longer than the pill
    int fit = (int)(maxw / adv);
    if (fit < 1) fit = 1;
    int first = n > fit ? n - fit : 0;
    for (int i = first; i < n; i++){
        float sc = 1.0f;
        if (pop && pop[i] > 0 && g_anim){
            float t = 1.0f - (float)pop[i] / (float)DOT_POP_MS;
            float u = t - 1.0f;
            sc = 1.0f + 2.70158f * u * u * u + 1.70158f * u * u;   // ease-out-back
            if (sc < 0.15f) sc = 0.15f;
        }
        LockFX::Circle(x + adv * (float)(i - first) + adv * 0.5f, cy, dr * sc, 0xFFFFFF, a);
    }
}

// the translucent pill. returns the x where text ends (for the caret).
static void draw_pill(float x, float y, float w, float h, float rad, const char* text, int len, bool focused,
                      bool is_password, const char* placeholder, const int* dot_pop, uint32_t tint, int a,
                      bool icon, float hover){
    int bga = (int)((0.15f + 0.05f * hover + (focused ? 0.03f : 0.0f)) * a);
    LockFX::Round(x, y, w, h, rad, tint, bga);
    float pad = h * 0.36f;
    float tx = x + pad;
    if (icon){
        icon_key(x + pad + h * 0.22f, y + h * 0.5f, h * 0.50f, a * 230 / 255);
        tx = x + pad + h * 0.62f;
    }
    float fs = h * 0.42f;
    int base = (int)(y + h * 0.5f + fs * 0.36f);
    float end_x = tx;
    float maxw = x + w - pad - tx;
    if (len > 0){
        if (is_password){
            float adv = h * 0.33f;
            draw_dots(tx, y + h * 0.5f, maxw, len, dot_pop, h * 0.12f, adv, a);
            int fit = (int)(maxw / adv); if (fit < 1) fit = 1;
            end_x = tx + adv * (float)(len < fit ? len : fit);
        } else {
            LockFX::SetClip((int)tx, (int)y, (int)(x + w - pad * 0.5f), (int)(y + h));
            end_x = tx + LockFX::Text(F_MEDIUM, (int)tx, base, fs, text, 0xFFFFFF, a);
            LockFX::ResetClip();
        }
    } else if (placeholder && !focused){
        LockFX::Text(F_MEDIUM, (int)tx, base, fs, placeholder, 0xFFFFFF, a * 150 / 255);
    } else if (placeholder){
        LockFX::Text(F_MEDIUM, (int)tx + (int)S(3.0f), base, fs, placeholder, 0xFFFFFF, a * 110 / 255);
    }
    if (focused && g_blink_on && end_x < x + w - pad * 0.5f){
        float cx = end_x + S(1.5f);
        LockFX::Round(cx, y + h * 0.26f, S(1.6f) < 1.2f ? 1.2f : S(1.6f), h * 0.48f, 1.0f, 0xFFFFFF, a * 210 / 255);
    }
}

static void draw_spinner(float cx, float cy, float r, int a){
    uint64_t t = g_test ? 0 : Timer::GetRealMs64();
    float ph = (float)(t % 900) * (6.2831853f / 900.0f);
    float len = 1.6f + 1.2f * (0.5f + 0.5f * WMMotion::Sin((float)(t % 1800) * (6.2831853f / 1800.0f)));
    LockFX::Ring(cx, cy, r, r * 0.20f, g_icon, a * 50 / 255);
    LockFX::Arc(cx, cy, r, r * 0.20f, ph, ph + len, g_icon, a);
}

static int shake_offset(){
    if (g_shake_total <= 0 || g_shake_t <= 0) return 0;
    // damped sine, ~3.5 swings, decaying with the square of the time left
    float remain = (float)g_shake_t / (float)g_shake_total;
    float el = (float)(g_shake_total - g_shake_t);
    float s = WMMotion::Sin(el * (6.2831853f / 110.0f));
    return (int)(s * S(13.0f) * remain * remain);
}

static void draw_login_layer(float vis, float exit_e){
    int user_count = UserManager::GetUserCount();
    if (user_count <= 0) return;
    if (g_active_user_idx < 0 || g_active_user_idx >= user_count) g_active_user_idx = 0;
    User* u = &UserManager::users[g_active_user_idx];
    float va = vis * (1.0f - exit_e);
    int a = (int)(va * 255.0f);
    if (a <= 0) return;
    // the sign-in rises a little as it arrives and zooms away on success
    float zoom = 1.0f + 0.08f * exit_e - 0.04f * (1.0f - vis);
    float rise = (1.0f - vis) * S(26.0f);
    float k0 = K; K = K * zoom;

    float ax, ay = g_h * 0.5f + rise;
    int pos = g_cfg.login_pos;
    if (pos == LockFX::LOGIN_LEFT) ax = S(50.0f) / zoom + S(60.0f);
    else if (pos == LockFX::LOGIN_RIGHT) ax = g_w - S(50.0f) / zoom - S(60.0f);
    else ax = g_w * 0.5f;

    float ar = S(60.0f);                     // active avatar radius
    float ir = S(40.0f);                     // inactive
    float acx, acy;
    if (pos == LockFX::LOGIN_CENTER){ acx = ax; acy = ay - S(37.0f); }
    else { acx = ax; acy = ay; }

    // the accounts: the active one big, the others small and faded beside it
    for (int i = 0; i < user_count && i < UserManager::MAX_USERS; i++){
        float d = (float)i - s_user.x;
        float ad = d < 0 ? -d : d;
        if (ad > 2.6f) { g_hit.user_r[i] = 0; continue; }
        float near = clamp01(1.0f - ad);
        float r = ir + (ar - ir) * near;
        float step = ar + ir + S(26.0f);
        float ux = acx, uy = acy;
        if (pos == LockFX::LOGIN_CENTER) ux = acx + d * step;
        else uy = acy + d * (ar + ir + S(18.0f));
        float op = 0.35f + 0.65f * near;
        if (ad > 1.6f) op *= clamp01(2.6f - ad);
        const User& uu = UserManager::users[i];
        const char* nm = uu.display_name[0] ? uu.display_name : uu.username;
        draw_avatar_at(ux, uy, r, i, uu.avatar_id, nm, (int)(a * op));
        g_hit.user_x[i] = (int)ux; g_hit.user_y[i] = (int)uy; g_hit.user_r[i] = (int)r;
    }

    const char* dispn = u->display_name[0] ? u->display_name : u->username;
    float npx = PT(16.0f);
    float pill_w = S(200.0f), pill_h = S(30.0f), btn = S(30.0f), gap = S(5.0f), prad = S(10.0f);
    float group_w = pill_w + gap + btn;
    int shake = shake_offset();
    float name_base, gx, gy, wy;
    int name_align;
    float wx;
    if (pos == LockFX::LOGIN_CENTER){
        name_base = acy + ar + S(10.0f) + npx * 0.78f;
        gx = ax - group_w * 0.5f; gy = name_base + S(17.0f);
        name_align = 1; wx = ax;
        wy = gy + pill_h + S(10.0f) + PT(11.0f) * 0.78f;
    } else if (pos == LockFX::LOGIN_LEFT){
        float lx = acx + ar + S(10.0f);
        name_base = acy - S(13.0f);
        gx = lx; gy = acy + S(3.0f);
        name_align = 0; wx = lx;
        wy = gy + pill_h + S(10.0f) + PT(11.0f) * 0.78f;
    } else {
        float rx = acx - ar - S(10.0f);
        name_base = acy - S(13.0f);
        gx = rx - group_w; gy = acy + S(3.0f);
        name_align = 2; wx = rx;
        wy = gy + pill_h + S(10.0f) + PT(11.0f) * 0.78f;
    }
    float nx = (name_align == 1) ? ax : wx;
    text_aligned(F_BOLD, nx, name_align, (int)name_base, npx, dispn, 0xFFFFFF, a);

    // the password pill and the arrow
    gx += (float)shake;
    uint32_t tint = accent_rgb(u);
    bool verifying = (LockScreen::current_state == LockScreen::VERIFY);
    draw_pill(gx, gy, pill_w, pill_h, prad, g_login_pw, g_login_pw_len, !verifying && exit_e <= 0.0f,
              true, "Password", g_login_dot_pop, tint, a, true, s_hover_pw.x);
    g_hit.pw_x = (int)gx; g_hit.pw_y = (int)gy; g_hit.pw_w = (int)pill_w; g_hit.pw_h = (int)pill_h;
    float bx = gx + pill_w + gap;
    LockFX::Round(bx, gy, btn, btn, prad, tint, (int)((0.15f + 0.15f * s_hover_btn.x) * a));
    if (verifying) draw_spinner(bx + btn * 0.5f, gy + btn * 0.5f, btn * 0.28f, a);
    else icon_arrow(bx + btn * 0.5f, gy + btn * 0.5f, btn * 0.52f, a);
    g_hit.btn_x = (int)bx; g_hit.btn_y = (int)gy; g_hit.btn_w = (int)btn; g_hit.btn_h = (int)btn;

    // the warning line: a wrong password, logging in, caps lock
    const char* warn = nullptr;
    int wa = 0;
    if (verifying){ warn = "Logging in"; wa = a; }
    else if (g_err_t > 0){
        warn = "Incorrect password, try again";
        float f = g_err_t > 400 ? 1.0f : (float)g_err_t / 400.0f;
        wa = (int)(a * f);
    } else if (s_caps.x > 0.01f){ warn = "Caps Lock is on"; wa = (int)(a * s_caps.x); }
    if (warn && wa > 0){
        float wpx = PT(11.0f);
        float wxx = (pos == LockFX::LOGIN_CENTER) ? ax : wx;
        if (pos == LockFX::LOGIN_CENTER) wxx += (float)shake;
        text_aligned(F_MEDIUM, wxx, name_align, (int)wy, wpx, warn, 0xFFFFFF, wa * 235 / 255);
    }
    K = k0;
}

// bottom bar + power menu
static bool power_sleep_ok(){ return Scheduler::IsPreemptiveKernelSchedulerActive(); }

static void draw_menu_area(float vis){
    int a = (int)(vis * 255.0f);
    if (a <= 0) return;
    float m = S(50.0f), sz = S(30.0f);
    float by = g_h - m - sz;
    // session (bottom-left): the mark and "Kurono"
    float px = PT(10.0f);
    const char* sess = "Kurono";
    int tw = LockFX::Measure(F_MEDIUM, px, sess);
    float sw = sz + tw + S(12.0f);
    float chip = themed_lock ? smaller((float)Theme::Cur().r_ctl,sz/2) : 0;
    if (themed_lock) {
        g_icon = Theme::C().text & 0xFFFFFF;
        LockFX::Round(m-S(6),by,sw,sz,chip,Theme::C().panel,a);
    }
    LockFX::Round(m - S(6.0f), by, sw, sz, S(5.0f), g_icon, (int)(0.0f + 0.30f * s_hover_sess.x * a));
    icon_session(m + S(9.0f), by + sz * 0.5f, S(15.0f), a * 230 / 255);
    LockFX::Text(F_MEDIUM, (int)(m + S(24.0f)), (int)(by + sz * 0.5f + px * 0.36f), px, sess, g_icon, a * 230 / 255);

    // keyboard layout + power (bottom-right)
    float pxr = g_w - m - sz;
    g_hit.power_x = (int)pxr; g_hit.power_y = (int)by; g_hit.power_s = (int)sz;
    int mx, my; mouse_pos(mx, my);
    if (themed_lock) LockFX::Round(pxr-S(6),by,sz+S(6),sz,chip,Theme::C().panel,a);
    bool hov_pw = point_in(mx, my, g_hit.power_x, g_hit.power_y, g_hit.power_s, g_hit.power_s);
    LockFX::Round(pxr, by, sz, sz, S(5.0f), g_icon, (int)((hov_pw || g_popup_open ? 0.30f : 0.0f) * a));
    icon_power(pxr + sz * 0.5f, by + sz * 0.5f, S(16.0f), a);
    char lay[8] = { 0 };
    const char* kl = UIConfig::Str("kbd.layout", "us");
    int li = 0;
    for (; kl && kl[li] && li < 6 && kl[li] != '-' && kl[li] != '_'; li++)
        lay[li] = (kl[li] >= 'a' && kl[li] <= 'z') ? (char)(kl[li] - 32) : kl[li];
    lay[li] = 0;
    if (!lay[0]) scpy(lay, "US", 8);
    int lw = LockFX::Measure(F_SEMI, px, lay);
    float lx = pxr - S(10.0f) - (lw + S(20.0f));
    g_hit.lay_x = (int)lx; g_hit.lay_w = (int)(lw + S(20.0f));
    if (themed_lock) LockFX::Round(lx,by,lw+S(20),sz,chip,Theme::C().panel,a);
    else LockFX::Round(lx, by, lw + S(20.0f), sz, S(5.0f), g_icon, a * 38 / 255);
    LockFX::Text(F_SEMI, (int)(lx + S(10.0f)), (int)(by + sz * 0.5f + px * 0.36f), px, lay, g_icon, a * 230 / 255);

    // the power menu, opening upwards
    float pv = s_popup.x;
    if (pv > 0.01f){
        int pa = (int)(a * clamp01(pv));
        int n = 0;
        const char* names[3]; int acts[3];
        if (power_sleep_ok()){ names[n] = "Sleep"; acts[n++] = PowerManager::ACTION_SLEEP; }
        names[n] = "Restart"; acts[n++] = PowerManager::ACTION_RESTART;
        names[n] = "Shut down"; acts[n++] = PowerManager::ACTION_SHUTDOWN;
        float ih = S(30.0f), pad = S(5.0f), pw = S(140.0f);
        float ph = pad * 2 + ih * n + S(2.0f) * (n - 1);
        float pxp = pxr + sz - pw;
        float pyp = by - S(5.0f) - ph + (1.0f - pv) * S(12.0f);
        if (themed_lock) {
            LockFX::Round(pxp-1,pyp-1,pw+2,ph+2,S(8),Theme::C().edge,pa);
            LockFX::Round(pxp,pyp,pw,ph,S(8),Theme::C().panel,pa);
        } else LockFX::Round(pxp, pyp, pw, ph, S(8.0f), g_icon, pa * 38 / 255);
        g_hit.pop_x = (int)pxp; g_hit.pop_y = (int)(pyp + pad); g_hit.pop_w = (int)pw;
        g_hit.pop_item_h = (int)(ih + S(2.0f)); g_hit.pop_n = n;
        for (int i = 0; i < n; i++){
            float iy = pyp + pad + i * (ih + S(2.0f));
            g_hit.pop_action[i] = acts[i];
            if (g_popup_hover == i) LockFX::Round(pxp + pad, iy, pw - pad * 2, ih, S(5.0f), g_icon, pa * 60 / 255);
            float icx = pxp + pad + S(16.0f), icy = iy + ih * 0.5f;
            if (acts[i] == PowerManager::ACTION_SLEEP) icon_moon(icx, icy, S(15.0f), pa);
            else if (acts[i] == PowerManager::ACTION_RESTART) icon_restart(icx, icy, S(15.0f), pa);
            else icon_power(icx, icy, S(15.0f), pa);
            float ipx = PT(11.0f);
            LockFX::Text(F_MEDIUM, (int)(pxp + pad + S(32.0f)), (int)(icy + ipx * 0.36f), ipx, names[i], g_icon, pa);
        }
    } else g_hit.pop_n = 0;
    g_icon = 0xFFFFFF;
}

// the same voice as the boot film's signature: warm white #ECE6DB at 0.36,
// letters opened by 0.075 em; red hat display here, as the rest of the screen.
static int spaced_width(int face, float px, const char* s, float track){
    int w = 0;
    char one[2] = { 0, 0 };
    for (int i = 0; s[i]; i++){ one[0] = s[i]; w += LockFX::Measure(face, px, one) + (s[i + 1] ? (int)track : 0); }
    return w;
}
static int spaced_text(int face, int x, int y, float px, const char* s, float track, uint32_t rgb, int a){
    char one[2] = { 0, 0 };
    float pen = (float)x;
    for (int i = 0; s[i]; i++){
        one[0] = s[i];
        pen += (float)LockFX::Text(face, (int)pen, y, px, one, rgb, a) + track;
    }
    return (int)(pen - (float)x);
}

static void draw_signature(float vis){
    if (!g_cfg.signature) return;
    int a = (int)(vis * 92.0f);
    if (a <= 0) return;
    float px = PT(9.0f);
    float track = px * 0.075f;
    const char* s1 = "Kurono";
    const char* s2 = ", a product of Amanaric";
    int w1 = spaced_width(F_BOLD, px, s1, track) + (int)track, w2 = spaced_width(F_MEDIUM, px, s2, track);
    int x = g_w / 2 - (w1 + w2) / 2;
    int y = g_h - (int)S(22.0f);
    spaced_text(F_BOLD, x, y, px, s1, track, 0xECE6DB, a);
    spaced_text(F_MEDIUM, x + w1, y, px, s2, track, 0xECE6DB, a);
}

// WIZARD
static void wiz_reset(){
    for (int i=0;i<(int)sizeof(RegState);i++) ((char*)&g_reg)[i] = 0;
    g_reg.avatar_id = AvatarArt::FIRST;
    g_reg.accent = ACCENTS[0];
    g_reg.timezone_idx = 0;
    g_reg.language_idx = 0;
    g_reg.auto_login = false;
    g_reg.active_field = 0;
    for (int i=0;i<64;i++){ g_reg_pw_dot_pop[i] = 0; g_reg_cf_dot_pop[i] = 0; }
    for (int i=0;i<16;i++) g_reg_pin_dot_pop[i] = 0;
}

struct WizHit {
    int next_x, next_y, next_w, next_h;
    int back_x, back_y, back_w, back_h;
    int avatar_box_x[8], avatar_box_y[8];
    int avatar_box_size;
    int display_x, display_y, display_w, display_h;
    int user_x, user_y, user_w, user_h;
    int pw_x, pw_y, pw_w, pw_h;
    int cf_x, cf_y, cf_w, cf_h;
    int pin_x, pin_y, pin_w, pin_h;
    int eye_x, eye_y, eye_w, eye_h;
    int tz_x[6], tz_y[6], tz_w, tz_h;
    int lang_x[5], lang_y[5], lang_w, lang_h;
    int accent_x[6], accent_y[6], accent_size;
    int auto_x, auto_y, auto_w, auto_h;
    int edit_x[3], edit_y[3], edit_w, edit_h;
};
static WizHit g_wiz = {};

static bool hover_rect(int x, int y, int w, int h){
    int mx, my; mouse_pos(mx, my);
    return point_in(mx, my, x, y, w, h);
}

// primary = solid white with dark text, else translucent.
static void wiz_button(int x, int y, int w, int h, const char* label, bool primary, bool enabled, int a){
    bool hv = enabled && hover_rect(x, y, w, h);
    if (primary){
        int ba = enabled ? (hv ? 255 : 232) : 70;
        LockFX::Round((float)x, (float)y, (float)w, (float)h, h * 0.5f, 0xF4F1EE, ba * a / 255);
    } else {
        LockFX::Round((float)x, (float)y, (float)w, (float)h, h * 0.5f, 0xFFFFFF, (hv ? 76 : 38) * a / 255);
    }
    float fs = h * 0.40f;
    uint32_t tc = primary ? 0x1A1715 : 0xFFFFFF;
    int ta = primary ? a : a * 235 / 255;
    if (primary && !enabled) { tc = 0xFFFFFF; ta = a * 120 / 255; }
    LockFX::TextCenter(F_SEMI, x + w / 2, (int)(y + h * 0.5f + fs * 0.36f), fs, label, tc, ta);
}

static void wiz_label(float x, float y, const char* s, int a){
    LockFX::Text(F_SEMI, (int)x, (int)y, S(13.0f), s, 0xFFFFFF, a * 220 / 255);
}

static void wiz_frame(int step, float cx, float panel_y, float panel_w, float panel_h, const char* title,
                      const char* sub, int a){
    // the step dots (fixed, not sliding)
    int ia = (int)(s_wiz_in.x * 255.0f);
    float top = g_h * 0.5f - S(330.0f);
    if (top < S(28.0f)) top = S(28.0f);
    float gap = S(54.0f);
    float x0 = g_w * 0.5f - gap * 1.5f;
    float dr = S(5.0f);
    LockFX::Round(x0, top - S(1.0f), gap * 3, S(2.0f), S(1.0f), 0xFFFFFF, ia * 40 / 255);
    if (step > 0) LockFX::Round(x0, top - S(1.0f), gap * step, S(2.0f), S(1.0f), 0xFFFFFF, ia * 200 / 255);
    static const char* names[4] = { "Profile", "Security", "Preferences", "Summary" };
    for (int i = 0; i < 4; i++){
        float dx = x0 + gap * i;
        LockFX::Circle(dx, top, i == step ? dr * 1.5f : dr, 0xFFFFFF, i <= step ? ia : ia * 90 / 255);
        LockFX::TextCenter(F_MEDIUM, (int)dx, (int)(top + S(26.0f)), S(11.0f), names[i], 0xFFFFFF,
                           i == step ? ia * 235 / 255 : ia * 110 / 255);
    }
    // the panel: a pale veil over the smoke
    LockFX::Round(cx - panel_w * 0.5f, panel_y, panel_w, panel_h, S(22.0f), 0xFFFFFF, a * 24 / 255);
    LockFX::RoundOutline(cx - panel_w * 0.5f, panel_y, panel_w, panel_h, S(22.0f), S(1.0f), 0xFFFFFF, a * 30 / 255);
    LockFX::TextCenter(F_BOLD, (int)cx, (int)(panel_y + S(56.0f)), S(26.0f), title, 0xFFFFFF, a);
    if (sub) LockFX::TextCenter(F_MEDIUM, (int)cx, (int)(panel_y + S(82.0f)), S(13.0f), sub, 0xFFFFFF, a * 160 / 255);
    const char* hint = (step == 0 || step == 1)
        ? "Tab switches fields  \xE2\x80\xA2  Enter continues  \xE2\x80\xA2  Esc goes back"
        : "Enter continues  \xE2\x80\xA2  Esc goes back";
    LockFX::TextCenter(F_MEDIUM, g_w / 2, (int)(panel_y + panel_h + S(30.0f)), S(11.0f), hint, 0xFFFFFF, ia * 120 / 255);
}

static void wiz_pill(int x, int y, int w, int h, const char* text, int len, bool focused, bool pw,
                     const char* ph, const int* pops, int a){
    draw_pill((float)x, (float)y, (float)w, (float)h, h * 0.30f, text, len, focused, pw, ph, pops,
              0xFFFFFF, a, false, hover_rect(x, y, w, h) ? 1.0f : 0.0f);
}

static void draw_wizard_step1(float cx, int a){
    float pw = S(520.0f), ph = S(470.0f);
    float py = g_h * 0.5f - ph * 0.5f + S(24.0f);
    wiz_frame(0, cx, py, pw, ph, "Create your account", "Pick a picture and a name", a);
    float sz = S(56.0f), gap = S(16.0f);
    float row_w = 4 * sz + 3 * gap;
    float x0 = cx - row_w * 0.5f, ay = py + S(108.0f);
    g_wiz.avatar_box_size = (int)sz;
    for (int i = 0; i < 8; i++){
        int row = i / 4, col = i % 4;
        float axx = x0 + col * (sz + gap), ayy = ay + row * (sz + gap);
        g_wiz.avatar_box_x[i] = (int)axx; g_wiz.avatar_box_y[i] = (int)ayy;
        float ccx = axx + sz * 0.5f, ccy = ayy + sz * 0.5f;
        const int id = AvatarArt::FIRST + i;
        if (id == g_reg.avatar_id) LockFX::Ring(ccx, ccy, sz * 0.5f + S(5.0f), S(2.0f), 0xFFFFFF, a);
        draw_avatar_at(ccx, ccy, sz * 0.5f, -1, id, "", a);
    }
    int fw = (int)(pw - S(80.0f)), fh = (int)S(40.0f);
    int fx = (int)(cx - fw * 0.5f);
    int fy = (int)(ay + 2 * (sz + gap) + S(14.0f));
    g_wiz.display_x = fx; g_wiz.display_y = fy; g_wiz.display_w = fw; g_wiz.display_h = fh;
    wiz_pill(fx, fy, fw, fh, g_reg.display_name, g_reg.display_len, g_reg.active_field == 0, false, "Display name", nullptr, a);
    fy += fh + (int)S(12.0f);
    g_wiz.user_x = fx; g_wiz.user_y = fy; g_wiz.user_w = fw; g_wiz.user_h = fh;
    wiz_pill(fx, fy, fw, fh, g_reg.username, g_reg.user_len, g_reg.active_field == 1, false, "Username (lowercase, 3-31)", nullptr, a);
    if (g_reg.user_len > 0){
        const char* err = nullptr;
        if (!UserManager::IsUsernameValid(g_reg.username)) err = "Letters, digits, _ and - only";
        else if (UserManager::IsUsernameTaken(g_reg.username)) err = "That username is taken";
        if (err) LockFX::TextCenter(F_MEDIUM, (int)cx, fy + fh + (int)S(20.0f), S(12.0f), err, 0xFFB4A8, a);
    }
    int bh = (int)S(42.0f), bw = (int)S(140.0f);
    int by = (int)(py + ph - S(64.0f));
    g_wiz.next_x = (int)(cx + pw * 0.5f - S(40.0f)) - bw; g_wiz.next_y = by; g_wiz.next_w = bw; g_wiz.next_h = bh;
    g_wiz.back_w = 0;
    bool ok = UserManager::IsUsernameValid(g_reg.username) && !UserManager::IsUsernameTaken(g_reg.username) && g_reg.user_len > 0;
    wiz_button(g_wiz.next_x, by, bw, bh, "Next", true, ok, a);
}

static void draw_wizard_step2(float cx, int a){
    float pw = S(520.0f), ph = S(470.0f);
    float py = g_h * 0.5f - ph * 0.5f + S(24.0f);
    wiz_frame(1, cx, py, pw, ph, "Set a password", "At least 6 characters", a);
    int fw = (int)(pw - S(80.0f)), fh = (int)S(42.0f);
    int fx = (int)(cx - fw * 0.5f);
    int fy = (int)(py + S(110.0f));
    g_wiz.pw_x = fx; g_wiz.pw_y = fy; g_wiz.pw_w = fw; g_wiz.pw_h = fh;
    wiz_pill(fx, fy, fw, fh, g_reg.password, g_reg.pw_len, g_reg.active_field == 0, !g_show_password, "Password",
             g_show_password ? nullptr : g_reg_pw_dot_pop, a);
    // show / hide
    const char* sh = g_show_password ? "Hide" : "Show";
    int shw = LockFX::Measure(F_SEMI, S(12.0f), sh);
    g_wiz.eye_w = shw + (int)S(16.0f); g_wiz.eye_h = fh;
    g_wiz.eye_x = fx + fw - g_wiz.eye_w - (int)S(6.0f); g_wiz.eye_y = fy;
    LockFX::Text(F_SEMI, g_wiz.eye_x + (int)S(8.0f), (int)(fy + fh * 0.5f + S(12.0f) * 0.36f), S(12.0f), sh, 0xFFFFFF,
                 hover_rect(g_wiz.eye_x, g_wiz.eye_y, g_wiz.eye_w, g_wiz.eye_h) ? a : a * 150 / 255);

    int strength = UserManager::MeasurePassword(g_reg.password);
    if (strength < 0) strength = 0;
    if (strength > 3) strength = 3;
    const char* labels[4] = { "Weak", "Fair", "Strong", "Very strong" };
    uint32_t scols[4] = { 0xE8796B, 0xE8A86B, 0xE8D46B, 0x8FD69A };
    int my2 = fy + fh + (int)S(12.0f);
    float seg = (fw - S(6.0f) * 3) / 4.0f;
    for (int i = 0; i < 4; i++){
        bool on = g_reg.pw_len > 0 && i <= strength;
        LockFX::Round(fx + i * (seg + S(6.0f)), (float)my2, seg, S(4.0f), S(2.0f), on ? scols[strength] : 0xFFFFFF, on ? a : a * 40 / 255);
    }
    if (g_reg.pw_len > 0) LockFX::Text(F_MEDIUM, fx, my2 + (int)S(22.0f), S(12.0f), labels[strength], scols[strength], a);

    fy = my2 + (int)S(38.0f);
    g_wiz.cf_x = fx; g_wiz.cf_y = fy; g_wiz.cf_w = fw; g_wiz.cf_h = fh;
    wiz_pill(fx, fy, fw, fh, g_reg.confirm, g_reg.cf_len, g_reg.active_field == 1, !g_show_password, "Confirm password",
             g_show_password ? nullptr : g_reg_cf_dot_pop, a);
    if (g_reg.cf_len > 0){
        bool match = (g_reg.cf_len == g_reg.pw_len);
        if (match) for (int i=0;i<g_reg.cf_len;i++) if (g_reg.confirm[i] != g_reg.password[i]) { match=false; break; }
        if (!match) LockFX::Text(F_MEDIUM, fx, fy + fh + (int)S(20.0f), S(12.0f), "The passwords do not match", 0xFFB4A8, a);
    }
    fy += fh + (int)S(36.0f);
    LockFX::Text(F_MEDIUM, fx, fy + (int)S(12.0f), S(12.0f), "Optional PIN for a quick sign-in", 0xFFFFFF, a * 170 / 255);
    g_wiz.pin_x = fx; g_wiz.pin_y = fy + (int)S(22.0f);
    g_wiz.pin_w = (int)S(150.0f); g_wiz.pin_h = fh;
    wiz_pill(g_wiz.pin_x, g_wiz.pin_y, g_wiz.pin_w, g_wiz.pin_h, g_reg.pin, g_reg.pin_len, g_reg.active_field == 2, true, "PIN",
             g_reg_pin_dot_pop, a);

    int bh = (int)S(42.0f), bw = (int)S(140.0f);
    int by = (int)(py + ph - S(64.0f));
    g_wiz.next_x = (int)(cx + pw * 0.5f - S(40.0f)) - bw; g_wiz.next_y = by; g_wiz.next_w = bw; g_wiz.next_h = bh;
    g_wiz.back_x = (int)(cx - pw * 0.5f + S(40.0f)); g_wiz.back_y = by; g_wiz.back_w = bw; g_wiz.back_h = bh;
    bool match = g_reg.pw_len == g_reg.cf_len && g_reg.pw_len >= 6;
    if (match) for (int i = 0; i < g_reg.pw_len; i++) if (g_reg.password[i] != g_reg.confirm[i]) { match = false; break; }
    wiz_button(g_wiz.back_x, by, bw, bh, "Back", false, true, a);
    wiz_button(g_wiz.next_x, by, bw, bh, "Next", true, match, a);
}

static void draw_wizard_step3(float cx, int a){
    float pw = S(580.0f), ph = S(500.0f);
    float py = g_h * 0.5f - ph * 0.5f + S(24.0f);
    wiz_frame(2, cx, py, pw, ph, "Make it yours", "You can change all of this later in Settings", a);
    float rx = cx - pw * 0.5f + S(40.0f);
    float cw = pw - S(80.0f);
    float ry = py + S(122.0f);
    wiz_label(rx, ry, "Accent colour", a);
    ry += S(14.0f);
    float sw = S(34.0f), gap = S(14.0f);
    g_wiz.accent_size = (int)sw;
    for (int i = 0; i < 6; i++){
        float x = rx + i * (sw + gap);
        g_wiz.accent_x[i] = (int)x; g_wiz.accent_y[i] = (int)ry;
        if (g_reg.accent == ACCENTS[i]) LockFX::Ring(x + sw * 0.5f, ry + sw * 0.5f, sw * 0.5f + S(4.0f), S(2.0f), 0xFFFFFF, a);
        LockFX::Circle(x + sw * 0.5f, ry + sw * 0.5f, sw * 0.5f, ACCENTS[i] & 0xFFFFFF, a);
    }
    float ty = ry + sw + S(30.0f);
    wiz_label(rx, ty, "Time zone", a);
    ty += S(10.0f);
    g_wiz.tz_w = (int)(cw * 0.5f - S(6.0f)); g_wiz.tz_h = (int)S(28.0f);
    for (int i = 0; i < 6; i++){
        int row = i / 2, col = i % 2;
        float x = rx + col * (g_wiz.tz_w + S(12.0f));
        float y = ty + row * (g_wiz.tz_h + S(4.0f));
        g_wiz.tz_x[i] = (int)x; g_wiz.tz_y[i] = (int)y;
        bool sel = (g_reg.timezone_idx == i);
        if (sel) LockFX::Round(x, y, (float)g_wiz.tz_w, (float)g_wiz.tz_h, g_wiz.tz_h * 0.5f, 0xFFFFFF, a * 38 / 255);
        LockFX::Ring(x + S(14.0f), y + g_wiz.tz_h * 0.5f, S(6.0f), S(1.5f), 0xFFFFFF, a * 200 / 255);
        if (sel) LockFX::Circle(x + S(14.0f), y + g_wiz.tz_h * 0.5f, S(3.0f), 0xFFFFFF, a);
        LockFX::Text(F_MEDIUM, (int)(x + S(28.0f)), (int)(y + g_wiz.tz_h * 0.5f + S(12.0f) * 0.36f), S(12.0f), TIMEZONES[i], 0xFFFFFF, a * 230 / 255);
    }
    float ly = ty + 3 * (g_wiz.tz_h + S(4.0f)) + S(26.0f);
    wiz_label(rx, ly, "Language", a);
    ly += S(10.0f);
    g_wiz.lang_w = (int)((cw - S(6.0f) * 4) / 5.0f); g_wiz.lang_h = (int)S(28.0f);
    for (int i = 0; i < 5; i++){
        float x = rx + i * (g_wiz.lang_w + S(6.0f));
        g_wiz.lang_x[i] = (int)x; g_wiz.lang_y[i] = (int)ly;
        bool sel = (g_reg.language_idx == i);
        LockFX::Round(x, ly, (float)g_wiz.lang_w, (float)g_wiz.lang_h, g_wiz.lang_h * 0.5f, sel ? 0xF4F1EE : 0xFFFFFF, sel ? a * 230 / 255 : a * 38 / 255);
        LockFX::TextCenter(F_SEMI, (int)(x + g_wiz.lang_w * 0.5f), (int)(ly + g_wiz.lang_h * 0.5f + S(11.0f) * 0.36f), S(11.0f), LANGUAGES[i],
                           sel ? 0x1A1715 : 0xFFFFFF, a);
    }
    float auy = ly + g_wiz.lang_h + S(24.0f);
    g_wiz.auto_x = (int)rx; g_wiz.auto_y = (int)auy; g_wiz.auto_w = (int)S(46.0f); g_wiz.auto_h = (int)S(26.0f);
    LockFX::Round(rx, auy, (float)g_wiz.auto_w, (float)g_wiz.auto_h, g_wiz.auto_h * 0.5f, g_reg.auto_login ? 0xF4F1EE : 0xFFFFFF,
                  g_reg.auto_login ? a * 230 / 255 : a * 50 / 255);
    float kx = g_reg.auto_login ? rx + g_wiz.auto_w - g_wiz.auto_h * 0.5f : rx + g_wiz.auto_h * 0.5f;
    LockFX::Circle(kx, auy + g_wiz.auto_h * 0.5f, g_wiz.auto_h * 0.5f - S(3.0f), g_reg.auto_login ? 0x1A1715 : 0xFFFFFF, a);
    LockFX::Text(F_MEDIUM, (int)(rx + g_wiz.auto_w + S(12.0f)), (int)(auy + g_wiz.auto_h * 0.5f + S(13.0f) * 0.36f), S(13.0f),
                 "Sign in automatically", 0xFFFFFF, a * 230 / 255);

    int bh = (int)S(42.0f), bw = (int)S(140.0f);
    int by = (int)(py + ph - S(64.0f));
    g_wiz.next_x = (int)(cx + pw * 0.5f - S(40.0f)) - bw; g_wiz.next_y = by; g_wiz.next_w = bw; g_wiz.next_h = bh;
    g_wiz.back_x = (int)(cx - pw * 0.5f + S(40.0f)); g_wiz.back_y = by; g_wiz.back_w = bw; g_wiz.back_h = bh;
    wiz_button(g_wiz.back_x, by, bw, bh, "Back", false, true, a);
    wiz_button(g_wiz.next_x, by, bw, bh, "Next", true, true, a);
}

static void draw_wizard_step4(float cx, int a){
    float pw = S(540.0f), ph = S(470.0f);
    float py = g_h * 0.5f - ph * 0.5f + S(24.0f);
    wiz_frame(3, cx, py, pw, ph, "All set?", "Check the details, then create the account", a);
    float iw = pw - S(60.0f), ix = cx - iw * 0.5f;
    float iy = py + S(108.0f);
    LockFX::Round(ix, iy, iw, S(250.0f), S(14.0f), 0x000000, a * 50 / 255);
    g_wiz.edit_w = (int)S(52.0f); g_wiz.edit_h = (int)S(24.0f);
    auto edit = [&](int i, float y){
        g_wiz.edit_x[i] = (int)(ix + iw - S(68.0f)); g_wiz.edit_y[i] = (int)y;
        bool hv = hover_rect(g_wiz.edit_x[i], g_wiz.edit_y[i], g_wiz.edit_w, g_wiz.edit_h);
        LockFX::Round((float)g_wiz.edit_x[i], y, (float)g_wiz.edit_w, (float)g_wiz.edit_h, g_wiz.edit_h * 0.5f, 0xFFFFFF, (hv ? 76 : 38) * a / 255);
        LockFX::TextCenter(F_SEMI, g_wiz.edit_x[i] + g_wiz.edit_w / 2, (int)(y + g_wiz.edit_h * 0.5f + S(11.0f) * 0.36f), S(11.0f), "Edit", 0xFFFFFF, a);
    };
    float sy = iy + S(16.0f);
    const char* dn = g_reg.display_name[0] ? g_reg.display_name : g_reg.username;
    draw_avatar_at(ix + S(42.0f), sy + S(26.0f), S(24.0f), -1, g_reg.avatar_id, dn, a);
    LockFX::Text(F_BOLD, (int)(ix + S(80.0f)), (int)(sy + S(22.0f)), S(16.0f), dn, 0xFFFFFF, a);
    LockFX::Text(F_MEDIUM, (int)(ix + S(80.0f)), (int)(sy + S(42.0f)), S(12.0f), g_reg.username, 0xFFFFFF, a * 170 / 255);
    edit(0, sy + S(14.0f));
    LockFX::Round(ix + S(16.0f), sy + S(64.0f), iw - S(32.0f), S(1.0f), 0, 0xFFFFFF, a * 40 / 255);
    sy += S(78.0f);
    float lx = ix + S(22.0f), vx = ix + S(130.0f), lpx = S(13.0f);
    auto row = [&](float y, const char* l, const char* v){
        LockFX::Text(F_SEMI, (int)lx, (int)y, lpx, l, 0xFFFFFF, a);
        LockFX::Text(F_MEDIUM, (int)vx, (int)y, lpx, v, 0xFFFFFF, a * 190 / 255);
    };
    row(sy + S(14.0f), "Password", "");
    for (int i = 0; i < 8; i++) LockFX::Circle(vx + S(4.0f) + i * S(10.0f), sy + S(14.0f) - lpx * 0.34f, S(3.0f), 0xFFFFFF, a * 190 / 255);
    row(sy + S(34.0f), "PIN", g_reg.pin_len > 0 ? "Enabled" : "Off");
    edit(1, sy + S(12.0f));
    LockFX::Round(ix + S(16.0f), sy + S(50.0f), iw - S(32.0f), S(1.0f), 0, 0xFFFFFF, a * 40 / 255);
    sy += S(64.0f);
    row(sy + S(14.0f), "Time zone", TIMEZONES[g_reg.timezone_idx]);
    row(sy + S(34.0f), "Language", LANGUAGES[g_reg.language_idx]);
    row(sy + S(54.0f), "Auto sign-in", g_reg.auto_login ? "On" : "Off");
    LockFX::Circle(vx + S(110.0f), sy + S(50.0f), S(7.0f), g_reg.accent & 0xFFFFFF, a);
    edit(2, sy + S(30.0f));

    int bh = (int)S(44.0f), bw = (int)S(190.0f), bbw = (int)S(140.0f);
    int by = (int)(py + ph - S(64.0f));
    g_wiz.next_x = (int)(cx + pw * 0.5f - S(40.0f)) - bw; g_wiz.next_y = by; g_wiz.next_w = bw; g_wiz.next_h = bh;
    g_wiz.back_x = (int)(cx - pw * 0.5f + S(40.0f)); g_wiz.back_y = by; g_wiz.back_w = bbw; g_wiz.back_h = bh;
    wiz_button(g_wiz.back_x, by, bbw, bh, "Back", false, true, a);
    wiz_button(g_wiz.next_x, by, bw, bh, "Create account", true, true, a);
}

// INPUT HANDLERS
// edit_buf returns: -1 on backspace consumed, 0 if ignored, +1 if char appended (with index in *out_idx).
static int edit_buf(char* buf, int* len, int max, char c, int* out_idx){
    if (!buf || !len || max < 1) return 0;
    if (c == '\b' || c == 127){
        if (*len > 0){ (*len)--; buf[*len]=0; return -1; }
        return 0;
    }
    if (c < 32 || c > 126) return 0;
    if (*len < max - 1){
        int idx = *len;
        buf[idx] = c;
        (*len)++;
        buf[*len] = 0;
        if (out_idx) *out_idx = idx;
        return 1;
    }
    return 0;
}

static bool wizard_can_advance(){
    if (LockScreen::current_state == LockScreen::WIZ_PROFILE){
        return UserManager::IsUsernameValid(g_reg.username) &&
               !UserManager::IsUsernameTaken(g_reg.username) &&
               g_reg.user_len > 0;
    }
    if (LockScreen::current_state == LockScreen::WIZ_SECURITY){
        bool match = (g_reg.pw_len == g_reg.cf_len);
        if (match) {
            for (int i = 0; i < g_reg.pw_len; i++) {
                if (g_reg.password[i] != g_reg.confirm[i]) {
                    match = false;
                    break;
                }
            }
        }
        return match && g_reg.pw_len >= 6;
    }
    return LockScreen::current_state == LockScreen::WIZ_PREFS ||
           LockScreen::current_state == LockScreen::WIZ_SUMMARY;
}

static void wiz_slide(float dir){
    // the new step comes in from dir (+1 right, -1 left)
    if (g_anim) { s_wiz.x = dir; s_wiz.v = 0.0f; }
    s_wiz.t = 0.0f;
}

static void begin_exit();

static void wizard_go_back(){
    if (LockScreen::current_state == LockScreen::WIZ_SECURITY) LockScreen::current_state = LockScreen::WIZ_PROFILE;
    else if (LockScreen::current_state == LockScreen::WIZ_PREFS) LockScreen::current_state = LockScreen::WIZ_SECURITY;
    else if (LockScreen::current_state == LockScreen::WIZ_SUMMARY) LockScreen::current_state = LockScreen::WIZ_PREFS;
    else return;
    wiz_slide(-1.0f);
}

static void wizard_go_next(){
    if (!wizard_can_advance()) return;

    if (LockScreen::current_state == LockScreen::WIZ_PROFILE){
        if (g_reg.display_len == 0){
            scpy(g_reg.display_name, g_reg.username, 48);
            g_reg.display_len = slen(g_reg.display_name);
        }
        LockScreen::current_state = LockScreen::WIZ_SECURITY;
        g_reg.active_field = 0;
        wiz_slide(+1.0f);
        return;
    }

    if (LockScreen::current_state == LockScreen::WIZ_SECURITY){
        LockScreen::current_state = LockScreen::WIZ_PREFS;
        g_reg.active_field = 0;
        wiz_slide(+1.0f);
        return;
    }

    if (LockScreen::current_state == LockScreen::WIZ_PREFS){
        LockScreen::current_state = LockScreen::WIZ_SUMMARY;
        wiz_slide(+1.0f);
        return;
    }

    if (LockScreen::current_state == LockScreen::WIZ_SUMMARY){
        User u;
        for (int i = 0; i < (int)sizeof(User); i++) ((char*)&u)[i] = 0;
        scpy(u.username, g_reg.username, 32);
        scpy(u.display_name, g_reg.display_name, 48);
        u.avatar_id = g_reg.avatar_id;
        u.accent_color = g_reg.accent;
        scpy(u.timezone, TIMEZONES[g_reg.timezone_idx], 32);
        scpy(u.language, LANGUAGES[g_reg.language_idx], 16);
        u.auto_login = g_reg.auto_login;
        u.is_admin = (UserManager::GetUserCount() == 0);
        if (g_reg.pin_len > 0){
            char salt[24];
            UserManager::GenerateSalt(salt);
            scpy(u.salt, salt, 24);
            UserManager::HashPassword(salt, g_reg.pin, u.pin_hash);
            u.has_pin = true;
        }
        if (UserManager::RegisterUser(u, g_reg.password)){
            UserManager::Login(g_reg.username, g_reg.password);
            // wipe sensitive plaintext from RAM before transitioning out
            for (int i = 0; i < 64; i++){ g_reg.password[i] = 0; g_reg.confirm[i] = 0; }
            for (int i = 0; i < 16; i++) g_reg.pin[i] = 0;
            g_reg.pw_len = 0; g_reg.cf_len = 0; g_reg.pin_len = 0;
            begin_exit();
        }
    }
}

// Trigger the per-dot pop animation at the appended index, with bounds checks.
static void trigger_pop(int* pop_arr, int max, int idx){
    if (idx < 0 || idx >= max) return;
    pop_arr[idx] = DOT_POP_MS;
}

// Decay all dot pop timers by dt ms; true while any is still running.
static bool tick_pops(int dt){
    bool any = false;
    for (int i = 0; i < 64; i++){
        if (g_login_dot_pop[i] > 0){ g_login_dot_pop[i] -= dt; if (g_login_dot_pop[i] < 0) g_login_dot_pop[i] = 0; any = true; }
        if (g_reg_pw_dot_pop[i]  > 0){ g_reg_pw_dot_pop[i]  -= dt; if (g_reg_pw_dot_pop[i]  < 0) g_reg_pw_dot_pop[i]  = 0; any = true; }
        if (g_reg_cf_dot_pop[i]  > 0){ g_reg_cf_dot_pop[i]  -= dt; if (g_reg_cf_dot_pop[i]  < 0) g_reg_cf_dot_pop[i]  = 0; any = true; }
    }
    for (int i = 0; i < 16; i++){
        if (g_reg_pin_dot_pop[i] > 0){ g_reg_pin_dot_pop[i] -= dt; if (g_reg_pin_dot_pop[i] < 0) g_reg_pin_dot_pop[i] = 0; any = true; }
    }
    return any;
}

static void clear_login_pw(){
    for (int i = 0; i < 64; i++){ g_login_pw[i] = 0; g_login_dot_pop[i] = 0; }
    g_login_pw_len = 0;
}

// state changes
static void to_login(){
    LockScreen::current_state = LockScreen::LOGIN;
    clear_login_pw();
    g_err_t = 0;
    g_popup_open = false;
}
static void to_idle(){
    LockScreen::current_state = LockScreen::IDLE;
    clear_login_pw();
    g_err_t = 0;
    g_popup_open = false;
}
static void begin_exit(){
    LockScreen::current_state = LockScreen::FADE_OUT;
    g_popup_open = false;
    spring_set(s_exit, 0.0f);
    s_exit.t = 1.0f;
}

// key presses come from the input event ring through a focused subscriber:
// Keyboard::IsKeyPressed compares two polls and misses a press and release
// that both land between them (a quick tap of Esc, every scripted key).
static volatile int g_k_esc = 0, g_k_enter = 0, g_k_left = 0, g_k_right = 0;
static void lock_key_cb(void*, int, Key key, bool pressed){
    if (!pressed) return;
    if (key == KEY_ESC) g_k_esc++;
    else if (key == KEY_ENTER) g_k_enter++;
    else if (key == KEY_LEFT) g_k_left++;
    else if (key == KEY_RIGHT) g_k_right++;
}
static bool take_key(volatile int& k){
    if (!k) return false;
    k = 0;
    return true;
}

static void power_action(int act){
    g_popup_open = false;
    if (Scheduler::IsPreemptiveKernelSchedulerActive()){
        // the power worker runs the shutdown film, which this loop draws
        PowerManager::Request((PowerManager::Action)act, "lockscreen");
        return;
    }
    // the first lock screen runs before the scheduler and the power worker:
    // save what there is and go straight to the firmware.
    if (act == PowerManager::ACTION_SLEEP) return;
    SerialLogger::Log(act == PowerManager::ACTION_RESTART ? "[lock] restart from the lock screen\r\n"
                                                          : "[lock] shut down from the lock screen\r\n");
    DataFs::SyncAll();   // flush and sync the data volume before the firmware power action.
    UserManager::PersistToDisk();
    BootCfg::CleanRestart();
    if (act == PowerManager::ACTION_RESTART) HAL::Reboot();
    else HAL::PowerOff();
}

static bool try_login(){
    bool ok = UserManager::Login(g_login_user, g_login_pw);
    clear_login_pw();
    if (ok){
        begin_exit();
        return true;
    }
    LockScreen::current_state = LockScreen::SHAKE;
    g_shake_total = 460; g_shake_t = g_anim ? 460 : 0;
    g_err_t = ERR_MS;
    return false;
}

// the frame
static bool is_wizard(){
    return LockScreen::current_state >= LockScreen::WIZ_PROFILE && LockScreen::current_state <= LockScreen::WIZ_SUMMARY;
}

static float larger(float a, float b) { return a > b ? a : b; }

static void theme_lock(float exit_e) {
    const auto& d = Theme::Cur();
    const auto& p = Theme::C();
    bool press = d.icons == Theme::Icons::Stamp;
    bool sign = d.icons == Theme::Icons::Block;
    bool dial = d.depth == Theme::Depth::Hairline;
    bool split = d.lock == Theme::Lock::Split;
    bool corner = d.lock == Theme::Lock::Corner;
    bool idle = LockScreen::current_state == LockScreen::IDLE;
    bool verifying = LockScreen::current_state == LockScreen::VERIFY;
    float unit = smaller(g_w/1440.f,g_h/900.f);
    float cover = larger(g_w/1440.f,g_h/900.f);
    float u = larger(.74f,unit);
    int a = (int)(255*(1-exit_e));
    int cx = g_w/2, cy = g_h*27/100;
    if (split) { cx = g_w*23/100; cy = g_h/2; }
    if (corner) { cx = g_w*22/100; cy = sign ? g_h*72/100 : g_h*40/100; }
    int face = split ? F_MEDIUM : F_BLACK;
    float px = unit*(corner ? 184 : split ? 166 : 154);
    float date = larger(14,unit*21);
    uint32_t ink = press ? p.focus : p.lockInk;
    int span = g_w*(corner || split ? 36 : 46)/100;
    if (dial) {
        cx = g_w/2 + (int)(370*cover);
        cy = g_h/2 - (int)(223*cover);
        int r = (int)(121*cover);
        if (cx+r > g_w || cy-r < 0) { cx = g_w*70/100; cy = g_h*28/100; r = (int)(121*unit); }
        LockFX::Circle(cx,cy,r,p.focus,a);
        LockFX::Circle(cx,cy,r-2,p.panel,a);
        LockFX::Circle(cx,cy-r*.62f,r*.18f,p.focus,a);
        LockFX::Circle(cx+r*.07f,cy-r*.67f,r*.17f,p.panel,a);
        span = (int)(r*1.62f);
        px = 64*cover;
        date = larger(12,14*unit);
    }
    if (corner) {
        int cw = span+(int)(42*unit), ch = (int)(252*unit);
        int left = sign ? -10 : cx-cw/2, top = cy-ch/2;
        if (sign) cw = cx*2+10;
        ThemeShell::Surface(left,top,cw,ch,a);
        if (sign) LockFX::Round(left,top+ch-14*unit,cw,9*unit,0,p.focus,a);
    }
    if (g_cfg.clock_show) {
        int maxw = span-(g_ampm[0] ? (int)(42*u) : 0);
        int tw = dial ? FontTTF::MeasureMono(px,g_clock_str) : LockFX::Measure(face,px,g_clock_str);
        if (tw > maxw && maxw > 0) px *= (float)maxw/tw;
        int base = cy+(int)(px*.21f);
        if (dial) {
            int width = FontTTF::MeasureMono(px,g_clock_str);
            FontTTF::DrawMono(cx-width/2,cy-(int)(px*.54f),px,g_clock_str,ink);
        } else {
            if (press) LockFX::TextCenter(face,cx+(int)(4*u),base+(int)(3*u),px,g_clock_str,p.edge,a);
            LockFX::TextCenter(face,cx,base,px,g_clock_str,ink,a);
        }
        if (g_ampm[0]) LockFX::TextCenter(F_SEMI,cx,cy-(int)(px*.56f),date,g_ampm,ink,a);
    }
    char day[48];
    {
        // "Monday, 14 December"; the dial has room for "MON 14 DEC" only
        const auto now = TimeManager::NowLocalDateTime();
        static const char* const days[] = { "Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday" };
        static const char* const months[] = { "January","February","March","April","May","June","July","August","September","October","November","December" };
        int n = 0, m = now.mon >= 1 && now.mon <= 12 ? now.mon-1 : 0, y = now.year, k = m+1;
        if (k < 3) { k += 12; --y; }
        const char* wd = days[(now.dom+(13*k+3)/5+y+y/4-y/100+y/400+1)%7];
        auto put = [&](const char* t, int max) { for (int i = 0; t[i] && i < max; ++i) { char c = t[i]; day[n++] = (sign || dial) && c >= 'a' && c <= 'z' ? c-32 : c; } };
        put(wd,dial ? 3 : 20);
        put(sign || dial ? " " : ", ",2);
        if (now.dom > 9) day[n++] = '0'+now.dom/10;
        day[n++] = '0'+now.dom%10; day[n++] = ' ';
        put(months[m],dial ? 3 : 20);
        day[n] = 0;
    }
    if (g_cfg.date_show) {
        int y = cy+(int)(dial ? 46*cover : 86*unit);
        if (press) LockFX::Round(cx-span/2,y-date*1.4f,span,2,0,p.edge,a);
        if (dial) ThemeShell::Label(cx-span/2,y-(int)date,span,date,day,p.focus,2,true,true);
        else {
            float dp = date;
            int dw = LockFX::Measure(F_BOLD,dp,day);
            if (dw > span-16) dp *= (span-16.f)/dw;
            LockFX::TextCenter(sign ? F_BLACK : F_BOLD,cx,y,dp,day,p.lockInk,a);
        }
    }

    int n = UserManager::GetUserCount();
    if (!n) return;
    if (g_active_user_idx >= n || g_active_user_idx < 0) g_active_user_idx = 0;
    float x = dial ? cx : split ? g_w*.78f : corner ? g_w*.82f : g_w*.5f;
    float mid = dial ? g_h*.66f : split ? g_h*.48f : g_h*.74f;
    float width = 288*u, h = 40*u, rad = smaller(d.r_ctl*u,h/2);
    x = smaller(x,g_w-width/2-20);
    mid = smaller(mid,g_h-142*u);
    if (corner) ThemeShell::Surface(x-width/2-16*u,mid-90*u,width+32*u,202*u,a);
    float ay = mid-34*u;
    bool lip = d.icons == Theme::Icons::Flat;
    for (int i = 0; i < n && i < UserManager::MAX_USERS; ++i) {
        float distance = i-s_user.x;
        float near = clamp01(1-(distance < 0 ? -distance : distance));
        float ax = x+distance*79*u, r = (24+12*near)*u;
        if (distance < -1.4f || distance > 1.4f) { g_hit.user_r[i] = 0; continue; }
        const User& user = UserManager::users[i];
        if (lip) {
            LockFX::Circle(ax,ay+4*u,r+2*u,p.edge,a);
            LockFX::Circle(ax,ay,r+2*u,p.edge,a);
        } else {
            LockFX::Circle(ax,ay,r+(dial ? 6 : 2.5f)*u,p.focus,a);
            if (dial) LockFX::Circle(ax,ay,r+5*u,p.win,a);
        }
        draw_avatar_at(ax,ay,r,i,user.avatar_id,user.display_name[0] ? user.display_name : user.username,a);
        g_hit.user_x[i] = ax; g_hit.user_y[i] = ay; g_hit.user_r[i] = r;
    }
    const User& user = UserManager::users[g_active_user_idx];
    const char* name = user.display_name[0] ? user.display_name : user.username;
    float fs = larger(14,17*u);
    int label_w = smaller(width,FontTTF::MeasureText(fs,name,true)+26*u);
    LockFX::Round(x-label_w/2,mid+10*u,label_w,28*u,rad,p.panel,a);
    ThemeShell::Label(x-label_w/2,mid+13*u,label_w,fs,name,p.text,1,true);

    float gy = mid+49*u, gx = x-width/2+shake_offset();
    float pw = idle ? width : width-h-6*u;
    float line = d.depth == Theme::Depth::Wide ? 0 : d.depth == Theme::Depth::Hard || sign ? 2 : 1;
    if (lip) LockFX::Round(gx,gy+5*u,pw,h,rad,p.edge,a);
    if (line) LockFX::Round(gx,gy,pw,h,rad,p.edge,a*Theme::Alpha(p.edge)/255);
    LockFX::Round(gx+line,gy+line,pw-2*line,h-2*line,rad-line,sign || !press ? p.panel : p.card,a);
    if (idle || !g_login_pw_len) {
        const char* hint = idle ? g_cfg.hint : "Password";
        ThemeShell::Label(gx+6,gy+(h-fs)/2,pw-12,fs,hint,p.text,dial ? 2 : 0,true);
    } else {
        int fit = (int)((pw-20)/(12*u));
        int dots = g_login_pw_len < fit ? g_login_pw_len : fit;
        for (int i = 0; i < dots; ++i)
            LockFX::Circle(gx+pw/2+(i-(dots-1)*.5f)*12*u,gy+h/2,4*u,p.text,a);
    }
    if (!idle) {
        float bx = gx+width-h;
        g_hit.pw_x = gx; g_hit.pw_y = gy; g_hit.pw_w = pw; g_hit.pw_h = h;
        g_hit.btn_x = bx; g_hit.btn_y = gy; g_hit.btn_w = g_hit.btn_h = h;
        LockFX::Round(bx,gy,h,h,rad,p.accent,a);
        g_icon = p.accentInk & 0xFFFFFF;
        if (verifying) draw_spinner(bx+h/2,gy+h/2,h*.28f,a);
        else icon_arrow(bx+h/2,gy+h/2,h*.52f,a);
        g_icon = 0xFFFFFF;
        const char* msg = verifying ? "Logging in" : g_err_t > 0 ? "Incorrect password, try again" :
                          s_caps.x > .01f ? "Caps Lock is on" : nullptr;
        if (msg) {
            LockFX::Round(gx,gy+h+4,width,26*u,rad,p.panel,a);
            ThemeShell::Label(gx,gy+h+6,width,larger(13,15*u),msg,p.text,1,true);
        }
        draw_menu_area(1-exit_e);
    }
}

static void compose_frame(){
    uint32_t* buf = (Graphics::GetBpp() == 32) ? (uint32_t*)Graphics::GetBuffer() : nullptr;
    int pitch = (int)(Graphics::GetPitch() / 4);
    LockFX::SetTarget(buf, pitch, g_sw, g_sh);
    if (buf) LockFX::BgBlit();
    else Graphics::FillRect(0, 0, g_sw, g_sh, 0xFF000000u | LockFX::BgAverage());

    float exit_e = clamp01(s_exit.x);
    bool exiting = LockScreen::current_state == LockScreen::FADE_OUT;
    if (themed_lock) {
        theme_lock(exit_e);
        LockFX::SetTarget(nullptr,0,0,0);
        return;
    }
    if (is_wizard() || (exiting && s_wiz_in.x > 0.01f)){
        float off = s_wiz.x * S(220.0f);
        float wa = clamp01(1.0f - (s_wiz.x < 0 ? -s_wiz.x : s_wiz.x) * 0.9f) * clamp01(s_wiz_in.x) * (1.0f - exit_e);
        int a = (int)(wa * 255.0f);
        float cx = g_w * 0.5f + off;
        float k0 = K;
        float zoom = 1.0f + 0.06f * exit_e;
        K = K * zoom;
        if (a > 0){
            switch (LockScreen::current_state){
                case LockScreen::WIZ_PROFILE:  draw_wizard_step1(cx, a); break;
                case LockScreen::WIZ_SECURITY: draw_wizard_step2(cx, a); break;
                case LockScreen::WIZ_PREFS:    draw_wizard_step3(cx, a); break;
                default:                       draw_wizard_step4(cx, a); break;
            }
        }
        K = k0;
    } else {
        if (s_lock.x > 0.004f) draw_lock_layer(clamp01(s_lock.x));
        if (s_login.x > 0.004f){
            draw_login_layer(clamp01(s_login.x), exit_e);
            draw_menu_area(clamp01(s_login.x) * (1.0f - exit_e));
        }
    }
    draw_signature(1.0f - exit_e);
    draw_battery_warning();
    LockFX::SetTarget(nullptr, 0, 0, 0);
}

// entry into the desktop
static bool     g_entry_armed = false;
static bool     g_entry_started = false;
static uint64_t g_entry_last = 0;
static Spring1  s_entry;
static uint32_t* g_entry_tmp = nullptr;
static size_t   g_entry_tmp_bytes = 0;
static float    g_entry_rise = 0.0f;

static void entry_end(){
    g_entry_armed = false;
    g_entry_started = false;
    if (g_entry_tmp) PMM::FreeBytes(g_entry_tmp, g_entry_tmp_bytes);
    g_entry_tmp = nullptr; g_entry_tmp_bytes = 0;
    LockFX::BgFree();
    Graphics::MarkFullScreenDirty();
}

bool LockScreen::EntryActive(){ return g_entry_armed; }

void LockScreen::EntryComposite(){
    if (!g_entry_armed) return;
    int w = Graphics::GetWidth(), h = Graphics::GetHeight();
    const uint32_t* bg = LockFX::BgPixels();
    if (!bg || Graphics::GetBpp() != 32 || w != g_sw || h != g_sh) { entry_end(); return; }
    uint32_t* bb = (uint32_t*)Graphics::GetBuffer();
    int pitch = (int)(Graphics::GetPitch() / 4);
    if (!bb) { entry_end(); return; }
    uint64_t now = Timer::GetRealMs64();
    if (!g_entry_started){
        g_entry_started = true;
        g_entry_last = now;
        spring_set(s_entry, 0.0f);
        s_entry.t = 1.0f;
        g_entry_tmp_bytes = (size_t)w * h * 4u;
        g_entry_tmp = (uint32_t*)PMM::AllocBytes(g_entry_tmp_bytes);
        if (!g_entry_tmp) { g_entry_tmp_bytes = 0; entry_end(); return; }
    }
    float dt = (float)(now - g_entry_last) * 0.001f;
    if (dt > 0.05f) dt = 0.05f;
    g_entry_last = now;
    WMMotion::SpringStep(s_entry, 0.80f / g_speed, 1.0f, dt);
    float p = s_entry.x;
    if (p >= 0.995f || WMMotion::SpringRest(s_entry, 0.003f)) { entry_end(); return; }
    // the desktop (already composed in bb) rises out of the lock background
    for (int y = 0; y < h; y++) BlitSIMD::Copy(g_entry_tmp + (size_t)y * w, bb + (size_t)y * pitch, (size_t)w);
    for (int y = 0; y < h; y++) BlitSIMD::Copy(bb + (size_t)y * pitch, bg + (size_t)y * w, (size_t)w);
    float pa = clamp01(p * 1.25f);
    int a = (int)(pa * pa * (3.0f - 2.0f * pa) * 255.0f);
    int dy = (int)((1.0f - clamp01(p)) * g_entry_rise);
    if (dy < 0) dy = 0;
    for (int y = dy; y < h; y++){
        const uint32_t* s = g_entry_tmp + (size_t)(y - dy) * w;
        uint32_t* d = bb + (size_t)y * pitch;
        if (a >= 255) BlitSIMD::Copy(d, s, (size_t)w);
        else if (a > 0) BlitSIMD::BlendSrcConstA(d, s, (size_t)w, (uint8_t)a);
    }
    Graphics::MarkFullScreenDirty();
}

// MAIN LOOP
static void reset_motion(bool wizard){
    spring_set(s_lock, wizard ? 0.0f : 1.0f);
    spring_set(s_login, 0.0f);
    spring_set(s_blur, 1.0f);
    spring_set(s_exit, 0.0f);
    spring_set(s_user, (float)g_active_user_idx);
    spring_set(s_wiz, 0.0f);
    spring_set(s_wiz_in, 0.0f);
    spring_set(s_popup, 0.0f);
    spring_set(s_hover_btn, 0.0f);
    spring_set(s_hover_pw, 0.0f);
    spring_set(s_hover_sess, 0.0f);
    spring_set(s_caps, 0.0f);
}

static void setup_screen(){
    g_sw = Graphics::GetWidth();
    g_sh = Graphics::GetHeight();
    g_w = g_sw; g_h = g_sh;
    // multi-monitor: the lock ui is laid out on the primary output, not centred
    // across the seam of the virtual desktop.
    if (Outputs::Multi()) {
        const Output* po = Outputs::Get(0);
        if (po && po->connected && po->w > 0 && po->h > 0) { g_w = po->w; g_h = po->h; }
    }
    K = (float)g_h / 1080.0f;
    if (K < 0.85f) K = 0.85f;   // small panels still get readable text
    if (K > 3.0f) K = 3.0f;
}

// gfx oracle: one deterministic idle/login frame into the current back buffer.
// the clock strings are cached once so the partial and the reference draw the
// same second; the present is the oracle's business, not this.
void LockScreen::PaintForTest(int state){
    static bool s_init = false;
    static int s_w = 0, s_h = 0;
    setup_screen();
    if (!s_init){
        LockFX::TextInit();
        LockFX::LoadConfig(g_cfg);
        refresh_clock(Timer::GetRealMs64());
        s_init = true;
    }
    static uint32_t generation;
    themed_lock = Theme::Active();
    if (s_w != g_sw || s_h != g_sh || !LockFX::BgPixels() || generation != Theme::Generation()){
        generation = Theme::Generation();
        LockFX::BgInit(g_cfg,g_sw,g_sh,themed_lock);
        s_w = g_sw; s_h = g_sh;
    }
    g_test = true;
    g_anim = g_cfg.animations;
    g_blink_on = true;
    g_shake_t = 0;
    g_err_t = 0;
    g_popup_open = false;
    LockFX::BgRenderAt(0, state == 1 ? 0.0f : 1.0f);
    reset_motion(false);
    if (state == 1 && UserManager::GetUserCount() > 0) {
        current_state = LOGIN;
        spring_set(s_lock, 0.0f); spring_set(s_login, 1.0f); spring_set(s_blur, 0.0f);
        g_active_user_idx = 0; spring_set(s_user, 0.0f);
        g_login_pw_len = 8;
        for (int i = 0; i < 8; i++){ g_login_pw[i] = '*'; g_login_dot_pop[i] = 0; }
        compose_frame();
    } else {
        current_state = IDLE;
        g_login_pw_len = 0;
        compose_frame();
    }
    clear_login_pw();
    current_state = IDLE;
    g_test = false;
}

bool LockScreen::IsUp(){ return g_up; }
static char g_behind[32];      // whose session is behind the lock
const char* LockScreen::Behind(){ return g_up ? g_behind : ""; }

void LockScreen::Show(){
    KCast::OnScreenLocked();   // no picture may continue across the lock screen
    g_up = true;
    // the live wallpaper pauses while the lock screen is up
    struct LiveLock { LiveLock() { LiveWP::SetLocked(true); } ~LiveLock() { LiveWP::SetLocked(false); } } live_lock;
    // a boot without autologin ends its boot film on this screen
    BootAnim::GuiTakeover();
    Keyboard::FlushBuffers();
    // reading the accounts again forgets who is signed in
    g_behind[0] = 0;
    if (UserManager::GetCurrentUserIndex() >= 0) scpy(g_behind, UserManager::GetCurrentUsername(), 32);
    UserManager::Init();
    InputManager::Init();
    // a previous entry that never got composited (another loop)
    if (g_entry_armed) entry_end();
    setup_screen();

    LockFX::TextInit();
    LockFX::LoadConfig(g_cfg);
    g_anim = g_cfg.animations;
    g_speed = (float)g_cfg.anim_speed / 100.0f;
    if (g_speed < 0.25f) g_speed = 0.25f;
    themed_lock = Theme::Active() && UserManager::GetUserCount() > 0;
    if (themed_lock && UIConfig::Bool("compositor.reduced_motion",false)) g_anim = false;
    LockFX::BgInit(g_cfg,g_sw,g_sh,themed_lock);
    g_entry_rise = S(56.0f);

    // hard-reset all transient state so re-entering Show() never carries
    // over a half-finished animation or stale buffers.
    g_running = true;
    g_shake_t = 0; g_shake_total = 0;
    g_err_t = 0;
    g_blink_t = 0; g_blink_on = true;
    g_popup_open = false; g_popup_hover = -1;
    g_clock_read_ms = 0;
    g_show_password = false;
    g_active_user_idx = 0;
    g_login_user[0] = 0;
    clear_login_pw();
    for (int i = 0; i < 64; i++){ g_reg_pw_dot_pop[i] = 0; g_reg_cf_dot_pop[i] = 0; }
    for (int i = 0; i < 16; i++) g_reg_pin_dot_pop[i] = 0;
    free_avatars();

    bool wizard = UserManager::GetUserCount() == 0;
    if (wizard){
        wiz_reset();
        current_state = WIZ_PROFILE;
    } else {
        current_state = IDLE;
    }
    reset_motion(wizard);
    if (wizard) s_wiz_in.t = 1.0f;

    uint64_t now = Timer::GetRealMs64();
    uint64_t last = now, last_frame = 0;
    g_breathe0 = now;
    g_last_input_ms = now;
    refresh_clock(now);
    uint32_t hz = Graphics::GetMonitorHz();
    if (hz < 30 || hz > 500) hz = 60;
    const uint32_t frame_ms = 1000u / hz;
    bool force = true;
    bool caps_prev = false;
    g_k_esc = g_k_enter = g_k_left = g_k_right = 0;
    SubscriberId prev_focus = InputManager::GetFocus();
    SubscriberId key_sub = InputManager::Subscribe(lock_key_cb, nullptr);
    if (key_sub) InputManager::SetFocus(key_sub);
    SerialLogger::Log(wizard ? "[lock] first account wizard\r\n" : "[lock] lock screen up\r\n");

    while (g_running){
        // the first lock screen runs before the scheduler, so before the input
        // process: poll the devices here, or a usb keyboard types nothing.
        if (!Scheduler::IsPreemptiveKernelSchedulerActive()){
            Keyboard::Poll();
            Mouse::Poll();
            USB::PollHID();
        }
        InputManager::Poll();
        KSwap::GuiPump();        // a kernel swap opens and closes windows behind the lock
        if (Scheduler::IsPreemptiveKernelSchedulerActive()) KernelProcesses::GuiIsHere();   // no freeze: the freeze watch looks at the desktop's frames
        if (Scheduler::IsPreemptiveKernelSchedulerActive() && ScreenPower::LockGate()){
            if (!is_wizard()) to_idle();
            last = Timer::GetRealMs64();
            force = true;
        }
        now = Timer::GetRealMs64();
        uint32_t dtm = (uint32_t)(now - last);
        last = now;
        // cap dt to avoid pathological jumps when the OS was paused (debugger, IRQ flood)
        if (dtm > 100) dtm = 100;
        // the timekeeper process keeps the clock once it runs, so adding time here as well
        // would make a locked machine's clock run at double speed.
        if (!Scheduler::IsPreemptiveKernelSchedulerActive()) TimeManager::AdvanceByMs(dtm);
        float dt = (float)dtm * 0.001f;
        bool input = false;

        g_blink_t += (int)dtm;
        if (g_blink_t > 530){ g_blink_on = !g_blink_on; g_blink_t = 0; force = true; }

        bool clicked = Mouse::LeftClicked();
        int mx, my; Mouse::GetPosition(mx, my);
        static int s_mx = -1, s_my = -1;
        if (mx != s_mx || my != s_my){ s_mx = mx; s_my = my; force = true; }
        bool enter_pressed = take_key(g_k_enter) || Keyboard::IsKeyPressed(KEY_ENTER);
        bool esc_pressed   = take_key(g_k_esc)   || Keyboard::IsKeyPressed(KEY_ESC);
        bool left_pressed  = take_key(g_k_left)  || Keyboard::IsKeyPressed(KEY_LEFT);
        bool right_pressed = take_key(g_k_right) || Keyboard::IsKeyPressed(KEY_RIGHT);
        if (clicked || enter_pressed || esc_pressed || left_pressed || right_pressed || Keyboard::HasChar()){
            input = true; g_last_input_ms = now;
        }
        bool caps = Keyboard::GetState().caps_lock;
        if (caps != caps_prev){ caps_prev = caps; force = true; }

        // IDLE
        if (current_state == IDLE){
            if (clicked || enter_pressed || Keyboard::HasChar()){
                // drain any char so it isn't double-applied as the first password char
                while (Keyboard::HasChar()) Keyboard::GetChar();
                if (UserManager::GetUserCount() > 0) to_login();
                else { wiz_reset(); current_state = WIZ_PROFILE; s_wiz_in.t = 1.0f; wiz_slide(+1.0f); }
                Keyboard::FlushBuffers();
                clicked = false;
            }
        }

        // LOGIN input
        if (current_state == LOGIN || current_state == SHAKE){
            int user_count = UserManager::GetUserCount();
            if (g_active_user_idx >= user_count) g_active_user_idx = 0;
            if (user_count > 0) scpy(g_login_user, UserManager::users[g_active_user_idx].username, 32);
            while (Keyboard::HasChar()){
                char c = Keyboard::GetChar();
                if (c == '\t' || c == 27) continue;
                if (c == '\n' || c == '\r'){
                    g_popup_open = false;
                    current_state = VERIFY; g_verify_frames = 0;
                    break;
                }
                g_popup_open = false;   // typing goes to the password, the menu folds away
                int idx = -1;
                int r = edit_buf(g_login_pw, &g_login_pw_len, 64, c, &idx);
                if (r > 0){ trigger_pop(g_login_dot_pop, 64, idx); if (g_err_t > 400) g_err_t = 400; }
                else if (r < 0 && g_login_pw_len < 64) g_login_dot_pop[g_login_pw_len] = 0;
            }
            if (current_state != VERIFY){
                if (esc_pressed){
                    if (g_popup_open) g_popup_open = false;
                    else to_idle();
                }
                if ((left_pressed || right_pressed) && g_login_pw_len == 0 && user_count > 1){
                    g_active_user_idx = (g_active_user_idx + (right_pressed ? 1 : user_count - 1)) % user_count;
                    g_err_t = 0;
                }
                if (clicked){
                    if (g_popup_open){
                        bool hit = false;
                        for (int i = 0; i < g_hit.pop_n; i++)
                            if (point_in(mx, my, g_hit.pop_x, g_hit.pop_y + i * g_hit.pop_item_h, g_hit.pop_w, g_hit.pop_item_h)){
                                power_action(g_hit.pop_action[i]); hit = true; break;
                            }
                        if (!hit) g_popup_open = false;
                    }
                    else if (point_in(mx, my, g_hit.power_x, g_hit.power_y, g_hit.power_s, g_hit.power_s)) g_popup_open = true;
                    else if (point_in(mx, my, g_hit.lay_x, g_hit.power_y, g_hit.lay_w, g_hit.power_s)) toggle_layout();
                    else if (point_in(mx, my, g_hit.btn_x, g_hit.btn_y, g_hit.btn_w, g_hit.btn_h)){ current_state = VERIFY; g_verify_frames = 0; }
                    else {
                        for (int i = 0; i < user_count && i < UserManager::MAX_USERS; i++){
                            if (i == g_active_user_idx || g_hit.user_r[i] <= 0) continue;
                            int dx = mx - g_hit.user_x[i], dy = my - g_hit.user_y[i];
                            if (dx * dx + dy * dy <= g_hit.user_r[i] * g_hit.user_r[i]){
                                g_active_user_idx = i; clear_login_pw(); g_err_t = 0; break;
                            }
                        }
                    }
                }
                g_popup_hover = -1;
                if (g_popup_open)
                    for (int i = 0; i < g_hit.pop_n; i++)
                        if (point_in(mx, my, g_hit.pop_x, g_hit.pop_y + i * g_hit.pop_item_h, g_hit.pop_w, g_hit.pop_item_h)) g_popup_hover = i;
                // 45 s with nothing typed: back to the clock
                if (g_login_pw_len == 0 && !g_popup_open && now - g_last_input_ms > 45000) to_idle();
            }
        }
        else if (current_state == VERIFY){
            while (Keyboard::HasChar()) Keyboard::GetChar();   // typed during the check: dropped
        }

        // WIZARD input
        if (is_wizard()){
            if (enter_pressed) wizard_go_next();
            if (esc_pressed) wizard_go_back();
            while (is_wizard() && Keyboard::HasChar()){
                char c = Keyboard::GetChar();
                if (c == '\t'){
                    if (current_state == WIZ_PROFILE) g_reg.active_field = (g_reg.active_field + 1) % 2;
                    else if (current_state == WIZ_SECURITY) g_reg.active_field = (g_reg.active_field + 1) % 3;
                    continue;
                }
                if (c == '\n' || c == '\r' || c == 27){
                    // Already handled by IsKeyPressed above; drain the buffered echo so it
                    // doesn't get appended as a literal newline character.
                    continue;
                }
                if (current_state == WIZ_PROFILE){
                    if (g_reg.active_field == 0) edit_buf(g_reg.display_name, &g_reg.display_len, 48, c, nullptr);
                    else                          edit_buf(g_reg.username,     &g_reg.user_len,    32, c, nullptr);
                } else if (current_state == WIZ_SECURITY){
                    if (g_reg.active_field == 0){
                        int idx = -1;
                        int r = edit_buf(g_reg.password, &g_reg.pw_len, 64, c, &idx);
                        if (r > 0) trigger_pop(g_reg_pw_dot_pop, 64, idx);
                        else if (r < 0 && g_reg.pw_len < 64) g_reg_pw_dot_pop[g_reg.pw_len] = 0;
                    } else if (g_reg.active_field == 1){
                        int idx = -1;
                        int r = edit_buf(g_reg.confirm, &g_reg.cf_len, 64, c, &idx);
                        if (r > 0) trigger_pop(g_reg_cf_dot_pop, 64, idx);
                        else if (r < 0 && g_reg.cf_len < 64) g_reg_cf_dot_pop[g_reg.cf_len] = 0;
                    } else if (g_reg.active_field == 2){
                        if ((c >= '0' && c <= '9') && g_reg.pin_len < 8){
                            int idx = -1;
                            int r = edit_buf(g_reg.pin, &g_reg.pin_len, 16, c, &idx);
                            if (r > 0) trigger_pop(g_reg_pin_dot_pop, 16, idx);
                        } else if (c == '\b' || c == 127){
                            edit_buf(g_reg.pin, &g_reg.pin_len, 16, c, nullptr);
                            if (g_reg.pin_len < 16) g_reg_pin_dot_pop[g_reg.pin_len] = 0;
                        }
                    }
                }
            }
            if (clicked && is_wizard()){
                if (point_in(mx,my,g_wiz.next_x,g_wiz.next_y,g_wiz.next_w,g_wiz.next_h)){
                    wizard_go_next();
                }
                else if (g_wiz.back_w > 0 && current_state != WIZ_PROFILE && point_in(mx,my,g_wiz.back_x,g_wiz.back_y,g_wiz.back_w,g_wiz.back_h)){
                    wizard_go_back();
                }
                else if (current_state == WIZ_PROFILE){
                    int sz = g_wiz.avatar_box_size;
                    for (int i=0;i<8;i++) if (point_in(mx,my,g_wiz.avatar_box_x[i],g_wiz.avatar_box_y[i],sz,sz)) g_reg.avatar_id = AvatarArt::FIRST + i;
                    if (point_in(mx,my,g_wiz.display_x,g_wiz.display_y,g_wiz.display_w,g_wiz.display_h)) g_reg.active_field = 0;
                    if (point_in(mx,my,g_wiz.user_x,g_wiz.user_y,g_wiz.user_w,g_wiz.user_h)) g_reg.active_field = 1;
                }
                else if (current_state == WIZ_SECURITY){
                    if (point_in(mx,my,g_wiz.eye_x,g_wiz.eye_y,g_wiz.eye_w,g_wiz.eye_h)) g_show_password = !g_show_password;
                    else if (point_in(mx,my,g_wiz.pw_x,g_wiz.pw_y,g_wiz.pw_w,g_wiz.pw_h)) g_reg.active_field = 0;
                    else if (point_in(mx,my,g_wiz.cf_x,g_wiz.cf_y,g_wiz.cf_w,g_wiz.cf_h)) g_reg.active_field = 1;
                    else if (point_in(mx,my,g_wiz.pin_x,g_wiz.pin_y,g_wiz.pin_w,g_wiz.pin_h)) g_reg.active_field = 2;
                }
                else if (current_state == WIZ_PREFS){
                    int sz = g_wiz.accent_size;
                    for (int i=0;i<6;i++) if (point_in(mx,my,g_wiz.accent_x[i],g_wiz.accent_y[i],sz,sz)) g_reg.accent = ACCENTS[i];
                    for (int i=0;i<6;i++) if (point_in(mx,my,g_wiz.tz_x[i],g_wiz.tz_y[i],g_wiz.tz_w,g_wiz.tz_h)) g_reg.timezone_idx = i;
                    for (int i=0;i<5;i++) if (point_in(mx,my,g_wiz.lang_x[i],g_wiz.lang_y[i],g_wiz.lang_w,g_wiz.lang_h)) g_reg.language_idx = i;
                    if (point_in(mx,my,g_wiz.auto_x,g_wiz.auto_y,g_wiz.auto_w + (int)S(200.0f),g_wiz.auto_h)) g_reg.auto_login = !g_reg.auto_login;
                }
                else if (current_state == WIZ_SUMMARY){
                    if (point_in(mx,my,g_wiz.edit_x[0],g_wiz.edit_y[0],g_wiz.edit_w,g_wiz.edit_h)){ current_state = WIZ_PROFILE; wiz_slide(-1.0f); }
                    else if (point_in(mx,my,g_wiz.edit_x[1],g_wiz.edit_y[1],g_wiz.edit_w,g_wiz.edit_h)){ current_state = WIZ_SECURITY; wiz_slide(-1.0f); }
                    else if (point_in(mx,my,g_wiz.edit_x[2],g_wiz.edit_y[2],g_wiz.edit_w,g_wiz.edit_h)){ current_state = WIZ_PREFS; wiz_slide(-1.0f); }
                }
            }
        }

        // timers + springs
        bool pops = tick_pops((int)dtm);
        if (g_err_t > 0){ g_err_t -= (int)dtm; if (g_err_t < 0) g_err_t = 0; }
        if (current_state == SHAKE){
            g_shake_t -= (int)dtm;
            if (g_shake_t <= 0){ g_shake_t = 0; current_state = LOGIN; }
        }
        bool st_login = current_state == LOGIN || current_state == SHAKE || current_state == VERIFY || current_state == FADE_OUT;
        spring_go(s_lock, current_state == IDLE ? 1.0f : 0.0f, 0.55f, 1.0f, dt);
        spring_go(s_login, st_login ? 1.0f : 0.0f, 0.50f, 0.86f, dt);
        spring_go(s_blur, current_state == IDLE ? 1.0f : (is_wizard() ? 0.6f : 0.0f), 0.9f, 1.0f, dt);
        spring_go(s_user, (float)g_active_user_idx, 0.42f, 0.82f, dt);
        spring_go(s_wiz, 0.0f, 0.36f, 0.88f, dt);
        spring_go(s_wiz_in, is_wizard() || (current_state == FADE_OUT && s_wiz_in.x > 0.0f) ? 1.0f : 0.0f, 0.5f, 1.0f, dt);
        spring_go(s_popup, g_popup_open ? 1.0f : 0.0f, 0.22f, 0.9f, dt);
        spring_go(s_hover_btn, point_in(mx, my, g_hit.btn_x, g_hit.btn_y, g_hit.btn_w, g_hit.btn_h) ? 1.0f : 0.0f, 0.15f, 1.0f, dt);
        spring_go(s_hover_pw, point_in(mx, my, g_hit.pw_x, g_hit.pw_y, g_hit.pw_w, g_hit.pw_h) ? 1.0f : 0.0f, 0.15f, 1.0f, dt);
        spring_go(s_hover_sess, 0.0f, 0.15f, 1.0f, dt);
        spring_go(s_caps, caps ? 1.0f : 0.0f, 0.25f, 1.0f, dt);
        if (current_state == FADE_OUT){
            spring_go(s_exit, 1.0f, 0.50f, 1.0f, dt);
            if (!g_anim || s_exit.x >= 0.985f) g_running = false;
        }
        bool moving = spring_moving(s_lock) || spring_moving(s_login) || spring_moving(s_blur) ||
                      spring_moving(s_user) || spring_moving(s_wiz) || spring_moving(s_wiz_in) ||
                      spring_moving(s_popup) || spring_moving(s_hover_btn) || spring_moving(s_hover_pw) ||
                      spring_moving(s_caps) || spring_moving(s_exit);
        bool anim = moving || pops || g_shake_t > 0 || (g_err_t > 0 && g_err_t < 400) ||
                    current_state == VERIFY || BootAnim::Active() || current_state == FADE_OUT;
        if (refresh_clock(now)) force = true;

        // render: at the panel rate while anything moves, the
        // smoke alone at 30 fps, a still screen only on change
        bool smoke = !themed_lock && g_anim && g_cfg.bg_mode == LockFX::BG_SMOKE && g_cfg.smoke_speed > 0;
        bool breathe = !themed_lock && g_anim && current_state == IDLE && g_cfg.hint[0];
        uint32_t want_ms = anim || input ? frame_ms : ((smoke || breathe) ? 33u : 250u);
        if (force || input || now - last_frame >= want_ms){
            if (now - last_frame >= frame_ms || force){
                last_frame = now;
                force = false;
                int slices = 1;
                if (anim) { slices = (int)(hz / 30u); if (slices < 1) slices = 1; }
                if (smoke) LockFX::BgTick(now, clamp01(s_blur.x), slices);
                else LockFX::BgTick(now, clamp01(s_blur.x), 1);   // image / softness changes
                uint64_t ft0 = FramePacer::NowNs();
                compose_frame();
                Graphics::ClearDirtyRegions();
                Graphics::MarkDirty(0, 0, g_sw, g_sh);
                Mouse::DrawAt(mx, my);
                BootAnim::Composite();   // boot film tail over the lock screen
                if (HotSwap::PictureHeld() && !HotSwap::Going()) HotSwap::HoldPicture(false);
                Graphics::SwapBuffers();
                HotSwap::NoteDesktop();
                {
                    // frame cost (compose + present), logged every 4 s
                    uint64_t fus = (FramePacer::NowNs() - ft0) / 1000u;
                    static uint64_t s_sum = 0, s_max = 0, s_n = 0, s_t = 0;
                    s_sum += fus; s_n++; if (fus > s_max) s_max = fus;
                    if (!s_t) s_t = now;
                    if (now - s_t >= 4000){
                        SerialLogger::Log("[lock] frames "); SerialLogger::LogDec((int)s_n);
                        SerialLogger::Log(" avg "); SerialLogger::LogDec((int)(s_sum / s_n));
                        SerialLogger::Log(" us max "); SerialLogger::LogDec((int)s_max);
                        SerialLogger::Log(" us at "); SerialLogger::LogDec(g_sw); SerialLogger::Log("x"); SerialLogger::LogDec(g_sh);
                        SerialLogger::Log("\r\n");
                        s_sum = s_max = s_n = 0; s_t = now;
                    }
                }
                if (current_state == VERIFY) g_verify_frames++;
            }
        }

        // the check runs after the spinner frame is on screen: pbkdf2 takes a
        // moment and the screen must not look frozen while it does.
        if (current_state == VERIFY && g_verify_frames >= 1){
            if (!try_login()) force = true;
            last = Timer::GetRealMs64();   // the hash time is not animation time
        }

        // yield so the input process gets cpu; a still lock screen sleeps between looks.
        if (Scheduler::IsPreemptiveKernelSchedulerActive() && !anim && !force) Scheduler::SleepMs(5);
        else Scheduler::YieldNow();
    }

    if (key_sub){
        InputManager::Unsubscribe(key_sub);
        InputManager::SetFocus(prev_focus);
    }

    // scrub plaintext credentials from RAM before returning
    for (int i = 0; i < 64; i++){ g_login_pw[i] = 0; g_reg.password[i] = 0; g_reg.confirm[i] = 0; }
    for (int i = 0; i < 16; i++) g_reg.pin[i] = 0;
    g_login_pw_len = 0; g_reg.pw_len = 0; g_reg.cf_len = 0; g_reg.pin_len = 0;
    free_avatars();

    // the desktop rises out of this background in the gui loop
    if (g_anim && LockFX::BgPixels()) {
        g_entry_armed = true;
        g_entry_started = false;
    } else {
        LockFX::BgFree();
    }
    SerialLogger::Log("[lock] signed in\r\n");
    if (g_layout_was[0]){ UIConfig::Set("kbd.layout", g_layout_was, false); g_layout_was[0] = 0; }
    g_up = false;

    UserManager::PersistToDisk();
}

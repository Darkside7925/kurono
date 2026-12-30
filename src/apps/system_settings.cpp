//  kurono os - settings shell: window, sidebar with search, page header, smooth
//  scrolling content pane with spring page transitions, keyboard navigation,
//  module registry + dispatch, and boot-time restore of persisted settings. the
//  controls themselves live in settings_kit.cpp.
#include "../ui/theme_wall.h"   // a picked wallpaper outlives a restart
#include "system_settings.h"
#include "../kui/kui.h"
#include "../kui/field_clip.h"
#include "settings_kit.h"
#include "settings_avatar.h"
#include "../system/user_mgmt.h"
#include "../system/kbackup.h"   // kurono.backup=0 hides the Backup page
#include "../ui/window_manager.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"
#include "../drivers/keyboard.h"
#include "../drivers/mouse.h"
#include "../drivers/audio.h"
#include "../system/audio_devices.h"
#include "../drivers/audio_mixer.h"
#include "../ui/font.h"
#include "../ui/desktop.h"
#include "../hal/cpufreq.h"
#include "../system/ui_config.h"
#if defined(KUI_BACKEND_WAYLAND)
#include <sys/syscall.h>
#include <unistd.h>
#include <stdio.h>
#include "../kui/ring3/kui_r3_settings.h"
namespace kui { void FeelPage(const char* page); void FeelPart(int slot, const char* name, uint32_t us); void FeelMoving(bool on); }
extern "C" uint64_t kui_r3_frame_us();
#include "../kui/kui_finger.h"
#include "../kui/ring3/kui_rec.h"
static kui::Finger s_finger;   // two fingers on the pad
#else
#include "../system/kos.h"
#endif
#include "../system/logging.h"
#include "../virt/vm_host.h"
#include "../kernel/taskmem.h"   // kurono.taskmem=1 app scopes
#if !defined(KUI_BACKEND_WAYLAND)
#include "../system/search_index.h"   // page keywords for universal search
#include "../ui/search_panel.h"
#endif
#if !defined(KUI_BACKEND_WAYLAND)
#include "../kui/kui_kernel.h"   // ring-3 routing behind kurono.r3apps
#include "../fs/kvfs.h"          // the page handoff file
#endif

using namespace SKit;

// module registry
// each module defines `extern const SettingsModule g_<x>_module` in its own
// .cpp; the shell lists pointers here in sidebar order, kMeta says the rest.
extern const SettingsModule g_display_module;
extern const SettingsModule g_about_module;
extern const SettingsModule g_audio_module;
extern const SettingsModule g_personalize_module;
extern const SettingsModule g_network_module;
extern const SettingsModule g_power_module;
extern const SettingsModule g_storage_module;
extern const SettingsModule g_backup_module;
extern const SettingsModule g_devices_module;
extern const SettingsModule g_bluetooth_module;
extern const SettingsModule g_a11y_module;
extern const SettingsModule g_security_module;
extern const SettingsModule g_privacy_module;   // camera master switch
extern const SettingsModule g_system_module;
#include "../system/print_service.h"
extern const SettingsModule g_printers_module;
extern const SettingsModule g_apps_module;
extern const SettingsModule g_linux_module;
extern const SettingsModule g_language_module;
extern const SettingsModule g_shortcuts_module;
extern const SettingsModule g_notifications_module;
extern const SettingsModule g_search_module;
extern const SettingsModule g_multitasking_module;
extern const SettingsModule g_touchpad_module;

static const SettingsModule* g_modules[] = {
    &g_network_module,
    &g_bluetooth_module,
    &g_display_module,
    &g_audio_module,
    &g_touchpad_module,
    &g_shortcuts_module,
    &g_printers_module,
    &g_personalize_module,
    &g_multitasking_module,
    &g_notifications_module,
    &g_search_module,
    &g_security_module,
    &g_privacy_module,
    &g_a11y_module,
    &g_language_module,
    &g_power_module,
    &g_storage_module,
    &g_backup_module,
    &g_apps_module,
    &g_linux_module,
    &g_system_module,
    &g_devices_module,
    &g_about_module,
};
static const int g_module_count = (int)(sizeof(g_modules) / sizeof(g_modules[0]));
// per-module arrays (scroll, hit, sidebar layout), with room for more pages than there are now.
static const int SB_MODS = 32;
static_assert(sizeof(g_modules) / sizeof(g_modules[0]) <= SB_MODS, "raise SB_MODS");

static int s_eq(const char* a, const char* b){
    if(!a || !b) return 0;
    while(*a && *a == *b){ a++; b++; }
    return *a == 0 && *b == 0;
}

// what the sidebar knows about a page, in the order of g_modules: its glyph, its group (a gap stands between two), the
// page it belongs under (shown there and in search results only), and the words search finds it by.
struct ModMeta { const char* id; int icon; int group; const char* parent; const char* keywords; };
static const ModMeta kMeta[] = {
    { "network",     IC_NETWORK,    0, nullptr, "wifi wi-fi wireless ethernet internet ip address dns gateway router mac" },
    { "bluetooth",   IC_BLUETOOTH,  0, nullptr, "bluetooth bt adapter dongle keyboard mouse headphones pair connect scan forget battery" },
    { "display",     IC_DISPLAY,    1, nullptr, "screen monitor displays resolution refresh rate hz brightness vsync scale size night light arrange mirror" },
    { "audio",       IC_SOUND,      1, nullptr, "sound volume speaker output mute audio test microphone headphones" },
    { "touchpad",    IC_TOUCHPAD,   1, nullptr, "touchpad trackpad pad pointer speed tap click scroll natural direction gestures swipe palm typing mouse" },
    { "shortcuts",   IC_KEYBOARD,   1, nullptr, "keyboard layout qwerty azerty qwertz shortcuts keys hotkeys super alt tab clipboard screenshot print screen snap maximize fullscreen" },
    { "printers",    IC_PRINTER,    1, nullptr, "printer printers print paper ipp scan pdf" },
    { "personalize", IC_APPEARANCE, 2, nullptr, "appearance theme dark light mode accent colour color wallpaper background desktop icons animations shadows style dock taskbar interface" },
    { "multitasking", IC_WINDOWS,   2, nullptr, "desktop multitasking workspaces workspace virtual desktops overview alt tab switcher windows super ctrl animation spaces" },
    { "notifications", IC_BELL,     2, nullptr, "notifications notification alerts toasts history do not disturb dnd quiet hours focus errors silence mute on-screen indicators" },
    { "search",      IC_SEARCH,     2, nullptr, "search find finder spotlight launcher super space index files recent searches exclude folders calculator" },
    { "security",    IC_USER,      -1, nullptr, "account user users picture photo avatar name password sign in login administrator" },
    { "privacy",     IC_SHIELD,     3, nullptr, "privacy security camera webcam microphone permissions approval ksa administrator" },
    { "a11y",        IC_A11Y,       3, nullptr, "accessibility contrast reduce motion sticky slow bounce keys color filter screen reader magnifier zoom lens" },
    { "language",    IC_GLOBE,      3, nullptr, "language region clock time date zone 24 hour format week automatic sync" },
    { "power",       IC_POWER,      4, nullptr, "battery energy cpu performance balanced power saver charge history low critical sleep screen off lid button" },
    { "storage",     IC_STORAGE,    4, nullptr, "disk disks drive drives memory ram space nvme sata files persistence" },
    { "backup",      IC_STORAGE,    4, "storage", "backup back up restore recover copy disk usb stick kbackup archive save files kurono" },
    { "apps",        IC_BAG,        4, nullptr, "apps applications packages kpkg install uninstall remove update updates repository software store firefox git curl" },
    { "linux",       IC_LINUX,      4, nullptr, "linux alpine debian virtual machine vm guest distro distribution terminal apk start stop restart subsystem programs graphics" },
    { "system",      IC_SYSTEM,     4, nullptr, "system software update updates version recovery restart memory compression kmemx" },
    { "devices",     IC_DEVICES,    4, "about", "hardware device manager usb gpu graphics pci drivers experimental" },
    { "about",       IC_ABOUT,      4, nullptr, "about version info hardware cpu processor kernel hostname computer name" },
};
static_assert(sizeof(kMeta) / sizeof(kMeta[0]) == sizeof(g_modules) / sizeof(g_modules[0]), "one line of meta per page");
static const ModMeta* meta_for(const SettingsModule* m){
    for(unsigned i = 0; i < sizeof(kMeta) / sizeof(kMeta[0]); i++) if(s_eq(kMeta[i].id, m->id)) return &kMeta[i];
    return nullptr;
}

// layout constants
static const int SB_W_FULL   = 232;
static const int SB_W_COMPACT= 60;
static const int SB_WHO_Y    = 12, SB_WHO_H = 56;    // the person
static const int SB_FIND_Y   = 78, SB_FIND_H = 32;   // the search field
static const int SB_TOP      = 122;                  // first page below it
static const int SB_ITEM     = 30;
static const int SB_FOUND    = 46;                   // a search result with the row that was found
static const int SB_GAP      = 12;
static const int HEADER_H    = 78;
static const int COL_MAX     = 860;    // wider windows give the sheet a little more, see render_page

// shell state (constant-initialised statics, ctor-free)
static int   s_win_id = -1;
static int   s_selected = 0;
static int   s_scroll_t[SB_MODS];          // scroll target per module
static float s_scroll_v = 0;          // the drawn scroll offset of the active page
static int   s_content_h = 0, s_view_h = 0;
static int   s_focus_count = 0;
static bool  s_scroll_to_focus = false;
static bool  s_scroll_to_hit = false;
static bool  s_focus_hit = false;    // enter in the search: the focus goes to the row that was found
static uint32_t s_scroll_ms = 0;
static bool  s_bar_drag = false;
static int   s_bar_grab = 0;
static int   s_hover_item = -1;       // a page, -1 nothing, -2 the person
// where the keyboard is when it is not on a control of the page
enum { Z_NONE = 0, Z_WHO, Z_FIND, Z_NAV, Z_PAGE };
static int   s_zone = Z_NONE;
// the sidebar holds more pages than a 680 px window shows: the last six could not be clicked. it
// scrolls with the wheel and keeps the open page in sight.
static int   s_sb_off = 0, s_sb_max = 0, s_sb_sel = -1;
static bool  s_down = false;
static int   s_lmx = -1, s_lmy = -1;  // pointer, content-local
static bool  s_ptr_in_pop = false;

// search
static char  s_query[40];
static bool  s_search_focus = false;
static uint32_t s_open_ms = 0;      // when the page was asked for, for the [sett] open line
static bool  s_open_pending = false;
static uint32_t s_search_ms = 0;
static bool  s_hit[SB_MODS];
static bool  s_any_hit = true;
static char  s_hit_row[SB_MODS][44];  // the row on the page that was found

// geometry of the last frame (screen coords) for the input passes
struct Geo { int cx, cy, cw, ch, sb_w, bx, bw, view_y, view_h, col_x, col_w; };
static Geo s_geo;

// raw key queue fed from the input manager (another kernel proc)
static volatile int s_kq[32];
static volatile uint32_t s_kq_head = 0, s_kq_tail = 0;

//  [setst] and the scroll glide
extern "C" uint64_t kui_r3_now_us();
static uint64_t now_us(){
#if defined(KUI_BACKEND_WAYLAND)
    return kui_r3_now_us();   // the system clock has only whole ms, and the call was a real syscall
#else
    return Timer::GetRealMs64() * 1000u;
#endif
}
static int flag_value(const char* name, const char* info_key, int def){
#if defined(KUI_BACKEND_WAYLAND)
    (void)name;
    return SettingsBridge::InfoInt(info_key, def);
#else
    (void)info_key;
    const char* c = Kos::Cmdline();
    for(int i = 0; c[i]; i++){
        int k = 0; while(name[k] && c[i + k] == name[k]) k++;
        if(!name[k] && c[i + k] == '=') return c[i + k + 1] - '0';
    }
    return def;
#endif
}

// critically damped pull toward the wheel target, solved exactly for the real
// frame time. 20 needed 79 ms for half a notch and 190 for nine tenths of it;
// 45: 37 and 87.
static const float GLIDE_W = 45.0f;
static float    s_pos[SB_MODS], s_vel[SB_MODS];
static bool     s_moving[SB_MODS];
static uint64_t s_glide_us = 0;      // the last real time seen
static float    s_period_us = 4167.0f;
static uint64_t s_frame_us = 0;      // the time this frame is drawn for
// rows under a resting pointer keep the highlight they had while the page moves, and it moves with them
static int  s_hold_mx = -1, s_hold_my = -1, s_hold_oy = 0;
static bool s_hold_ok = false;
static float exp_neg(float x){
    float y = 1.0f + x / 256.0f;
    for(int i = 0; i < 8; i++) y *= y;
    return 1.0f / y;
}
static float glide(int m, float tg, float maxsc, bool reduced){
#if defined(KUI_BACKEND_WAYLAND)
    // counted in whole refreshes of the screen: every step is as long as the time the picture stays up
    uint64_t now = s_frame_us;
#else
    uint64_t now = now_us();
#endif
    if(reduced){ s_pos[m] = tg; s_vel[m] = 0; s_moving[m] = false; return tg; }
    if(!s_moving[m]){
        if(s_pos[m] == tg) return tg;
        s_moving[m] = true; s_glide_us = now - 4167u;   // one frame at 240 hz
    }
    // the clock here reads in whole ms, so at 240 hz a 4.17 ms frame reads as 4 or 5: a step close to the
    // running average counts as one average frame. a longer or shorter wait moves by what really passed.
    float real = (float)(now - s_glide_us);
    s_glide_us = now;
    float step = real;
    if(real > 500.0f && real < 40000.0f){
        float off = real - s_period_us;
        if(off <= 1500.0f && off >= -1500.0f){ s_period_us += off * 0.125f; step = s_period_us; }
        else s_period_us += off * 0.125f;
    }
    float dt = step * 1e-6f;
    if(dt > 0.05f) dt = 0.05f;
    float d = s_pos[m] - tg, b = s_vel[m] + GLIDE_W * d, e = exp_neg(GLIDE_W * dt);
    float nd = (d + b * dt) * e;
    s_vel[m] = (s_vel[m] - GLIDE_W * b * dt) * e;
    // it never runs past where it is going
    if((d > 0 && nd < 0) || (d < 0 && nd > 0)){ nd = 0; s_vel[m] = 0; }
    s_pos[m] = tg + nd;
    if(s_pos[m] < 0){ s_pos[m] = 0; s_vel[m] = 0; }
    if(s_pos[m] > maxsc){ s_pos[m] = maxsc; s_vel[m] = 0; }
    float err = s_pos[m] - tg;
    if(err < 0.4f && err > -0.4f && s_vel[m] < 8.0f && s_vel[m] > -8.0f){ s_pos[m] = tg; s_vel[m] = 0; s_moving[m] = false; }
    return s_pos[m];
}

// [setst]: per scroll burst, how long frames took and how even they came (kurono.settings.stats=1)
struct Hist {
    uint32_t n, max; uint64_t sum; uint16_t b[1001];   // 100 us buckets
    void add(uint32_t us){ n++; sum += us; if(us > max) max = us; uint32_t i = us / 100u; if(i > 1000u) i = 1000u; if(b[i] < 65535) b[i]++; }
    uint32_t p99() const { uint32_t want = n - n / 100u, c = 0; for(int i = 0; i <= 1000; i++){ c += b[i]; if(c >= want) return (uint32_t)(i + 1) * 100u; } return max; }
    void clear(){ n = max = 0; sum = 0; for(int i = 0; i <= 1000; i++) b[i] = 0; }
};
static Hist h_frame, h_layout, h_draw, h_gap, h_refresh;
static int      s_stats = 0;
static uint64_t s_prev_frame_us = 0, s_burst_us = 0;
static float    s_prev_off = 0;
static Hist     h_step;       // pixels moved per frame, in 1/100 px
static uint32_t s_lay_us = 0, s_drw_us = 0;
static bool     s_scrolling = false;

static void stat_line(const char* name, const Hist& h){
#if defined(KUI_BACKEND_WAYLAND)
    fprintf(stderr, "[setst] %s n=%u avg_us=%u p99_us=%u max_us=%u\n", name, h.n, h.n ? (unsigned)(h.sum / h.n) : 0, h.n ? h.p99() : 0, h.max);
#else
    (void)name; (void)h;
#endif
}

namespace SettingsStat {
bool Scrolling(){ return s_scrolling; }
void Refresh(uint32_t us){ h_refresh.add(us); }
void Tick(){
    if(s_stats < 1 || !h_frame.n) return;
    if(now_us() - s_burst_us < 800000u) return;
#if defined(KUI_BACKEND_WAYLAND)
    fprintf(stderr, "[setst] burst page=%d fresh=%d replay=%d smooth=%d\n", s_selected, C.fresh, C.replay, C.smooth ? 1 : 0);
#endif
    stat_line("frame", h_frame); stat_line("layout", h_layout); stat_line("draw", h_draw);
    stat_line("gap", h_gap); stat_line("step_centipx", h_step); stat_line("refresh", h_refresh);
    h_frame.clear(); h_layout.clear(); h_draw.clear(); h_gap.clear(); h_refresh.clear(); h_step.clear();
    C.fresh = C.replay = 0;
}
}

static bool anim_on(){
    return UIConfig::Bool("compositor.window_animations", true) &&
           !UIConfig::Bool("compositor.reduced_motion", false);
}
static uint32_t scroll_id(int page){ return 0x5C011000u + (uint32_t)page; }

// search
static void run_search(){
    s_any_hit = false;
    s_scroll_to_hit = s_query[0] != 0;
    for(int i = 0; i < g_module_count; i++){
        const SettingsModule* m = g_modules[i];
        bool hit = !s_query[0] || Match(m->title, s_query);
        s_hit_row[i][0] = 0;
        const ModMeta* mm = meta_for(m);
        if(!hit && mm) hit = Match(mm->keywords, s_query);
        if(s_query[0] && m->build){
            int saved_page = C.page;
            const char* sq = C.query;
            C.page = i; C.query = s_query; C.hit_label = nullptr;
            C.col_x = 0; C.col_w = 800; C.origin_y = 0; C.view_y = 0; C.view_h = 0;
            C.pointer_ok = false;
            BeginPass(P_SEARCH);
            m->build();
            EndPass();
            if(C.search_hit) hit = true;
            if(C.hit_label && !Match(m->title, s_query)) SettingsUI::StrCpy(s_hit_row[i], C.hit_label, 44);
            C.page = saved_page; C.query = sq;
        }
        if(s_eq(m->id, "backup") && !KBackup::Enabled()) hit = false;   // kurono.backup=0: no page, no search hit
        s_hit[i] = hit;
        if(hit) s_any_hit = true;
    }
    s_sb_sel = -1;
}

// page switching
static void finger_stop();
static void show_module(int idx){
    if(idx < 0 || idx >= g_module_count) return;
    finger_stop();
    int old = s_selected;
    s_selected = idx;
    C.dir = idx >= old ? 1 : -1;
    C.page = idx;
    C.page_ms = Timer::GetRealMs();
    s_hold_ok = false;
    s_open_ms = (uint32_t)Timer::GetRealMs(); s_open_pending = true;   // [sett] page open time
    C.focus = -1;
    C.active = 0;
    C.edit_id = 0; C.edit_next = false;
    s_zone = Z_NONE;
    ClosePopover();
    s_bar_drag = false;
    const SettingsModule* m = g_modules[idx];
    if(m->on_show) m->on_show();
    Graphics::MarkUIDirty();
}

static int module_index(const char* id){
    for(int i = 0; i < g_module_count; i++) if(s_eq(g_modules[i]->id, id)) return i;
    return -1;
}

// event passes against the last frame's geometry
static void setup_ctx_from_geo(){
    C.col_x = s_geo.col_x; C.col_w = s_geo.col_w;
    C.view_x = s_geo.bx; C.view_y = s_geo.view_y; C.view_w = s_geo.bw; C.view_h = s_geo.view_h;
    C.origin_y = s_geo.view_y - (int)(s_scroll_v + 0.5f);
    C.page = s_selected;
    C.query = s_query[0] ? s_query : nullptr;
}

static bool event_pass(Ev ev, int sx, int sy, int key){
    const SettingsModule* m = g_modules[s_selected];
    if(!m->build) return false;
    setup_ctx_from_geo();
    C.ev = ev; C.ev_x = sx; C.ev_y = sy; C.ev_key = key;
    C.pointer_ok = false;
    BeginPass(P_EVENT);
    m->build();
    EndPass();
    bool changed = C.changed;
    C.ev = EV_NONE;
    if(C.goto_id[0]){
        int gi = module_index(C.goto_id);
        C.goto_id[0] = 0;
        if(gi >= 0) show_module(gi);
    }
    Graphics::MarkUIDirty();
    return changed || C.consumed;
}

static void clamp_scroll_target(){
    int maxsc = s_content_h - s_view_h;
    if(maxsc < 0) maxsc = 0;
    int& t = s_scroll_t[s_selected & 31];
    if(t < 0) t = 0;
    if(t > maxsc) t = maxsc;
}

//  the sidebar
static uint32_t s_who_hash = 0;
static int nav_index(){                      // the line that is marked: a page shown under another marks that one
    const ModMeta* mm = meta_for(g_modules[s_selected]);
    if(mm && mm->parent && !s_query[0]){ int p = module_index(mm->parent); if(p >= 0) return p; }
    return s_selected;
}
static bool nav_has(int i){
    if(!s_hit[i]) return false;
    if(s_query[0]) return true;
    return kMeta[i].group >= 0 && !kMeta[i].parent;
}
static int nav_h(int i){ return s_query[0] && s_hit_row[i][0] ? SB_FOUND : SB_ITEM; }
static int nav_top(){ return s_geo.sb_w < SB_W_FULL ? 66 : SB_TOP; }
// one walk over the lines, for drawing, for the pointer and for the keys
template <typename F> static int nav_walk(F f){
    int y = 0, last = -1;
    for(int i = 0; i < g_module_count; i++){
        if(!nav_has(i)) continue;
        if(last >= 0 && !s_query[0] && kMeta[i].group != kMeta[last].group) y += SB_GAP;
        int h = nav_h(i);
        f(i, y, h);
        y += h; last = i;
    }
    return y;
}

static void nav_mark(int x, int w, float top, float h, uint32_t line){
    const SettingsUI::Theme& t = SettingsUI::T();
    const int y = (int)(top + 0.5f), hh = (int)(h + 0.5f);
    using namespace SettingsUI;
    switch(L().mark){
    case 1: FillRound(x, y + 4, 3, hh - 8, 1, t.focus); break;
    case 2: FillRound(x + 13, y + 4, w - 26, hh - 1, 3, t.text); FillRound(x + 10, y + 1, w - 26, hh - 2, 3, t.accent); break;
    case 3: Disc((float)x + 14.0f, (float)y + (float)hh * 0.5f, 3.6f, t.focus); break;
    case 4: FillRound(x + 34, y + 1, w - 46, hh - 2, 4, line); break;
    case 5: FillRound(x + 10, y, w - 20, hh, hh / 2, t.text); FillRound(x + 12, y + 2, w - 24, hh - 4, hh / 2 - 2, t.press); break;
    case 6: FillRound(x + 20, y + hh - 2, w - 40, 2, 0, t.focus);
            for(int i = 0; i <= 8; i++) FillRound(x + 20 + i * (w - 41) / 8, y + hh - 6, 1, 4, 0, t.focus, 150);
            break;
    default: FillRound(x + 10, y, w - 20, hh, 8, Mix(t.sidebar, t.text, t.dark ? 28 : 22)); break;
    }
}
static uint32_t line_colour(int group){
    const kui::Theme& kt = kui::CurrentTheme();
    static const uint32_t c[5] = { 0xFF0957C3, 0xFFC9241D, 0xFF007A4D, 0xFF6B2FA0, 0xFF00717A };
    (void)kt;
    return c[(group < 0 ? 0 : group) % 5];
}

static void draw_who(int x, int y, int w){
    using namespace SettingsUI;
    const Theme& t = T();
    const bool compact = w < SB_W_FULL, sel = s_eq(g_modules[s_selected]->id, "security") && !s_query[0];
    const int me = UserManager::GetCurrentUserIndex();
    float hv = Spring(0x3A0E0001u, s_hover_item == -2 || sel ? 1.0f : 0.0f, 0);
    if(hv > 0.01f) FillRound(x + 10, y + SB_WHO_Y - 2, w - 20, compact ? 44 : SB_WHO_H, L().r > 10 ? 14 : L().r, Mix(t.sidebar, t.text, sel ? (t.dark ? 28 : 22) : 14), (int)(hv * 255.0f));
    const int s = compact ? 32 : 40;
    UserPic::Draw(me, x + (compact ? 14 : 18), y + SB_WHO_Y + (compact ? 4 : 6), s);
    if(s_zone == Z_WHO && C.focus_visible) StrokeRound(x + 9, y + SB_WHO_Y - 3, w - 18, compact ? 46 : SB_WHO_H + 2, L().r, t.focus);
    if(compact) return;
    const char* nm = UserManager::GetCurrentDisplayName();
    if(!nm || !nm[0]) nm = "Guest";
    const bool admin = me >= 0 && me < UserManager::MAX_USERS && UserManager::users[me].is_admin;
    TextFit(x + 70, y + SB_WHO_Y + 8, 15.0f, nm, t.text, w - 88, true);
    TextFit(x + 70, y + SB_WHO_Y + 28, 12.5f, me < 0 ? "Not signed in" : (admin ? "Administrator" : "Standard user"), t.text2, w - 88);
}

static void draw_sidebar(int x, int y, int sb_w, int h){
    const SettingsUI::Theme& t = SettingsUI::T();
    const bool compact = sb_w < SB_W_FULL;
    const Look& look = L();
    C.alpha = 255; C.under = t.sidebar;
    SettingsUI::FillRound(x, y, sb_w, h, 0, t.sidebar);
    if(look.ctl == 1 || look.ctl == 3 || look.ctl == 4) SettingsUI::FillRound(x + sb_w - 2, y, 2, h, 0, t.text);
    else if(look.rule != 0) SettingsUI::FillRound(x + sb_w - 1, y, 1, h, 0, t.sep);
    PushClip(x, y, sb_w - 1, h);
    draw_who(x, y, sb_w);

    if(!compact){
        const int fx = x + 14, fy = y + SB_FIND_Y, fw = sb_w - 28, fh = SB_FIND_H, r = look.r < 16 ? look.r : 16;
        float f = SettingsUI::Spring(0x5EA2C001u, s_search_focus ? 1.0f : 0.0f, 0);
        if(f > 1) f = 1;
        bool hov = s_lmx >= 14 && s_lmx < 14 + fw && s_lmy >= SB_FIND_Y && s_lmy < SB_FIND_Y + fh;
        float hv = SettingsUI::Spring(0x5EA2C002u, hov ? 1.0f : 0.0f, 0);
        uint32_t bg = SettingsUI::Mix(SettingsUI::Mix(t.sidebar, t.text, t.dark ? 18 : 14), t.bg, (int)(f * 255.0f));
        bg = SettingsUI::Mix(bg, t.text, (int)(hv * 10.0f));
        SettingsUI::FillRound(fx, fy, fw, fh, r, bg);
        const bool inked = look.ctl == 1 || look.ctl == 3 || look.ctl == 4;
        if(inked || look.ctl == 2 || look.ctl == 5) SettingsUI::StrokeRound(fx, fy, fw, fh, r, inked ? t.text : t.text2, inked ? 255 : 120);
        if(inked) SettingsUI::StrokeRound(fx + 1, fy + 1, fw - 2, fh - 2, r > 1 ? r - 1 : 0, t.text);
        if(f > 0.02f){ SettingsUI::StrokeRound(fx, fy, fw, fh, r, t.focus, (int)(f * 255)); SettingsUI::StrokeRound(fx + 1, fy + 1, fw - 2, fh - 2, r > 1 ? r - 1 : 0, t.focus, (int)(f * 255)); }
        SettingsUI::Icon(IC_SEARCH, fx + 9, fy + 8, 16, t.text2);
        C.under = bg;
        PushClip(fx + 30, fy, fw - 58, fh);
        if(s_query[0]) SettingsUI::Text(fx + 33, fy + 7, 14.0f, s_query, t.text);
        else SettingsUI::Text(fx + 33, fy + 7, 14.0f, "Search settings", t.text2);
        if(s_search_focus){
            uint32_t el = C.now - s_search_ms;
            bool on = el > 10000u || ((el / 530u) % 2u) == 0;
            if(el <= 10000u) Graphics::RequestFrameAt(C.now + 530u - (el % 530u));
            int tw = s_query[0] ? SettingsUI::TextWidth(14.0f, s_query) : 0;
            if(on) SettingsUI::FillRound(fx + 34 + tw, fy + 8, 2, 17, 1, t.accent);
        }
        PopClip();
        if(s_query[0]) SettingsUI::Icon(IC_CLEAR, fx + fw - 25, fy + 8, 16, t.text2);
        C.under = t.sidebar;
    }

    const int base = y + nav_top(), view_h = y + h - base;
    const int marked = nav_index();
    int sel_y = -1, sel_h = SB_ITEM, sel_group = 0;
    const int total = nav_walk([&](int i, int iy, int ih){ if(i == marked){ sel_y = iy; sel_h = ih; sel_group = kMeta[i].group; } });
    s_sb_max = total + 14 - view_h;
    if(s_sb_max < 0) s_sb_max = 0;
    if(s_sb_sel != marked){
        s_sb_sel = marked;
        if(sel_y >= 0){
            if(sel_y < s_sb_off + 8) s_sb_off = sel_y - 8;
            if(sel_y + sel_h + 26 > s_sb_off + view_h) s_sb_off = sel_y + sel_h + 26 - view_h;
        }
    }
    if(s_sb_off > s_sb_max) s_sb_off = s_sb_max;
    if(s_sb_off < 0) s_sb_off = 0;
    PushClip(x, base - 2, sb_w - 1, view_h + 2);
#if defined(KUI_BACKEND_WAYLAND)
    kui::rec::Layer(2, x, base - 2, sb_w - 2, view_h + 2, base - s_sb_off);
#endif
    const int top = base - s_sb_off;
    if(look.mark == 4 && !compact){             // the route: one line, a colour for each stretch
        int last = -1, ly = 0;
        nav_walk([&](int i, int iy, int ih){
            if(last >= 0) SettingsUI::FillRound(x + 19, ly, 5, top + iy + ih / 2 - ly, 0, line_colour(kMeta[i].group));
            last = i; ly = top + iy + ih / 2;
        });
    }
    // the mark: two springs, its ends, so it stretches toward where it is going
    if(sel_y >= 0){
        static float s_top = -1, s_bot = -1;
        const float ta = (float)sel_y, tb = (float)(sel_y + sel_h);
        bool down = ta > s_top + 0.5f, up = ta < s_top - 0.5f;
        s_top = SettingsUI::Spring(0x5E1E0001u, ta, up ? 0 : 3);
        s_bot = SettingsUI::Spring(0x5E1E0002u, tb, down ? 0 : 3);
        float a = s_top, b = s_bot;
        if(look.mark == 3){ a = ta + (s_top - ta); b = a + (float)sel_h; }
        if(b - a < SB_ITEM * 0.6f) b = a + SB_ITEM * 0.6f;
        const bool on_who = s_eq(g_modules[s_selected]->id, "security") && !s_query[0];
        if(!on_who) nav_mark(x, sb_w, (float)top + a, b - a, line_colour(sel_group));
    }
    nav_walk([&](int i, int iy, int ih){
        const int yy = top + iy;
        const bool sel = i == marked;
        const bool hov = i == s_hover_item && !sel;
        float hv = SettingsUI::Spring(0x40E71000u + (uint32_t)i, hov ? 1.0f : 0.0f, 0);
        float sv = SettingsUI::Spring(0x5E1E1000u + (uint32_t)i, sel ? 1.0f : 0.0f, 0);
        if(sv > 1) sv = 1;
        if(yy + ih < base - 4 || yy > y + h) return;
        if(hv > 0.01f && look.mark != 4) SettingsUI::FillRound(x + 10, yy, sb_w - 20, ih, look.r > 10 ? ih / 2 : look.r, SettingsUI::Mix(t.sidebar, t.text, 14), (int)(hv * 255.0f));
        uint32_t ink = SettingsUI::Mix(t.text, look.mark == 2 ? t.on_accent : t.text, (int)(sv * 255.0f));
        uint32_t ic = SettingsUI::Mix(t.text2, look.mark == 2 ? t.on_accent : t.text, (int)(sv * 255.0f));
        C.under = sel && look.mark == 0 ? SettingsUI::Mix(t.sidebar, t.text, t.dark ? 28 : 22) : t.sidebar;
        const int ix = compact ? x + (sb_w - 18) / 2 : x + 22, tx = x + (look.mark == 4 ? 42 : 51);
        if(look.mark == 4 && !compact){          // stations instead of glyphs
            ink = SettingsUI::Mix(t.text, 0xFFFFFFFFu, (int)(sv * 255.0f));
            const float cy = (float)yy + (float)ih * 0.5f;
            SettingsUI::Disc((float)x + 21.5f, cy, 6.5f + sv * 1.5f + hv, t.text);
            SettingsUI::Disc((float)x + 21.5f, cy, 3.8f + sv * 1.0f + hv, t.bg);
        } else SettingsUI::Icon(kMeta[i].icon, ix, yy + (SB_ITEM - 18) / 2 - 1, 18, ic);
        if(!compact){
            TextFit(tx, yy + 6, 14.0f, g_modules[i]->title, ink, sb_w - (tx - x) - 20, sel && look.mark != 3);
            if(ih == SB_FOUND) TextFit(tx, yy + 25, 12.0f, s_hit_row[i], look.mark == 2 && sel ? ink : t.text2, sb_w - (tx - x) - 20);
        }
        if(sel && s_zone == Z_NAV && C.focus_visible) SettingsUI::StrokeRound(x + 9, yy, sb_w - 18, ih, look.r > 10 ? ih / 2 : look.r, t.focus);
        C.under = t.sidebar;
    });
#if defined(KUI_BACKEND_WAYLAND)
    kui::rec::LayerEnd();
#endif
    // more below: the last lines sink into the edge
    if(s_sb_max > 0 && s_sb_off < s_sb_max)
        for(int i = 0; i < 22; i++) SettingsUI::FillRound(x, y + h - 22 + i, sb_w - 2, 1, 0, t.sidebar, 10 + i * 11);
    if(s_sb_off > 0)
        for(int i = 0; i < 14; i++) SettingsUI::FillRound(x, base - 2 + i, sb_w - 2, 1, 0, t.sidebar, 235 - i * 17);
    PopClip();
    if(!s_any_hit && !compact){
        TextFit(x + 22, y + SB_TOP + 6, 14.0f, "Nothing found", t.text, sb_w - 40, true);
        Paragraph(x + 22, y + SB_TOP + 28, 12.5f, "Try a word from the page, like \"volume\" or \"password\".", t.text2, sb_w - 44, 17, 0, true);
    }
    PopClip();
    (void)s_who_hash;
}

// -1 nothing, -2 the person, else the page
static int sidebar_item_at(int lx, int ly){
    if(lx < 0 || lx >= s_geo.sb_w) return -1;
    if(ly >= SB_WHO_Y - 2 && ly < SB_WHO_Y - 2 + (s_geo.sb_w < SB_W_FULL ? 44 : SB_WHO_H)) return -2;
    if(ly < nav_top()) return -1;
    int hit = -1;
    nav_walk([&](int i, int iy, int ih){ int a = nav_top() - s_sb_off + iy; if(ly >= a && ly < a + ih) hit = i; });
    return hit;
}

// keyboard
static void to_page_first(bool last){
    if(s_focus_count <= 0) return;
    s_zone = Z_NONE; s_search_focus = false;
    C.focus = last ? s_focus_count - 1 : 0;
    C.focus_visible = true; s_scroll_to_focus = true;
}
static void to_zone(int z){
    C.focus = -1; C.edit_id = 0; C.focus_visible = true;
    s_zone = z; s_search_focus = z == Z_FIND;
    if(z == Z_FIND) s_search_ms = C.now;
}
static void step_zone(bool back){
    const bool full = s_geo.sb_w >= SB_W_FULL;
    int z = C.focus >= 0 ? Z_PAGE : (s_search_focus ? (int)Z_FIND : s_zone);
    if(z == Z_PAGE){
        int nf = C.focus + (back ? -1 : 1);
        C.edit_id = 0;
        if(nf >= 0 && nf < s_focus_count){ C.focus = nf; C.focus_visible = true; s_scroll_to_focus = true; return; }
        to_zone(back ? Z_NAV : Z_WHO);
        return;
    }
    if(z == Z_NONE){ if(back) to_zone(Z_NAV); else if(s_focus_count > 0) to_page_first(false); else to_zone(Z_WHO); return; }
    if(z == Z_WHO){ if(back) { if(s_focus_count > 0) to_page_first(true); else to_zone(Z_NAV); } else to_zone(full ? Z_FIND : Z_NAV); return; }
    if(z == Z_FIND){ to_zone(back ? Z_WHO : Z_NAV); return; }
    if(back) to_zone(full ? Z_FIND : Z_WHO); else if(s_focus_count > 0) to_page_first(false); else to_zone(Z_WHO);
}
static bool go_back(){
    const ModMeta* mm = meta_for(g_modules[s_selected]);
    int p = mm && mm->parent ? module_index(mm->parent) : -1;
    if(p < 0) return false;
    show_module(p);
    return true;
}
static void nav_step(int d){
    int prev = -1, next = -1; bool seen = false; const int cur = nav_index();
    nav_walk([&](int i, int, int){ if(i == cur){ seen = true; return; } if(!seen) prev = i; else if(next < 0) next = i; });
    if(!seen) next = next < 0 ? prev : next;
    int to = d > 0 ? next : prev;
    if(to >= 0) show_module(to);
    s_zone = Z_NAV; C.focus_visible = true;
}
static void first_hit(){
    if(s_query[0] && s_any_hit && !s_hit[s_selected])
        for(int i = 0; i < g_module_count; i++) if(s_hit[i]){ show_module(i); break; }
}

static void handle_key(int k){
    const SettingsModule* m = g_modules[s_selected];
    C.now = Timer::GetRealMs();
    // popover first
    if(C.pop.open){
        PopoverEvent(EV_KEY, 0, 0, k);
        if(C.pick_id){ event_pass(EV_PICK, 0, 0, 0); C.pick_id = 0; }
        Graphics::MarkUIDirty();
        return;
    }
    // a page may answer a question first: the display page while it counts down
    if(m->input && !s_search_focus && m->input(0, 0, false, (char)k, 0)){ Graphics::MarkUIDirty(); return; }
    // text field editing
    if(C.edit_id && k != K_TAB && k != K_BTAB){
        event_pass(EV_KEY, 0, 0, k);
        return;
    }
    // a password field had the focus in the last 2 s: no key of it may reach the search box. the keys are dropped
    // and logged as a count.
    if(k >= 32 && k <= 126 && !C.edit_id && C.now - C.pw_ms < 2000){
        static uint32_t drops_ = 0, run_ms_ = 0;
        if(C.now - run_ms_ > 1000) SETT_LOG("[sett]", "keys dropped: a password field lost its focus, page=%d\n", s_selected);
        run_ms_ = C.now; drops_++; C.pw_drop_ms = C.now;
        SETT_LOG("[sett+]", "drop total=%u ms_since_pw=%u search_focus=%d\n", drops_, C.now - C.pw_ms, (int)s_search_focus);
        Graphics::MarkUIDirty();
        return;
    }
    // search field
    if(s_search_focus){
        int n = 0; while(s_query[n]) n++;
        const int fa = FieldClip::Action(k, (kui::ModsHeld() & kui::M_CTRL) != 0, (kui::ModsHeld() & kui::M_SHIFT) != 0, kui::K_INS);
        if(fa){
            if(fa != FieldClip::PASTE) kui::Clipboard::SetText(s_query);
            if(fa == FieldClip::CUT) s_query[0] = 0;
            if(fa == FieldClip::PASTE) FieldClip::Append(s_query, 39, n, kui::Clipboard::GetText());
            run_search();
        }
        else if(k == K_ESC){ s_query[0] = 0; run_search(); to_zone(Z_NAV); }
        else if(k == K_BS){ if(n > 0){ s_query[n - 1] = 0; run_search(); } }
        else if(k == K_TAB || k == K_BTAB){ first_hit(); step_zone(k == K_BTAB); }
        else if(k == K_DOWN || k == K_UP){ to_zone(Z_NAV); if(s_hit[s_selected] && k == K_DOWN) nav_step(1); }
        else if(k == K_ENTER){ first_hit(); to_page_first(false); s_focus_hit = s_query[0] != 0; }
        else if(k >= 32 && k <= 126 && n < 38){ s_query[n] = (char)k; s_query[n + 1] = 0; run_search(); }
        first_hit();
        s_search_ms = C.now;
        Graphics::MarkUIDirty();
        return;
    }
    if(k == K_TAB || k == K_BTAB){ step_zone(k == K_BTAB); Graphics::MarkUIDirty(); return; }
    // the control that has the focus gets the key, what it does not use moves around
    if(C.focus >= 0){
        if(event_pass(EV_KEY, 0, 0, k)) return;
        if(k == K_UP || k == K_DOWN){
            int nf = C.focus + (k == K_DOWN ? 1 : -1);
            if(nf < 0) to_zone(Z_NAV);
            else { C.focus = nf >= s_focus_count ? s_focus_count - 1 : nf; C.focus_visible = true; s_scroll_to_focus = true; }
            Graphics::MarkUIDirty();
            return;
        }
        if(k == K_ESC){ to_zone(Z_NAV); Graphics::MarkUIDirty(); return; }
    } else {
        if(s_zone == Z_WHO && (k == K_ENTER || k == K_SPACE)){ int i = module_index("security"); if(i >= 0) show_module(i); return; }
        if(s_zone == Z_WHO && k == K_DOWN){ to_zone(s_geo.sb_w >= SB_W_FULL ? Z_FIND : Z_NAV); Graphics::MarkUIDirty(); return; }
        if(k == K_UP || k == K_DOWN){ nav_step(k == K_DOWN ? 1 : -1); Graphics::MarkUIDirty(); return; }
        if(k == K_RIGHT || (k == K_ENTER && s_zone == Z_NAV)){ to_page_first(false); Graphics::MarkUIDirty(); return; }
        if(k == K_BS || k == K_LEFT){ go_back(); return; }
        if(k == K_ESC){
            if(s_query[0]){ s_query[0] = 0; run_search(); }
            else go_back();
            Graphics::MarkUIDirty();
            return;
        }
    }
    if(k == K_PGUP || k == K_PGDN || k == K_HOME || k == K_END){
        int& t = s_scroll_t[s_selected & 31];
        finger_stop();
        if(k == K_PGUP) t -= s_view_h - 60;
        if(k == K_PGDN) t += s_view_h - 60;
        if(k == K_HOME) t = 0;
        if(k == K_END)  t = s_content_h;
        clamp_scroll_target();
        s_scroll_ms = C.now;
        Graphics::MarkUIDirty();
        return;
    }
    if(k > 32 && k <= 126 && s_geo.sb_w >= SB_W_FULL && !(kui::ModsHeld() & (kui::M_CTRL | kui::M_ALT))){
        to_zone(Z_FIND);
        int n = 0; while(s_query[n]) n++;
        if(n < 38){ s_query[n] = (char)k; s_query[n + 1] = 0; }
        run_search();
        first_hit();
        Graphics::MarkUIDirty();
    }
}

static void drain_keys(){
    while(s_kq_tail != s_kq_head){
        int k = s_kq[s_kq_tail % 32];
        s_kq_tail = s_kq_tail + 1;
        handle_key(k);
    }
}

void SystemSettings::KeyEvent(int key, bool shift, bool ctrl, bool alt){
    (void)ctrl;
    if(alt) return;
    if(s_win_id < 0) return;
    Window* fw = WindowManager::GetFocusedWindow();
    if(!fw || fw->id != s_win_id) return;
    int k = 0;
    switch((Key)key){
        case KEY_UP:       k = K_UP; break;
        case KEY_DOWN:     k = K_DOWN; break;
        case KEY_LEFT:     k = K_LEFT; break;
        case KEY_RIGHT:    k = K_RIGHT; break;
        case KEY_HOME:     k = K_HOME; break;
        case KEY_END:      k = K_END; break;
        case KEY_PAGEUP:   k = K_PGUP; break;
        case KEY_PAGEDOWN: k = K_PGDN; break;
        case KEY_ESC:      k = K_ESC; break;
        case KEY_TAB:      k = shift ? K_BTAB : K_TAB; break;
        default: return;
    }
    KeyCode(k, shift);
}

void SystemSettings::KeyCode(int k, bool shift){
    if(s_win_id < 0) return;
    if(k == K_TAB && shift) k = K_BTAB;
    uint32_t h = s_kq_head;
    if(h - s_kq_tail >= 32) return;
    s_kq[h % 32] = k;
    __atomic_store_n(&s_kq_head, h + 1, __ATOMIC_RELEASE);
    Graphics::MarkUIDirty();
}

//  drawing
static void render_page(int bx, int by, int bw, int bh){
    const SettingsUI::Theme& t = SettingsUI::T();
    const SettingsModule* m = g_modules[s_selected];
    int view_y = by + HEADER_H, view_h = bh - HEADER_H;
    if(view_h < 0) view_h = 0;
    int col_w = bw - 72; if(col_w > COL_MAX) col_w = COL_MAX + (col_w - COL_MAX) / 5; if(col_w > 1100) col_w = 1100; if(col_w < 200) col_w = bw - 16;
    int col_x = bx + (bw - col_w) / 2;
    s_geo.bx = bx; s_geo.bw = bw; s_geo.view_y = view_y; s_geo.view_h = view_h;
    s_geo.col_x = col_x; s_geo.col_w = col_w;
    s_view_h = view_h;

    // content height + scroll
    if(m->build){
        C.col_x = col_x; C.col_w = col_w;
        C.view_x = bx; C.view_y = view_y; C.view_w = bw; C.view_h = view_h;
        C.origin_y = view_y - (int)(s_scroll_v + 0.5f);
        C.page = s_selected;
        C.query = s_query[0] ? s_query : nullptr;
        C.pointer_ok = false;
        uint64_t l0 = now_us();
        BeginPass(P_LAYOUT);
        m->build();
        EndPass();
        s_lay_us = (uint32_t)(now_us() - l0);
        if(s_lay_us > 20000) SETT_LOG("[sett]", "slow frame: page build %u ms\n", s_lay_us / 1000);
        if(s_open_pending){ s_open_pending = false;
            SETT_LOG("[sett]", "page %d open: built %u ms after the click, build %u us\n", s_selected, (uint32_t)Timer::GetRealMs() - s_open_ms, s_lay_us);
        }
        {   // every 5 minutes: totals
            static uint32_t sum_ms_ = 0; static uint32_t slow_ = 0, worst_ = 0;
            if(s_lay_us > worst_) worst_ = s_lay_us;
            if(s_lay_us > 20000) slow_++;
            if(!sum_ms_) sum_ms_ = C.now ? C.now : 1;
            if(C.now - sum_ms_ >= 300000u){
                SETT_LOG("[sett+]", "5 min: slow_frames=%u worst_build_us=%u page=%d\n", slow_, worst_, s_selected);
                sum_ms_ = C.now; slow_ = 0; worst_ = 0;
            }
        }
        s_content_h = C.content_h;
        {   // the field is gone: typing goes to the search again. not for a frame or two without it, a table that is
            // being renewed can leave a section out for a moment
            static uint32_t seen_ms = 0;
            if(!C.edit_id || C.edit_seen) seen_ms = C.now;
            else if(C.now - seen_ms > 400u) C.edit_id = 0;
            else { Graphics::RequestFrameAt(C.now + 100u); SETT_LOG("[sett+]", "field not on the page: page=%d users=%d cur=%d rows=%d\n", s_selected, UserManager::GetUserCount(), UserManager::GetCurrentUserIndex(), C.focus_count); }
        }
        s_focus_count = C.focus_count;
        if(s_focus_hit){ s_focus_hit = false; if(C.first_hit_f >= 0 && C.first_hit_f < s_focus_count) C.focus = C.first_hit_f; }
        if(C.focus >= s_focus_count) C.focus = s_focus_count - 1;
        if(s_scroll_to_focus && C.focus_y0 >= 0){
            int& tg = s_scroll_t[s_selected & 31];
            if(C.focus_y0 - 24 < tg) tg = C.focus_y0 - 24;
            if(C.focus_y1 + 24 > tg + view_h) tg = C.focus_y1 + 24 - view_h;
        }
        s_scroll_to_focus = false;
        if(s_scroll_to_hit){
            s_scroll_to_hit = false;
            if(C.first_hit_y >= 0 && (C.first_hit_y > s_scroll_t[s_selected & 31] + view_h - 80 || C.first_hit_y < s_scroll_t[s_selected & 31]))
                s_scroll_t[s_selected & 31] = C.first_hit_y - 16;
        }
    }
    clamp_scroll_target();
    {
        int mi = s_selected & 31;
        float tg = (float)s_scroll_t[mi];
        int maxsc = s_content_h - view_h; if(maxsc < 0) maxsc = 0;
        if(s_bar_drag){ s_scroll_v = tg; s_pos[mi] = tg; s_vel[mi] = 0; s_moving[mi] = false; }
#if defined(KUI_BACKEND_WAYLAND)
        else if(C.smooth && s_finger.mode != kui::Finger::REST){
            s_finger.max = (float)maxsc;
            bool busy = s_finger.Busy(s_frame_us);
            s_scroll_v = kui::Finger::lim(s_finger.At(s_frame_us), (float)maxsc);
            s_pos[mi] = s_scroll_v; s_vel[mi] = 0; s_moving[mi] = false;
            s_scroll_t[mi] = (int)(s_scroll_v + 0.5f); tg = s_scroll_v;
            if(busy){ C.animating = true; s_scroll_ms = C.now; }
        }
#endif
        else if(C.smooth){
            s_scroll_v = glide(mi, tg, (float)maxsc, C.reduced);
            if(s_moving[mi]) C.animating = true;
        } else s_scroll_v = SettingsUI::Spring(scroll_id(s_selected), tg, 2);
        float err = s_scroll_v - tg;
        s_scrolling = err > 0.5f || err < -0.5f || (C.now - s_scroll_ms) < 120u;
    }

    // page body
    PushClip(bx, view_y, bw, view_h);
#if defined(KUI_BACKEND_WAYLAND)
    kui::rec::Layer(1, bx, view_y, bw, view_h, view_y - (int)(s_scroll_v + 0.5f));
#endif
    if(m->build){
        C.origin_y = view_y - (int)(s_scroll_v + 0.5f);
        int amx = s_geo.cx + s_lmx, amy = s_geo.cy + s_lmy;
        C.mx = amx; C.my = amy; C.down = s_down;
        C.pointer_ok = s_lmx >= 0 && amx >= bx && amx < bx + bw && amy >= view_y && amy < view_y + view_h
                       && !s_ptr_in_pop && !s_bar_drag;
        // rows passing under a resting pointer must not light up one by one during a scroll
        // and the one that is lit stays lit: fading it out and in again was a change on every notch
        if(C.smooth && s_scrolling && !s_bar_drag){
            C.pointer_ok = s_hold_ok; C.mx = s_hold_mx; C.my = s_hold_my + (C.origin_y - s_hold_oy);
        } else { s_hold_ok = C.pointer_ok; s_hold_mx = C.mx; s_hold_my = C.my; s_hold_oy = C.origin_y; }
        uint64_t d0 = now_us();
        BeginPass(P_DRAW);
        m->build();
        EndPass();
        s_drw_us = (uint32_t)(now_us() - d0);
        if(s_drw_us > 4000){ static int n_ = 0; if(n_++ < 40) SETT_LOG("[sett+]", "slow page: %d drew in %u us, off=%d ms after the open\n", s_selected, s_drw_us, (int)(C.now - C.page_ms)); }
        C.alpha = 255; C.dy = 0; C.under = t.bg;
    }
#if defined(KUI_BACKEND_WAYLAND)
    kui::rec::LayerEnd();
#endif
    PopClip();

    // header: the title comes in with the page, a hairline appears once scrolled
    {
        float e = Ease(C.page_ms, 0, L().page_ms);
        int off = (int)((1.0f - e) * 8.0f) * C.dir;
        C.alpha = (int)(e * 255.0f); C.under = t.bg;
        PushClip(bx, by, bw, HEADER_H);
        int tx = col_x;
        const ModMeta* mm = meta_for(m);
        if(mm && mm->parent){
            bool hov = s_lmx >= 0 && s_geo.cx + s_lmx >= col_x - 6 && s_geo.cx + s_lmx < col_x + 30 && s_geo.cy + s_lmy >= by + 22 && s_geo.cy + s_lmy < by + 60;
            float hv = SettingsUI::Spring(0x4EAD0007u, hov ? 1.0f : 0.0f, 0);
            SettingsUI::FillRound(col_x - 6, by + 24, 34, 34, L().r > 10 ? 17 : L().r, t.hover, (int)(hv * 255.0f));
            SettingsUI::Icon(IC_BACK, col_x + 1 - (int)(hv * 2.0f), by + 31, 20, t.text);
            tx += 40;
        }
        char big[64]; const char* title = m->title;
        if(L().upper && L().ctl != 5){ int i = 0; for(; title[i] && i < 63; i++) big[i] = (title[i] >= 'a' && title[i] <= 'z') ? (char)(title[i] - 32) : title[i]; big[i] = 0; title = big; }
        const int face = L().title_face >= 3 ? L().title_face : 1;
        TextIn(tx, by + (face >= 3 ? 24 : 26) + off, face >= 3 ? 29.0f : 25.0f, title, t.text, face);
        PopClip();
        C.alpha = 255;
        float sh = SettingsUI::Spring(0x4EAD0001u, s_scroll_v > 2.0f ? 1.0f : 0.0f, 0);
        if(sh > 0.01f) SettingsUI::FillRound(bx, view_y - 1, bw, L().rule == 2 || L().rule == 4 ? 2 : 1, 0, L().rule == 2 || L().rule == 4 ? t.text : t.sep, (int)((sh > 1 ? 1 : sh) * 255.0f));
    }

    // overlay scrollbar: fades in while scrolling or hovered
    int maxsc = s_content_h - view_h;
    if(maxsc > 0 && view_h > 40){
        int bar_x = bx + bw - 12;
        int amx = s_geo.cx + s_lmx, amy = s_geo.cy + s_lmy;
        bool near = s_lmx >= 0 && amx >= bar_x - 6 && amx < bx + bw && amy >= view_y && amy < view_y + view_h;
        bool show = s_bar_drag || near || (C.now - s_scroll_ms) < 900u;
        if(show && !s_bar_drag && !near) Graphics::RequestFrameAt(s_scroll_ms + 905u);
        float a = SettingsUI::Spring(0x5C0BA001u, show ? 1.0f : 0.0f, 0);
        float wv = SettingsUI::Spring(0x5C0BA002u, (near || s_bar_drag) ? 1.0f : 0.0f, 0);
        if(a > 0.01f){
            int th = view_h * view_h / (s_content_h > 0 ? s_content_h : 1);
            if(th < 36) th = 36;
            int travel = view_h - 8 - th;
            float sv = s_scroll_v < 0 ? 0 : (s_scroll_v > maxsc ? (float)maxsc : s_scroll_v);
            int ty = view_y + 4 + (int)(sv * travel / maxsc);
            int bwid = 6 + (int)(wv * 3.0f);
            SettingsUI::FillRound(bx + bw - 4 - bwid, ty, bwid, th, bwid / 2, t.text, (int)(a * (90 + wv * 60)));
        }
    }
    (void)t;
}

void SystemSettings::Render(Window* w, int x, int y, int wd, int ht){
    uint64_t t0 = now_us();
    C.now = Timer::GetRealMs();
    C.smooth = flag_value("kurono.settings.smooth", "set.smooth", 1) != 0;
    s_stats = flag_value("kurono.settings.stats", "set.stats", 0);
    NewFrame();
    s_lay_us = s_drw_us = 0;
    C.animating = false;
    C.reduced = !anim_on();
#if defined(KUI_BACKEND_WAYLAND)
    s_frame_us = kui_r3_frame_us();
#endif
    s_geo.cx = x; s_geo.cy = y; s_geo.cw = wd; s_geo.ch = ht;
    // the window only hears pointer moves while the pointer is over it; drop
    // hover state once it has left so nothing stays lit.
    if(!s_down && (Mouse::mx < x || Mouse::mx >= x + wd || Mouse::my < y || Mouse::my >= y + ht)){
        s_lmx = s_lmy = -1; s_hover_item = -1; s_ptr_in_pop = false;
    }
    ResetClip(x, y, wd, ht);
    drain_keys();
    {   // an app asked to print: go to the printers page, once per request
        static uint32_t last;
        static bool shown;
        uint32_t now = (uint32_t)Timer::GetRealMs();
        if(now - last > 700u && !(C.smooth && s_scrolling)){
            last = now;
            char p[256], t[96];
            bool req = PrintService::ReadRequest(p, sizeof(p), t, sizeof(t));
            if(req && !shown){ int gi = module_index("printers"); if(gi >= 0) show_module(gi); }
            shown = req;
        }
    }
    ThemeUpdate();
    const SettingsUI::Theme& t = SettingsUI::T();
    if(w){ w->bg_color = t.bg; w->open_tint = t.bg; }
    C.alpha = 255; C.dy = 0; C.under = t.bg;

    int sb_w = wd >= 740 ? SB_W_FULL : SB_W_COMPACT;
    s_geo.sb_w = sb_w;
    SettingsUI::FillRound(x + sb_w, y, wd - sb_w, ht, 0, t.bg);
    render_page(x + sb_w, y, wd - sb_w, ht);
    draw_sidebar(x, y, sb_w, ht);
    C.alpha = 255;
    DrawPopover(x, y, wd, ht);

#if defined(KUI_BACKEND_WAYLAND)
    kui::FeelPage(g_modules[s_selected]->id);
    kui::FeelPart(0, "layout", s_lay_us);
    kui::FeelPart(1, "page", s_drw_us);
    { static float last; kui::FeelMoving(s_scrolling && s_scroll_v != last); last = s_scroll_v; }
#endif

    static uint32_t s_sweep = 0;
    if(C.now - s_sweep > 2000u){ s_sweep = C.now; AnimSweep(); }
    if(C.animating || ThemeAnimating()) Graphics::MarkUIDirty();
    if(s_stats > 0){
        uint64_t t1 = now_us();
        float moved = s_scroll_v - s_prev_off; if(moved < 0) moved = -moved;
        if(s_scrolling){
            h_frame.add((uint32_t)(t1 - t0)); h_layout.add(s_lay_us); h_draw.add(s_drw_us);
            if(t0 - s_prev_frame_us < 100000u){ h_gap.add((uint32_t)(t0 - s_prev_frame_us)); h_step.add((uint32_t)(moved * 100.0f)); }
            if(s_stats > 1) {
#if defined(KUI_BACKEND_WAYLAND)
                fprintf(stderr, "[setst] f t=%u off=%d.%02d\n", (unsigned)(t0 / 1000u), (int)s_scroll_v, (int)(s_scroll_v * 100.0f) % 100);
#endif
            }
            s_burst_us = t1;
        }
        s_prev_frame_us = t0; s_prev_off = s_scroll_v;
    }
}

//  input (events from the window manager, content-local coordinates)
static bool in_scrollbar(int lx, int ly){
    int maxsc = s_content_h - s_view_h;
    if(maxsc <= 0) return false;
    int ax = s_geo.cx + lx, ay = s_geo.cy + ly;
    return ax >= s_geo.bx + s_geo.bw - 14 && ax < s_geo.bx + s_geo.bw && ay >= s_geo.view_y && ay < s_geo.view_y + s_geo.view_h;
}
static void bar_drag_to(int ly){
    int maxsc = s_content_h - s_view_h;
    if(maxsc <= 0) return;
    int th = s_view_h * s_view_h / (s_content_h > 0 ? s_content_h : 1);
    if(th < 36) th = 36;
    int travel = s_view_h - 8 - th;
    if(travel < 1) travel = 1;
    int pos = (s_geo.cy + ly) - s_bar_grab - (s_geo.view_y + 4);
    s_scroll_t[s_selected & 31] = pos * maxsc / travel;
    clamp_scroll_target();
    s_scroll_ms = Timer::GetRealMs();
}

// the wheel, a key or the scrollbar takes over from the pad, from where the page is and with its speed
static void finger_stop(){
#if defined(KUI_BACKEND_WAYLAND)
    if(s_finger.mode == kui::Finger::REST) return;
    uint64_t now = now_us();
    int mi = s_selected & 31;
    s_vel[mi] = s_finger.Speed(now);
    s_finger.Stop(now);
    s_scroll_t[mi] = (int)(s_pos[mi] + 0.5f);
#endif
}

void SystemSettings::FingerScroll(float notches, bool end){
#if defined(KUI_BACKEND_WAYLAND)
    C.now = Timer::GetRealMs();
    if(C.pop.open) return;                       // the list takes whole notches
    if(s_lmx >= 0 && s_lmx < s_geo.sb_w && s_sb_max > 0 && s_finger.mode != kui::Finger::FOLLOW){
        static float part;
        part -= notches * 64.0f;
        int px = (int)part; part -= (float)px;
        s_sb_off += px;
        if(s_sb_off > s_sb_max) s_sb_off = s_sb_max;
        if(s_sb_off < 0) s_sb_off = 0;
        s_hover_item = sidebar_item_at(s_lmx, s_lmy);
        Graphics::MarkUIDirty();
        return;
    }
    uint64_t now = now_us();
    int mi = s_selected & 31, maxsc = s_content_h - s_view_h;
    if(maxsc <= 0) return;
    if(end) s_finger.Lift(now);
    else { s_finger.Move(-notches * 64.0f, s_pos[mi], (float)maxsc, now); s_scroll_ms = C.now; }
    Graphics::MarkUIDirty();
#else
    (void)notches; (void)end;
#endif
}

void SystemSettings::Input(Window* w, int ev, int p1, int p2){
    // keys typed before a press were queued (KeyCode) and wait for the frame; the press would be applied
    // first and move them into the wrong field. the queue goes first.
    if(ev == 1 || ev == 6) drain_keys();
    if(!w) return;
    C.now = Timer::GetRealMs();
    const SettingsModule* m = g_modules[s_selected];
    int ax = s_geo.cx + p1, ay = s_geo.cy + p2;

    if(ev == 5){                                   // pointer move
        if(p1 == s_lmx && p2 == s_lmy) return;
        s_lmx = p1; s_lmy = p2;
        C.mx = ax; C.my = ay;
        s_ptr_in_pop = C.pop.open && PopoverEvent(EV_MOVE, ax, ay, 0);
        int hi = sidebar_item_at(p1, p2);
        if(hi != s_hover_item){ s_hover_item = hi; }
        if(s_bar_drag){ bar_drag_to(p2); Graphics::MarkUIDirty(); return; }
        if(C.active && s_down && m->build) event_pass(EV_MOVE, ax, ay, 0);
        if(C.focus_visible){ C.focus_visible = false; s_zone = Z_NONE; }
        return;
    }
    if(ev == 6){                                   // button edge
        if(p1 != 0) return;
        bool pressed = p2 != 0;
        s_down = pressed;
        C.down = pressed;
        int lx = s_lmx, ly = s_lmy;
        if(pressed){
            if(C.pop.open){ PopoverEvent(EV_DOWN, s_geo.cx + lx, s_geo.cy + ly, 0); return; }
            if(in_scrollbar(lx, ly)){
                int maxsc = s_content_h - s_view_h;
                int th = s_view_h * s_view_h / (s_content_h > 0 ? s_content_h : 1);
                if(th < 36) th = 36;
                int travel = s_view_h - 8 - th;
                int ty = s_geo.view_y + 4 + (maxsc > 0 ? (int)(s_scroll_v * travel / maxsc) : 0);
                int ay2 = s_geo.cy + ly;
                s_bar_grab = (ay2 >= ty && ay2 < ty + th) ? ay2 - ty : th / 2;
                finger_stop();
                s_bar_drag = true;
                bar_drag_to(ly);
                Graphics::MarkUIDirty();
                return;
            }
            if(m->build && lx >= s_geo.sb_w && s_geo.cy + ly >= s_geo.view_y)
                event_pass(EV_DOWN, s_geo.cx + lx, s_geo.cy + ly, 0);
        } else {
            if(s_bar_drag){ s_bar_drag = false; Graphics::MarkUIDirty(); return; }
            if(C.pop.open){ PopoverEvent(EV_UP, 0, 0, 0); }
            if(C.active && m->build) event_pass(EV_UP, s_geo.cx + lx, s_geo.cy + ly, 0);
            C.active = 0;
            Graphics::MarkUIDirty();
        }
        return;
    }
    if(ev == 1){                                   // click
        s_lmx = p1; s_lmy = p2;
        C.focus_visible = false;
        if(C.pop.open){
            PopoverEvent(EV_CLICK, ax, ay, 0);
            if(C.pick_id){ event_pass(EV_PICK, 0, 0, 0); C.pick_id = 0; }
            s_ptr_in_pop = false;
            Graphics::MarkUIDirty();
            return;
        }
        if(s_bar_drag || in_scrollbar(p1, p2)) return;
        if(p1 < s_geo.sb_w){
            C.edit_id = 0;
            bool compact = s_geo.sb_w < SB_W_FULL;
            s_zone = Z_NONE;
            if(!compact && p2 >= SB_FIND_Y && p2 < SB_FIND_Y + SB_FIND_H){
                // search field; the clear button empties it
                if(s_query[0] && p1 >= s_geo.sb_w - 44){ s_query[0] = 0; run_search(); s_search_focus = false; }
                else { s_search_focus = true; s_search_ms = C.now; }
                Graphics::MarkUIDirty();
                return;
            }
            s_search_focus = false;
            int t = sidebar_item_at(p1, p2);
            if(t == -2){ s_query[0] = 0; run_search(); t = module_index("security"); }
            if(t >= 0 && t != s_selected) show_module(t);
            Graphics::MarkUIDirty();
            return;
        }
        s_search_focus = false;
        s_zone = Z_NONE;
        if(ay < s_geo.view_y){ if(ax >= s_geo.col_x - 6 && ax < s_geo.col_x + 30) go_back(); Graphics::MarkUIDirty(); return; }
        C.edit_id = 0;
        event_pass(EV_CLICK, ax, ay, 0);
        return;
    }
    if(ev == 3){                                   // wheel
        if(C.pop.open){
            if(C.pop.n > C.pop.vis) PopoverWheel(p1); else ClosePopover();
            Graphics::MarkUIDirty(); return;
        }
        if(C.smooth && s_lmx >= 0 && s_lmx < s_geo.sb_w && s_sb_max > 0){
            s_sb_off -= p1 * SB_ITEM * 2;
            if(s_sb_off > s_sb_max) s_sb_off = s_sb_max;
            if(s_sb_off < 0) s_sb_off = 0;
            s_hover_item = sidebar_item_at(s_lmx, s_lmy);
            Graphics::MarkUIDirty();
            return;
        }
        // wheel delta is positive for wheel UP (kurono's event 3 sign, which
        // the usb mouse reports and the other native apps read). the old += here
        // copied the wl_pointer.axis sign and ran backwards on a usb mouse.
        finger_stop();
        const int was = s_scroll_t[s_selected & 31];
        s_scroll_t[s_selected & 31] -= p1 * 64;
        clamp_scroll_target();
        // a wheel turned against the end moves nothing, so nothing is scrolling
        if(!C.smooth || s_scroll_t[s_selected & 31] != was) s_scroll_ms = C.now;
        Graphics::MarkUIDirty();
        return;
    }
    if(ev == 2){                                   // character
        int k = (unsigned char)(char)p1;
        if(k == '\t') return;                      // tab comes via KeyEvent with shift state
        if(k == '\r') k = K_ENTER;
        if(k == 127) k = K_BS;
        handle_key(k);
        return;
    }
}

// public api
static void render_cb(Window* w, int cx, int cy, int cw, int ch){ SystemSettings::Render(w, cx, cy, cw, ch); }
static void input_cb(Window* w, int ev, int p1, int p2){ SystemSettings::Input(w, ev, p1, p2); }

// kos swap: "<page> <scroll>"
int SystemSettings::SwapState(char* out, int max){
    const char* id = g_modules[s_selected]->id;
    int n = 0;
    while(id[n] && n < max - 16) { out[n] = id[n]; n++; }
    out[n++] = ' ';
    int v = s_scroll_t[s_selected & 31]; if(v < 0) v = 0;
    char t[12]; int k = 0; do { t[k++] = (char)('0' + v % 10); v /= 10; } while(v && k < 11);
    while(k) out[n++] = t[--k];
    return n;
}
void SystemSettings::SwapRestore(const char* s){
    char id[32]; int n = 0;
    while(s[n] && s[n] != ' ' && n < 31) { id[n] = s[n]; n++; }
    id[n] = 0;
    int i = module_index(id);
    if(i < 0) return;
    if(i != s_selected) show_module(i);
    int v = 0;
    if(s[n] == ' ') for(const char* p = s + n + 1; *p >= '0' && *p <= '9' && v < 100000; p++) v = v * 10 + (*p - '0');
    s_scroll_t[i & 31] = v;
    s_scroll_v = (float)v; s_pos[i & 31] = (float)v;
    Graphics::MarkUIDirty();
}

bool SystemSettings::IsOpen(){
    return s_win_id >= 0 && WindowManager::GetWindow(s_win_id) != nullptr;
}
bool SystemSettings::IsAnimating(){
    return IsOpen() && (C.animating || ThemeAnimating());
}
void SystemSettings::Tick(){
#if !defined(KUI_BACKEND_WAYLAND)
    if (s_win_id < 0 || !WindowManager::GetWindow(s_win_id)) return;
    if (C.animating || ThemeAnimating()) {
        WindowManager::MarkDirty(s_win_id);   // the page/theme springs moved last frame
        Graphics::MarkUIDirty();
    }
#endif
}

void SystemSettings::Open(){
#if !defined(KUI_BACKEND_WAYLAND)
    // the desktop, the dock and the control center all come through here: run the
    // ring-3 Settings when asked for it and the ELF is there, else the same shell
    // built into the kernel.
    if(KuiKernel::Ring3Wanted("settings") && KuiKernel::LaunchRing3("settings")) return;
#endif
    OpenKernel();
}

void SystemSettings::OpenKernel(){
    TaskMem::AppScope _tms(TaskMem::APP_SYSSETTINGS);   // kurono.taskmem=1: charge to the app
    if(IsOpen()){
        WindowManager::Focus(s_win_id);
        WindowManager::BringToFront(s_win_id);
        return;
    }
    RuntimeLog::LogAppEvent("system_settings", "open");
    s_hover_item = -1;
    s_query[0] = 0; s_search_focus = false;
    for(int i = 0; i < SB_MODS; i++){ s_hit[i] = true; }
    s_any_hit = true;
    s_zone = Z_NONE;
    C.focus = -1; C.focus_visible = false; C.pop.open = false; C.edit_id = 0; C.active = 0;
    s_lmx = s_lmy = -1;
    int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    int ww = 1040, wh = 730;
    if(ww > sw - 40) ww = sw - 40;
    if(wh > sh - 116) wh = sh - 116;
    s_win_id = WindowManager::CreateWindow("Settings", -1, -1, ww, wh, render_cb, input_cb);
    if(Window* w = WindowManager::GetWindow(s_win_id)){
        ThemeUpdate();
        w->bg_color = SettingsUI::T().bg;
        w->open_tint = SettingsUI::T().bg;
    }
    show_module(s_selected);
}

void SystemSettings::OpenPage(const char* id){
    TaskMem::AppScope _tms(TaskMem::APP_SYSSETTINGS);   // kurono.taskmem=1: charge to the app
#if !defined(KUI_BACKEND_WAYLAND)
    if(id && id[0] && KuiKernel::Ring3Wanted("settings")){
        KVFS::Mkdirs("/system/run/kui");
        KVFS::WriteString("/system/run/kui/settings-page", id);
        if(KuiKernel::LaunchRing3("settings")) return;
        KVFS::Unlink("/system/run/kui/settings-page");
    }
#endif
    Open();
    if(!IsOpen()) return;   // a ring-3 launch owns the page selection now
    if(!id) return;
    int i = module_index(id);
    if(i >= 0 && i != s_selected) show_module(i);
}

void SystemSettings::OpenPageKernel(const char* id){
    TaskMem::AppScope _tms(TaskMem::APP_SYSSETTINGS);   // kurono.taskmem=1: charge to the app
    OpenKernel();
    if(!IsOpen() || !id || !id[0]) return;
    int i = module_index(id);
    if(i >= 0 && i != s_selected) show_module(i);
}

void SystemSettings::RestoreAtBoot(){
#if !defined(KUI_BACKEND_WAYLAND)
    // universal search: every page with its keywords, and the main switches on them
    for(int i = 0; i < g_module_count; i++){
        const ModMeta* mm = meta_for(g_modules[i]);
        SearchIndex::RegisterSettingsPage(g_modules[i]->id, g_modules[i]->title, mm ? mm->keywords : "");
    }
    SearchPanel::RegisterSettingItems();
#endif
    // solid colour wallpaper: index 2 means "no image, use desktop.bg"
    if(UIConfig::Int("desktop.wallpaper_index", 0) == 2)
        Desktop::SetWallpaper(UIConfig::Color("desktop.bg", 0xFF0B0F1A));
#if !defined(KUI_BACKEND_WAYLAND)
    {   // picked while this theme was on: it wins over the theme's own, as it did then
        const char* a = UIConfig::Str("desktop.wallpaper_theme", ""); const char* b = UIConfig::Str("ui.theme", "kurono");
        while (*a && *a == *b) { a++; b++; }
        if (*a == *b && UIConfig::Str("desktop.wallpaper_theme", "")[0]) ThemeWall::KeepPicked();
    }
#endif
    // master volume + mute (the mixer and the legacy audio path)
    int vol = UIConfig::Int("audio.master_volume", -1);
    if(vol >= 0 && vol <= 100){
        AudioMixer::SetMasterVolume(vol);
        if(Audio::IsAvailable()) Audio::SetMasterVolume(vol);
    }
    if(UIConfig::Int("audio.muted", 0)){
        AudioMixer::SetMasterMute(true);
        if(Audio::IsAvailable()) Audio::SetMuted(true);
    }
    const int mic = UIConfig::Int("audio.mic_volume", -1);
    if(mic >= 0 && mic <= 100) AudioDevices::SetInputVolume(mic, false);
    // power mode -> cpufreq governor on every managed cpu
    int plan = UIConfig::Int("power.plan", -1);
    int n = CPUFreq::CPUCount();
    if(plan >= 0 && plan <= 2 && n > 0){
        CPUFreq::Governor g = plan == 0 ? CPUFreq::GOV_PERFORMANCE
                            : (plan == 2 ? CPUFreq::GOV_POWERSAVE : CPUFreq::GOV_ONDEMAND);
        for(int i = 0; i < n; i++) CPUFreq::SetGovernor((uint32_t)i, g);
    }
    // settings > linux: start the vm in the background when asked to
    VMHost::AutostartAtBoot();
}
// end of file.

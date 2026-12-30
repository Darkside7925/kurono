//  kurono os - taskbar & desktop environment implementation
#include "../hotswap/panel.h"
#include "../system/battery.h"   // menu bar battery
#include "battery_menu.h"       // menu bar battery popup (batt pair)
#include "battery_critical.h"
#include "../system/hw_trial.h"
#include "camera_prompt.h"   // critical countdown panel (batt pair)
#include "desktop.h"
#include "theme.h"
#include "theme_art.h"
#include "boot_anim.h"
#include "../../logo.h"
#include "control_center.h"
#include "search_panel.h"   // super+space universal search
#include "notification.h"
#include "osd_view.h"       // on-screen indicators
#include "../system/screenshot.h"
#include "night_light.h"   // schedule tick
#include "magnifier.h"     // zoom spring / pan tick, zoom % in the menu bar
#include "../system/power.h"
#include "wayland_server.h"
#include "snap_assist.h"   // window snapping
#include "perf_hud.h"
#include "gui.h"   // GUI::UpdateBackbuffer for the resize self-heal relayout
#include "../drivers/graphics.h"
#include "../drivers/outputs.h"   // multi-monitor: menu bar/dock/icons live on the primary output
#include "../drivers/audio.h"
#include "../drivers/audio_mixer.h"
#include "../system/audio_devices.h"
#include "../drivers/mouse.h"
#include "gfx_bench.h"   // scissor debug lines only while the bench runs
#include "gfx_trace.h"   // kurono.gfxtrace per-frame phase marks
#include "drag_log.h"
#include "frame_cost.h"  // kurono.fcprof sections
#include "blit_simd.h"   // SSE2 wallpaper rows
#include "live_wallpaper.h"   // animated wallpapers
#include "../drivers/keyboard.h"
#include "../drivers/timer.h"
#include "../kernel/time.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../net/network.h"
#include "../system/ui_config.h"
#include "../fs/kvfs.h"
#include "../media/mediadecoder.h"   // MediaDecoder::Image type for the wallpaper
#include "theme_wall.h"
#include "ap_help.h"   // large wallpaper copies on several cpus
#include "theme_shell.h"
#include "../kui/tile_style.h"
#include "wallpaper.h"               // wallpaper_rgba_data  -> builtin index 0
#include "wallpaper2.h"              // wallpaper2_rgba_data -> builtin index 1
#include "app_icons.h"               // flat vector app icons (replaces letter glyphs)
#include "kss.h"                      // motion tokens for shared animation feel
#include "ui_elements.h"             // Animation easing/spring helpers
#include "../apps/terminal.h"
#include "clipboard_ui.h"
#include "emoji_picker.h"
#include "emoji_kernel.h"
#include "../system/clipboard.h"
#include "../apps/alpine_term.h"
#include "../apps/settings_linux.h"   // linux tile + guest app tiles
#include "../virt/vm_host.h"
#include "../apps/file_manager.h"
#include "../apps/calculator.h"
#include "../kui/kui_kernel.h"   // kui apps
#include "../apps/text_editor.h"
#include "../apps/settings.h"
#include "../apps/system_settings.h"   // new modular settings app
#include "../system/input_manager.h"   // super+/ opens the shortcuts page
#include "style.h"
#include "modern_draw.h"
#include "font.h"
#include "../shell/shell.h"
#include "../apps/task_manager.h"
#include "../apps/browser.h"
#include "../apps/media_player.h"
#include "../apps/firefox_launcher.h"   // install-state gate for the firefox icon
#include "../system/setup_screen.h"
#include "../system/installer_gui.h"   // live-medium install state for the desktop icon
#include "../system/installer_service.h"   // payload availability for the installer icon
#include "../fs/persist.h"              // persisted-install gate for the firefox icon
#include "../proc/kernel_processes.h"   // detached shell launch (no terminal)
#include "../proc/scheduler.h"
#include "../hal/hal.h"
#include "../kernel/taskmem.h"   // kurono.taskmem=1 app scopes
#include "../system/kos.h"        // kos gui requests
#include "workspaces.h"           // workspace indicator in the bars, dock marks
#include "ws_overview.h"          // the Super+Tab overview
#include "kcast.h"               // screen sharing overlay and input
#include "kcast_picker.h"         // what may a program see of the screen

static const unsigned int COL_TASKBAR      = 0xFF0C0C14;
static const unsigned int COL_TASKBAR_TOP  = 0xFF2A2A40;
static const unsigned int COL_START_BTN    = 0xFF5C8AFF;
static const unsigned int COL_START_HOVER  = 0xFF4470E0;
static const unsigned int COL_START_MENU   = 0xFF141422;
static const unsigned int COL_MENU_ITEM_HL = 0xFF2A3A5A;
static const unsigned int COL_TRAY_TEXT    = 0xFFBBBBCC;
static const unsigned int COL_DESK_BG      = 0xFF0C0818;
static const unsigned int COL_ICON_SEL     = 0xFF2A3860;
static const unsigned int COL_ICON_TEXT    = 0xFFE8E8F0;
static const unsigned int COL_CTX_BG       = 0xFF121228;
static const unsigned int COL_CTX_BORDER   = 0xFF5C8AFF;
static const unsigned int COL_WHITE        = 0xFFF0F0F0;

static int slen(const char* s){int n=0;if(s)while(s[n])n++;return n;}
static void scpy(char* d,const char* s,int mx){
    int i=0;if(s)while(s[i]&&i<mx-1){d[i]=s[i];i++;}d[i]=0;}
static void sapp(char* d,const char* s,int mx){
    int n=slen(d),i=0;if(s)while(s[i]&&n<mx-1){d[n++]=s[i++];}d[n]=0;}
static bool seq(const char* a,const char* b){
    int pos=0;while(a&&b&&a[pos]&&b[pos]){if(a[pos]!=b[pos])return false;pos++;}
    return a&&b&&a[pos]==0&&b[pos]==0;
}
static bool starts_with(const char* text,const char* prefix){
    int pos=0;if(!text||!prefix)return false;
    while(prefix[pos]){if(text[pos]!=prefix[pos])return false;pos++;}
    return true;
}
static void int_to_str(int v,char* b,int mx){
    if(mx<2){b[0]=0;return;}
    if(v<0){b[0]='-';int_to_str(-v,b+1,mx-1);return;}
    char t[16];int n=0;
    do{t[n++]=('0'+(v%10));v/=10;}while(v&&n<15);
    int i=0;while(n>0&&i<mx-1)b[i++]=t[--n];b[i]=0;
}
static void int2(int v,char*b){b[0]='0'+(v/10)%10;b[1]='0'+v%10;b[2]=0;}

// Frame timing & easing helpers
// All animations are driven from Timer::GetRealMs() so they run at a
// consistent perceived speed regardless of monitor Hz.
static uint32_t de_last_frame_ms        = 0;

static inline float clamp01(float v){ return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
// Ease-out cubic - fast start, gentle landing.  Used for one-shot pops.
static inline float ease_out_cubic(float t){
    t = clamp01(t);
    float inv = 1.0f - t;
    return 1.0f - inv*inv*inv;
}
// Ease-in-out cubic - for symmetric open/close transitions.
static inline float ease_in_out_cubic(float t){
    t = clamp01(t);
    if (t < 0.5f) return 4.0f * t*t*t;
    float p = -2.0f*t + 2.0f;
    return 1.0f - (p*p*p) * 0.5f;
}
// Move x toward target by at most rate*dt_ms, clamped to [0,1].
static inline float approach(float x, float target, float rate_per_ms, uint32_t dt_ms){
    float step = rate_per_ms * (float)dt_ms;
    if (target > x) { x += step; if (x > target) x = target; }
    else            { x -= step; if (x < target) x = target; }
    return clamp01(x);
}

// modern style geometry: menu bar height, dock icon size/padding and the gap
// between the dock and the screen edge.
static const int MBAR_H       = 28;
static int mbar_y();
static int mbar_h();
static void theme_surface(int x, int y, int w, int h, int r);
static const int MDOCK_ICON   = 46;
static const int MDOCK_PAD    = 9;
static const int MDOCK_GAP    = 8;
static const int MDOCK_BOTTOM = 8;
static const int MDOCK_H      = MDOCK_ICON + MDOCK_PAD * 2;

//  taskbar
int  Taskbar::screen_width    = 0;
int  Taskbar::screen_height   = 0;
int  Taskbar::y_pos           = 0;
bool Taskbar::start_menu_open = false;
int  Taskbar::hover_button    = -1;
int  Taskbar::clock_h         = 12;
int  Taskbar::clock_m         = 0;
int  Taskbar::clock_mon       = 1;
int  Taskbar::clock_dom       = 1;
int  Taskbar::clock_year      = 1970;
uint32_t Taskbar::clock_last_update_ms = 0;
int  Taskbar::battery_pct     = 100;
bool Taskbar::wifi_connected  = true;
int  Taskbar::wifi_strength   = 3;
int  Taskbar::volume_pct      = 75;
bool Taskbar::volume_popup_open = false;
int  Taskbar::volume_slider_val = 80;
bool Taskbar::volume_slider_dragging = false;
bool Taskbar::search_active   = false;
char Taskbar::search_buf[64]  = {0};
int  Taskbar::search_len      = 0;

int      Taskbar::cfg_height         = TASKBAR_HEIGHT;
uint32_t Taskbar::cfg_col_bg         = 0xFF0C0C14;
uint32_t Taskbar::cfg_col_top        = 0xFF2A2A40;
uint32_t Taskbar::cfg_col_text       = 0xFFBBBBCC;
uint32_t Taskbar::cfg_col_start_btn  = 0xFF5C8AFF;
uint32_t Taskbar::cfg_col_start_hover= 0xFF4470E0;
bool     Taskbar::cfg_show_clock     = true;
bool     Taskbar::cfg_show_battery   = true;
bool     Taskbar::cfg_show_wifi      = true;
bool     Taskbar::cfg_show_volume    = true;
bool     Taskbar::cfg_show_search    = true;
bool     Taskbar::cfg_position_top   = false;

uint32_t Taskbar::start_menu_anim_start_ms  = 0;
bool     Taskbar::start_menu_anim_opening   = false;
float    Taskbar::start_menu_phase          = 0.0f;
uint32_t Taskbar::volume_popup_anim_start_ms= 0;
bool     Taskbar::volume_popup_anim_opening = false;
float    Taskbar::volume_popup_phase        = 0.0f;
float    Taskbar::pinned_hover_phase[8]     = {0,0,0,0,0,0,0,0};
int      Taskbar::pinned_hover_target       = -1;
uint32_t Taskbar::pinned_anim_last_ms       = 0;
uint32_t Taskbar::pinned_launch_ms[8]       = {0,0,0,0,0,0,0,0};

// record a launch bounce on a pinned icon (out-of-line so the header stays free
// of the Timer include).
void Taskbar::PinnedLaunched(int i){ HwTrial::NoteUse(); if (i >= 0 && i < 8) pinned_launch_ms[i] = Timer::GetRealMs(); }
uint32_t Taskbar::search_cursor_t0_ms       = 0;
int      Taskbar::clock_dow                 = 0;
float    Taskbar::dock_scale[24]            = {0};
int      Taskbar::dock_mouse_x              = -1;
int      Taskbar::dock_mouse_y              = -1;

void Taskbar::ReloadFromConfig(){
    cfg_height          = UIConfig::Int  ("taskbar.height",          TASKBAR_HEIGHT);
    cfg_col_bg          = UIConfig::Color("taskbar.bg",              0xFF0C0C14);
    cfg_col_top         = UIConfig::Color("taskbar.top_edge",        0xFF2A2A40);
    cfg_col_text        = UIConfig::Color("taskbar.text",            0xFFBBBBCC);
    cfg_col_start_btn   = UIConfig::Color("taskbar.start_btn_bg",    0xFF5C8AFF);
    cfg_col_start_hover = UIConfig::Color("taskbar.start_btn_hover", 0xFF4470E0);
    cfg_show_clock      = UIConfig::Bool ("taskbar.show_clock",      true);
    cfg_show_battery    = UIConfig::Bool ("taskbar.show_battery",    true);
    cfg_show_wifi       = UIConfig::Bool ("taskbar.show_wifi",       true);
    cfg_show_volume     = UIConfig::Bool ("taskbar.show_volume",     true);
    cfg_show_search     = UIConfig::Bool ("taskbar.show_search",     true);
    const char* pos     = UIConfig::Str  ("taskbar.position",        "bottom");
    cfg_position_top    = (pos && (pos[0]=='t'||pos[0]=='T'));

    // recompute y position from current screen size + cfg height
    if(Theme::Active()){
        y_pos = screen_height - Theme::ShellInsets().b;
    } else if(UIStyle::Modern()){
        y_pos = screen_height - MDOCK_BOTTOM - MDOCK_H;     // top of the dock
    } else if(cfg_position_top){
        y_pos = 10;
    } else {
        y_pos = screen_height - cfg_height - 10;
    }
}

// Internal helpers: open/close popups with animation kickoff.  Setting
// the bool directly without these would leave the eased phase stuck.
void Taskbar::StartMenuSet(bool open){
    if (start_menu_open == open) return;
    start_menu_open = open;
    start_menu_anim_opening = open;
    start_menu_anim_start_ms = Timer::GetRealMs();
}
// the bar's speaker works on the mixer everything plays through. Audio:: alone is the old sound
// blaster: on a machine without one the slider moved nothing.
static void tb_set_volume(int v) {
    AudioMixer::SetMasterVolume(v);
    if (Audio::IsAvailable()) Audio::SetMasterVolume(v);
    if (v > 0 && AudioMixer::GetMasterMute()) {
        AudioMixer::SetMasterMute(false);
        if (Audio::IsAvailable()) Audio::SetMuted(false);
        UIConfig::SetInt("audio.muted", 0, true);
    }
}
static void tb_keep_volume() {   // the drag ended
    const int v = AudioMixer::GetMasterVolume();
    UIConfig::SetInt("audio.master_volume", v, true);
    AudioDevices::RememberVolume(v);
}
static void tb_toggle_mute() {
    const bool m = !AudioMixer::GetMasterMute();
    AudioMixer::SetMasterMute(m);
    if (Audio::IsAvailable()) Audio::SetMuted(m);
    UIConfig::SetInt("audio.muted", m ? 1 : 0, true);
}

void Taskbar::VolumePopupSet(bool open){
    if (volume_popup_open == open) return;
    volume_popup_open = open;
    volume_popup_anim_opening = open;
    volume_popup_anim_start_ms = Timer::GetRealMs();
    if (!open) volume_slider_dragging = false;
}

void Taskbar::Init(int sw,int sh){
    screen_width=sw; screen_height=sh;
    // Floating-bar layout: 14 px side margin, 10 px bottom gap.  The
    // wallpaper is visible behind the bar's rounded corners, giving it
    // a modern "dock" look while still keeping a stable y_pos so the
    // window manager can reserve space.
    y_pos = sh - TASKBAR_HEIGHT - 10;
    start_menu_open=false;
    hover_button=-1;
    ReloadFromConfig();
    clock_h=12; clock_m=0;
    // seed date cache; clock_last_update_ms=0 forces an immediate rtc read on
    // the first Update() so the bar shows real time without a 1s lag.
    clock_mon=1; clock_dom=1; clock_year=1970;
    clock_last_update_ms=0;
    battery_pct=100; wifi_connected=false; wifi_strength=0; volume_pct=75;
    volume_popup_open=false; volume_slider_dragging=false;
    volume_slider_val = AudioMixer::GetMasterVolume();
    search_active=false; search_buf[0]=0; search_len=0;
    search_cursor_t0_ms = Timer::GetRealMs();

    start_menu_anim_start_ms = 0;
    start_menu_anim_opening = false;
    start_menu_phase = 0.0f;
    volume_popup_anim_start_ms = 0;
    volume_popup_anim_opening = false;
    volume_popup_phase = 0.0f;
    pinned_hover_target = -1;
    pinned_anim_last_ms = 0;
    for (int i = 0; i < 8; i++) { pinned_hover_phase[i] = 0.0f; pinned_launch_ms[i] = 0; }
}

static int mbar_h() { return Theme::Active() ? Theme::BarBox(Taskbar::screen_width, Taskbar::screen_height).h : MBAR_H; }
int Taskbar::GetHeight(){ if (Theme::Active()) return Theme::ShellInsets().b; return UIStyle::Modern() ? MDOCK_H + MDOCK_BOTTOM : TASKBAR_HEIGHT + 10; }
int Taskbar::TopInset(){ if (Theme::Active()) return Theme::ShellInsets().t; return UIStyle::Modern() ? MBAR_H : 0; }
void Taskbar::ApplyDesktopArea(){
    if (Theme::Active()) {
        Theme::Box a = Theme::WorkArea(screen_width, screen_height);
        WindowManager::SetDesktopArea(a.x, a.y, a.w, a.h);
        return;
    }
    int top = TopInset();
    WindowManager::SetDesktopArea(0, top, screen_width, screen_height - top - GetHeight());
}
int Taskbar::GetY(){ return y_pos; }

void Taskbar::SetClock(int h,int m){ clock_h=h; clock_m=m; }
void Taskbar::SetBattery(int p){ battery_pct=p; }
void Taskbar::SetWiFiConnected(bool c,int s){ wifi_connected=c; wifi_strength=s; }
void Taskbar::SetVolume(int p){ volume_pct=p; }

// Taskbar geometry helpers (floating-bar layout)
//   The bar is rendered as a rounded "card" inset from the screen
//   edges so the wallpaper shows through.  All sub-renderers compute
//   their positions from these helpers, never from raw screen edges.
static inline int tb_bar_x()  { return 14; }
static inline int tb_bar_w()  { return Taskbar::screen_width - 28; }
static inline int tb_bar_y()  { return Taskbar::y_pos; }
static inline int tb_bar_h()  { return TASKBAR_HEIGHT; }
static inline int tb_bar_r()  { return TASKBAR_HEIGHT / 2 - 4; }       // pill-ish

// y where a taskbar popup of height h floats just off the bar: above it when the
// bar is docked at the bottom, below it when docked at the top. `lift` is an
// optional open-animation slide (px) that always eases toward the bar. used by
// both render and hit-test so the two stay in lockstep at either dock.
static inline int tb_popup_y(int h, int gap, int lift){
    if(Taskbar::cfg_position_top)
        return Taskbar::y_pos + TASKBAR_HEIGHT + gap - lift;
    return Taskbar::y_pos - h - gap + lift;
}

// start menu / volume popup origins. classic floats them off the bar; modern
// drops them down from the menu bar (the logo, and the speaker icon). render,
// hit-test and drag all go through these so they stay in lockstep.
static int mbar_vol_cx();
static void tb_start_menu_xy(int h, int lift, int& x, int& y){
    if(UIStyle::Modern()){ x = 8; y = MBAR_H + 6 - lift;
        if (Theme::Active()) { y = mbar_y() > 0 ? mbar_y() - h - 6 + lift : mbar_h() + 6 - lift; x = Theme::ShellInsets().l + 8; }
        return; }
    x = tb_bar_x() + 6;
    y = tb_popup_y(h, 8, lift);
}

// Quick-launch pinned apps.  Order = leftmost first.  Letter is the
// 1-char glyph drawn in the icon (mirrors the start menu's coding so
// the colour palette stays consistent).
struct PinnedApp {
    const char* name;
    char        glyph;
    uint32_t    colour;
    void      (*launch)();
};
static const PinnedApp tb_pinned[] = {
    { "Files",    'F', 0xFFF39C12, &DesktopEnvironment::LaunchFileBrowser },
    { "Terminal", 'T', 0xFF2ECC71, &DesktopEnvironment::LaunchTerminal    },
    { "Editor",   'E', 0xFFE74C3C, &DesktopEnvironment::LaunchTextEditor  },
    { "Browser",  'B', 0xFF3498DB, &DesktopEnvironment::LaunchBrowser     },
    { "Clock",    'C', 0xFFFF9F0A, &DesktopEnvironment::LaunchClock       },   // (clock-sn)
    { "Store",    'S', 0xFF0A84FF, &DesktopEnvironment::LaunchStore       },
    { "Alpine",   'A', 0xFF0D597F, &DesktopEnvironment::LaunchAlpine      },   // linux vm
};
static const int TB_PINNED_COUNT = (int)(sizeof(tb_pinned)/sizeof(tb_pinned[0]));
// does this window belong to that pinned app? by app, not first letter: the browser tile
// is firefox, and the alpine terminal shares the terminal's icon.
static bool tb_pin_owns(int pin, const Window* w){
    if (w->state == WIN_CLOSED) return false;
    int want = AppIcons::IdForName(tb_pinned[pin].name);
    int have = w->app_icon >= 0 ? w->app_icon : AppIcons::IdForName(w->title);
    if (want == AppIcons::BROWSER && have == AppIcons::FIREFOX) return true;
    if (want != have) return false;
    if (want == AppIcons::TERMINAL) return (w->title[0] == 'A') == (tb_pinned[pin].glyph == 'A');
    return true;
}
static const int TB_PIN_SZ       = 30;
static const int TB_PIN_GAP      = 6;
static inline int tb_pin_strip_x(){ return tb_bar_x() + 56; }       // right of K button
static inline int tb_pin_strip_w(){ return TB_PINNED_COUNT * TB_PIN_SZ + (TB_PINNED_COUNT-1)*TB_PIN_GAP; }
static inline int tb_search_x()  { return tb_pin_strip_x() + tb_pin_strip_w() + 12; }
static inline int tb_search_w()  { return 200; }

// Right cluster widths (packed from bar_right inward).
//   [ ... gap ... | bell | net | vol | bat | clock+date ]
static const int TB_CLUSTER_PAD       = 10;
static const int TB_BELL_W            = 26;
static const int TB_NET_W             = 26;
static const int TB_VOL_W             = 26;
static const int TB_BAT_W             = 30;
static const int TB_CLOCK_W           = 92;        // enough for "12:34 PM" + date
static inline int tb_cluster_right()  { return tb_bar_x() + tb_bar_w() - TB_CLUSTER_PAD; }
static inline int tb_clock_x()        { return tb_cluster_right() - TB_CLOCK_W; }
static inline int tb_bat_x()          { return tb_clock_x()    - TB_BAT_W - 6; }
static inline int tb_vol_x()          { return tb_bat_x()      - TB_VOL_W - 6; }
static inline int tb_net_x()          { return tb_vol_x()      - TB_NET_W - 6; }
static inline int tb_bell_x()         { return tb_net_x()      - TB_BELL_W - 6; }
// classic bar: numbered workspace boxes just left of the bell, none with one
// workspace
static const int TB_WS_BOX = 22;
static inline int tb_ws_w()           { int n = Workspaces::Count(); return n >= 2 ? n * TB_WS_BOX + 8 : 0; }
static inline int tb_ws_x()           { return tb_bell_x() - tb_ws_w(); }
static inline int tb_cluster_left()   { return tb_ws_x() - 4; }

// the modern dock's items: pinned apps, a divider, then one tile per open
// window. kind 0 = pinned, 1 = window, 2 = divider.
struct DockItem { int kind; int pin; int win_id; int icon; int x; int size; int y; };
// where the themed dock is (dock_build fills it)
struct DockGeom { int x, y, w, h; bool vert; };
static DockGeom g_dg = {0, 0, 0, 0, false};
static int mbar_y() { return Theme::Active() ? Theme::BarBox(Taskbar::screen_width, Taskbar::screen_height).y : 0; }
static int mbar_h();
static const int DOCK_MAX = 24;
// where each dock tile's magnification is heading, so IsAnimating can tell a
// glide in progress from a pointer resting over the dock.
static float g_dock_target[DOCK_MAX] = {0};
static int dock_build(DockItem* it, int& bg_x, int& bg_w, bool scaled);
static void dock_layout_themed(DockItem* it, int n, int& bg_x, int& bg_w, bool scaled);

static void tb_volume_popup_xy(int h, int lift, int& x, int& y){
    if(UIStyle::Modern()){ x = mbar_vol_cx() - 26; y = MBAR_H + 6 - lift;
        if (Theme::Active()) y = mbar_y() > 0 ? mbar_y() - h - 6 + lift : mbar_h() + 6 - lift;
        return; }
    x = tb_vol_x() - 52/2 + TB_VOL_W/2;
    y = tb_popup_y(h, 8, lift);
}

void Taskbar::RenderStartButton(){
    // K logo button, anchored to the floating bar's left edge.
    int btn_w = 44, btn_h = TASKBAR_HEIGHT - 10;
    int bx = tb_bar_x() + 6, by = y_pos + 5;
    // transparent start button: the boot emblem sits directly on the bar (no box).
    // only a faint translucent highlight on hover so there's still a hover cue.
    if (hover_button == 0) Graphics::FillRectAlpha(bx, by, btn_w, btn_h, 30, 0xFFFFFF);
    // the Kurono boot logo, the angular emblem from the splash screen, cropped to its
    // bounding box in logo_data and scaled to fill the button.
    const int LBX0 = 97, LBY0 = 80, LBW = 99, LBH = 141;   // emblem bbox
    int lh = btn_h - 8;
    int lw = (lh * LBW) / LBH;
    if (lw > btn_w - 8){ lw = btn_w - 8; lh = (lw * LBH) / LBW; }
    int lx = bx + (btn_w - lw) / 2;
    int ly = by + (btn_h - lh) / 2;
    for (int dy = 0; dy < lh; dy++){
        int sy = LBY0 + (dy * LBH) / lh;
        for (int dx = 0; dx < lw; dx++){
            int sx = LBX0 + (dx * LBW) / lw;
            uint32_t p = logo_data[sy * LOGO_WIDTH + sx];
            uint8_t a = (p >> 24) & 0xFF;
            if (a < 10) continue;
            if (a >= 250) Graphics::DrawPixel(lx + dx, ly + dy, p | 0xFF000000);
            else Graphics::BlendPixel(lx + dx, ly + dy, (p>>16)&0xFF, (p>>8)&0xFF, p&0xFF, a);
        }
    }
}

// Pinned quick-launch icons immediately after the K button.
static void tb_render_quick_launch(){
    int x = tb_pin_strip_x();
    int y = tb_bar_y() + (TASKBAR_HEIGHT - TB_PIN_SZ) / 2;
    // Walk the windows array directly (id != index - GetWindow(i) was wrong).
    Window* wlist = WindowManager::GetWindows();
    for (int i = 0; i < TB_PINNED_COUNT; i++) {
        // hover lift: scale [0..1] -> shrink rect by up to 2 px so the icon
        // visually pops without disturbing neighbours.
        float t = Taskbar::PinnedHoverPhase(i);
        int pop = (int)(t * 2.0f + 0.5f);
        // launch bounce: a spring pop on top of the hover lift, peaking ~+4px
        // just after launch then settling. driven off elapsed ms so it reads the
        // same at any frame rate.
        bool bouncing = false;
        uint32_t lms = Taskbar::PinnedLaunchMs(i);
        if (lms) {
            uint32_t e = Timer::GetRealMs() - lms;
            if (e < KSS::Motion::Window) {
                float s = Animation::SpringMs(e, KSS::Motion::Window);   // 0..~1 overshoot
                // bell-shaped pop: rises then returns to 0 by the end.
                float bell = s * (1.0f - (float)e / (float)KSS::Motion::Window);
                pop += (int)(bell * 5.0f + 0.5f);
                bouncing = true;
            }
        }
        // while this icon is mid hover-lift or launch-bounce, damage only its
        // tile (plus the max pop margin) so the present stays partial - a single
        // icon animating must not re-copy the whole framebuffer. the +8 margin
        // covers the largest pop (2px hover + 5px bounce, rounded).
        if (bouncing || t > 0.01f)
            Graphics::MarkDirty(x - 8, y - 8, TB_PIN_SZ + 16, TB_PIN_SZ + 18);
        int ix = x - pop;
        int iy = y - pop;
        int iw = TB_PIN_SZ + pop*2;
        int ih = TB_PIN_SZ + pop*2;
        Graphics::FillRoundedRect(ix, iy, iw, ih, 7, tb_pinned[i].colour);
        Graphics::FillRect(ix+1, iy+1, iw-2, 1, 0x55FFFFFF);
        // flat vector glyph in place of the old first-letter draw, inset a few
        // px so the tile color frames it.
        int gpad = iw / 6;
        AppIcons::Draw(AppIcons::IdForName(tb_pinned[i].name),
                       ix + gpad, iy + gpad, iw - gpad*2);

        // running indicator: any window whose title starts with the glyph.
        bool running = false;
        for (int wi = 0; wi < WM_MAX_WINDOWS && !running; wi++) {
            Window* w = &wlist[wi];
            if (tb_pin_owns(i, w))
                running = true;
        }
        if (running) {
            Graphics::FillRoundedRect(x + TB_PIN_SZ/2 - 4, y + TB_PIN_SZ + 1,
                                      8, 2, 1, 0xFFFFFFFF);
        }
        x += TB_PIN_SZ + TB_PIN_GAP;
    }
}

void Taskbar::RenderTaskButtons(){
    // Quick-launch pinned strip first (no-op if disabled).
    tb_render_quick_launch();

    // Search pill
    int sb_x = tb_search_x(), sb_w = tb_search_w();
    int sb_h = TASKBAR_HEIGHT - 14;
    int sb_y = y_pos + 7;
    uint32_t sb_bg = search_active ? 0xFF22223A : 0xFF1A1A2C;
    Graphics::FillRoundedRect(sb_x, sb_y, sb_w, sb_h, 14, sb_bg);
    if (search_active)
        Graphics::FillRoundedRect(sb_x, sb_y, sb_w, 1, 0, 0x80AABBFF);
    // magnifier icon
    int mag_x = sb_x + 14, mag_y = sb_y + sb_h/2;
    Graphics::DrawCircle(mag_x, mag_y, 5, 0xFF7878A0);
    Graphics::DrawLine(mag_x+4, mag_y+4, mag_x+7, mag_y+7, 0xFF7878A0);
    if (search_buf[0]) {
        Graphics::DrawString(sb_x + 28, sb_y + 6, search_buf, 0xFFE0E0F0, 0xFF000000);
    } else {
        Graphics::DrawString(sb_x + 28, sb_y + 6, "Search apps...", 0xFF606080, 0xFF000000);
    }
    // blinking cursor when active - driven by real time (~500ms period).
    if (search_active) {
        int cx = sb_x + 28 + search_len * 8;
        uint32_t dt = Timer::GetRealMs() - search_cursor_t0_ms;
        if (((dt / 500u) & 1u) == 0u)
            Graphics::FillRect(cx, sb_y + 5, 2, sb_h - 10, 0xFF5C8AFF);
    }

    // count visible windows for centering - walk array directly.
    int win_ids[WM_MAX_WINDOWS];
    int wcount = 0;
    Window* wlist = WindowManager::GetWindows();
    for(int i=0;i<WM_MAX_WINDOWS && wcount<WM_MAX_WINDOWS;i++){
        Window* w = &wlist[i];
        if(w->state!=WIN_CLOSED){
            win_ids[wcount++] = w->id;
        }
    }
    int bw = 40, gap = 4;
    int total_w = wcount * bw + (wcount > 1 ? (wcount-1)*gap : 0);
    int center = tb_bar_x() + tb_bar_w() / 2;
    int x = center - total_w / 2;
    int min_x = sb_x + sb_w + 12;
    int max_x = tb_cluster_left() - 8;
    if (x < min_x) x = min_x;

    int focused_id = WindowManager::GetFocusedIndex();
    for(int i=0;i<wcount;i++){
        Window* w = WindowManager::GetWindow(win_ids[i]);
        if(!w || w->state==WIN_CLOSED) continue;
        if (x + bw > max_x) break;                 // ran out of room
        bool focused = (focused_id == w->id);

        // eased hover: a soft rounded highlight fades in and the icon lifts
        // 2px, through the shared kss tween engine so the motion matches the
        // rest of the desktop (and keeps the render gate open mid-ease).
        bool hov = (Mouse::mx >= x && Mouse::mx < x + bw &&
                    Mouse::my >= y_pos && Mouse::my < y_pos + TASKBAR_HEIGHT);
        float ht = KSS::Anim::Float(KSS::Motion::Id((uint32_t)w->id, 0x40u),
                                    hov ? 1.0f : 0.0f,
                                    KSS::Motion::Micro, KSS::Motion::Std);
        int lift = (int)(ht * 2.0f + 0.5f);
        if(focused){
            Graphics::FillRoundedRect(x, y_pos+5, bw, TASKBAR_HEIGHT-10, 9, 0xFF23233F);
        } else if(ht > 0.01f){
            uint32_t hbg = Animation::LerpColor(COL_TASKBAR, 0xFF32324E,
                                                (int)(ht * 255.0f));
            Graphics::FillRoundedRect(x, y_pos+5, bw, TASKBAR_HEIGHT-10, 9, hbg);
        }

        // app icon - colored rounded square with a flat vector glyph. a pinned
        // app_icon (wayland set_app_id, survives page-title changes) wins over
        // the title-derived id.
        int gid = (w->app_icon >= 0) ? w->app_icon : AppIcons::IdForName(w->title);
        unsigned int ic = WindowTileColor(w->title);
        // firefox: dark night-sky tile so the orange fox mark pops.
        if(gid == AppIcons::FIREFOX) ic = 0xFF14103C;

        // the window manager's minimize landing / restore press squashes and
        // springs the tile about its centre and flashes it.
        int tw = bw-12, th = TASKBAR_HEIGHT-20;
        int tx = x+6, ty = y_pos+10 - lift;
        int sx_q8 = 256, sy_q8 = 256, flash = 0;
        if (WindowManager::TaskbarCatch(w->id, tx, ty, tw, th, sx_q8, sy_q8, flash)) {
            int nw = (tw * sx_q8) >> 8, nh = (th * sy_q8) >> 8;
            tx += (tw - nw) / 2; ty += (th - nh) / 2;
            tw = nw; th = nh;
        }
        Graphics::FillRoundedRect(tx, ty, tw, th, 5, ic);
        int tile = th < tw ? th : tw;
        int gpad = tile / 6;
        AppIcons::Draw(gid, tx + (tw - tile) / 2 + gpad, ty + (th - tile) / 2 + gpad, tile - gpad*2);
        if (flash > 0) Graphics::FillRectAlpha(tx, ty, tw, th, (uint8_t)flash, 0xFFFFFFFFu);

        // dock-style state indicator: focused = a wide accent pill, other open
        // windows = a small dot (dimmed when minimized).
        if(focused){
            Graphics::FillRoundedRect(x + bw/2 - 8, y_pos+TASKBAR_HEIGHT-5, 16, 3, 2, COL_START_BTN);
        } else {
            unsigned int dot = (w->state==WIN_MINIMIZED) ? 0xFF4A4A66 : 0xFF8A8AB0;
            Graphics::FillRoundedRect(x + bw/2 - 2, y_pos+TASKBAR_HEIGHT-5, 4, 3, 2, dot);
        }

        x += bw + gap;
    }
}

uint32_t Taskbar::WindowTileColor(const char* title){
    if (UIStyle::Modern()) return MDraw::AppTileColor(AppIcons::IdForName(title));
    unsigned int ic = 0xFF3498DB;
    char c0 = title[0];
    if(c0=='T') ic = 0xFF2ECC71;
    else if(c0=='F') ic = 0xFFF39C12;
    else if(c0=='C' && title[1]=='o') ic = 0xFF5C8AFF;
    else if(c0=='C') ic = 0xFF9B59B6;
    else if(c0=='S') ic = 0xFF607D8B;
    else if(c0=='E') ic = 0xFFE74C3C;
    else if(c0=='B') ic = 0xFF3498DB;
    else if(c0=='M') ic = 0xFFE91E63;
    return ic;
}

bool Taskbar::DockThing(int i, const char** name, int* x, int* y, int* size, bool* running) {
    if (!UIStyle::Modern()) return false;
    DockItem it[DOCK_MAX];
    int bg_x, bg_w;
    const int n = dock_build(it, bg_x, bg_w, true);
    if (i < 0 || i >= n) return false;
    *name = ""; *running = it[i].kind == 1;
    if (it[i].kind == 0) *name = tb_pinned[it[i].pin].name;
    else if (it[i].kind == 3) *name = LinuxSettings::DockAppName(it[i].pin);
    else if (it[i].kind == 1) { Window* w = WindowManager::GetWindow(it[i].win_id); if (w) *name = w->title; }
    *x = it[i].x; *y = it[i].y; *size = it[i].size;
    return true;
}

bool Taskbar::WindowTileRect(int win_id, int& tx, int& ty, int& tw, int& th){
    if (UIStyle::Modern()) {
        DockItem it[DOCK_MAX];
        int bg_x, bg_w;
        int n = dock_build(it, bg_x, bg_w, true);
        for (int i = 0; i < n; i++) {
            if (it[i].kind != 1 || it[i].win_id != win_id) continue;
            tw = th = it[i].size;
            tx = it[i].x;
            ty = it[i].y;
            return true;
        }
        return false;
    }
    // mirrors the window-button layout in Render() and HandleClick().
    int wcount = 0, slot = -1;
    Window* wlist = WindowManager::GetWindows();
    for(int i=0;i<WM_MAX_WINDOWS;i++){
        if(wlist[i].state==WIN_CLOSED) continue;
        if(wlist[i].id==win_id) slot = wcount;
        wcount++;
    }
    if(slot < 0) return false;
    int bw = 40, gap = 4;
    int total_w = wcount * bw + (wcount > 1 ? (wcount-1)*gap : 0);
    int center = tb_bar_x() + tb_bar_w() / 2;
    int x = center - total_w / 2;
    int min_x = tb_search_x() + tb_search_w() + 12;
    int max_x = tb_cluster_left() - 8;
    if (x < min_x) x = min_x;
    x += slot * (bw + gap);
    if (x + bw > max_x) return false;
    tx = x + 6; ty = y_pos + 10;
    tw = bw - 12; th = TASKBAR_HEIGHT - 20;
    return true;
}

//  modern style: menu bar + floating dock

static const char* const k_dow[7]  = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
static const char* const k_mon[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                       "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
static const float MBAR_TEXT_PX = 15.5f;           // ~13 px em, macos menu bar size

static float mfsqrt(float v){
    if (!(v > 0.0f)) return 0.0f;
    union { float f; uint32_t u; } c; c.f = v; c.u = 0x1fbd1df5u + (c.u >> 1);
    float x = c.f;
    for (int i = 0; i < 3; i++) x = 0.5f * (x + v / x);
    return x;
}

// anti-aliased arc on the right side of (cx, cy): the speaker's sound waves.
static void m_arc(int cx, int cy, float r, float thick, uint32_t c, int alpha){
    int R = (int)(r + thick) + 1;
    for (int y = cy - R; y <= cy + R; y++)
        for (int x = cx; x <= cx + R; x++) {
            float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
            if (dx <= 0.0f || (dy < 0 ? -dy : dy) > dx * 1.15f) continue;
            float d = mfsqrt(dx * dx + dy * dy) - r;
            if (d < 0) d = -d;
            float cov = thick * 0.5f + 0.5f - d;
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            MDraw::RoundRect(x, y, 1, 1, 0, c, (int)(alpha * cov));
        }
}

// menu bar layout, right to left: clock, control center, battery, volume,
// network. shared by render and hit-test.
struct MBarLayout { int clock_x, clock_w, cc_x, bat_x, vol_x, net_x, dnd_x, dnd_w, mag_x, mag_w, search_x; };
// clock.24h (settings: language & region), read at most once a second.
static bool mbar_24h(){
    static bool v = false;
    static uint32_t at = 0;
    uint32_t now = Timer::GetRealMs();
    if(at == 0 || now - at > 1000u){ at = now ? now : 1; v = UIConfig::Bool("clock.24h", false); }
    return v;
}
static void mbar_clock_text(char* out, int mx){
    if(mbar_24h()){
        int h = Taskbar::ClockHour24();
        char hh[4]; hh[0] = (char)('0' + h / 10); hh[1] = (char)('0' + h % 10); hh[2] = 0;
        char m2[4]; m2[0] = (char)('0' + Taskbar::ClockMinute() / 10); m2[1] = (char)('0' + Taskbar::ClockMinute() % 10); m2[2] = 0;
        char d2[4]; int_to_str(Taskbar::ClockDom(), d2, 4);
        out[0] = 0;
        int dw2 = Taskbar::ClockDow(); if (dw2 < 0 || dw2 > 6) dw2 = 0;
        int mo2 = Taskbar::ClockMon() - 1; if (mo2 < 0 || mo2 > 11) mo2 = 0;
        sapp(out, k_dow[dw2], mx); sapp(out, " ", mx); sapp(out, d2, mx); sapp(out, " ", mx);
        sapp(out, k_mon[mo2], mx); sapp(out, "   ", mx); sapp(out, hh, mx); sapp(out, ":", mx);
        sapp(out, m2, mx);
        return;
    }
    int h12 = Taskbar::ClockHour12();
    char tb[8]; int_to_str(h12, tb, 8);
    char mm[4]; mm[0] = (char)('0' + Taskbar::ClockMinute() / 10); mm[1] = (char)('0' + Taskbar::ClockMinute() % 10); mm[2] = 0;
    char dom[4]; int_to_str(Taskbar::ClockDom(), dom, 4);
    out[0] = 0;
    int dw = Taskbar::ClockDow(); if (dw < 0 || dw > 6) dw = 0;
    int mo = Taskbar::ClockMon() - 1; if (mo < 0 || mo > 11) mo = 0;
    sapp(out, k_dow[dw], mx); sapp(out, " ", mx); sapp(out, dom, mx); sapp(out, " ", mx);
    sapp(out, k_mon[mo], mx); sapp(out, "   ", mx); sapp(out, tb, mx); sapp(out, ":", mx);
    sapp(out, mm, mx); sapp(out, Taskbar::ClockHour24() < 12 ? " AM" : " PM", mx);
}
static MBarLayout mbar_layout(){
    MBarLayout L;
    char clk[40]; mbar_clock_text(clk, 40);
    L.clock_w = FontTTF::MeasureText(MBAR_TEXT_PX, clk);
    L.clock_x = Taskbar::screen_width - 14 - L.clock_w;
    if (Theme::Active() && Theme::Cur().bar == Theme::Bar::Words) L.clock_x -= 8;
    if (Theme::Active() && Theme::Cur().bar == Theme::Bar::Islands) L.clock_x -= 10;
    L.cc_x    = L.clock_x - 14 - 18;
    // do not disturb: a moon just left of the control center while it is on
    int left = L.cc_x;
    L.dnd_x = 0; L.dnd_w = 0;
    if (NotificationManager::DoNotDisturb()) { L.dnd_w = 18; L.dnd_x = left - 14 - L.dnd_w; left = L.dnd_x; }
    // magnifier: a small lens and the zoom percent while it is on. the slot has a
    // fixed width (room for 1600%), so the icons to its left do not shift while
    // the zoom eases from one value to the next.
    L.mag_x = 0; L.mag_w = 0;
    // only while it does something: unavailable setups (scale, outputs) show nothing
    if (Magnifier::IsOn() && (Magnifier::Active() || Magnifier::ZoomPct() <= 100)) { L.mag_w = 20 + FontTTF::MeasureText(MBAR_TEXT_PX, "1600%"); L.mag_x = left - 14 - L.mag_w; left = L.mag_x; }
    L.bat_x   = left - 14 - 25;
    // no battery source: no battery icon, the volume moves up
    L.vol_x   = Battery::Present() ? L.bat_x - 12 - 20 : left - 14 - 20;
    L.net_x   = L.vol_x - 12 - 18;
    L.search_x = L.net_x - 14 - 18;
    return L;
}
static int mbar_vol_cx(){ MBarLayout L = mbar_layout(); return L.vol_x + 10; }

// workspace dots: one per workspace, in the middle of the bar. none with a
// single workspace. x0 is the left edge of the first dot's slot.
static const int WS_DOT_PITCH = 18;
static int mbar_ws_layout(int& x0){
    int n = Workspaces::Count();
    if (n < 2) { x0 = 0; return 0; }
    x0 = Taskbar::screen_width / 2 - (n * WS_DOT_PITCH) / 2;
    return n;
}
// a click on the dots; returns the workspace index or -1.
static int mbar_ws_hit(int mx, int my){
    int x0;
    int n = mbar_ws_layout(x0);
    if (!n || my < mbar_y() || my >= mbar_y() + mbar_h() || mx < x0 - 2 || mx >= x0 + n * WS_DOT_PITCH + 2) return -1;
    int i = (mx - x0) / WS_DOT_PITCH;
    return i < 0 ? 0 : (i >= n ? n - 1 : i);
}

// the themed dock: shape and edge from the theme. rail and shelf span their edge,
// the others hug their icons; a side dock stacks them.
static void dock_metrics(int& pad, int& gap) {
    switch (Theme::Cur().dock) {
        case Theme::Dock::Bare:  pad = 10; gap = 24; break;
        case Theme::Dock::Rail:  pad = 12; gap = 8; break;
        case Theme::Dock::Shelf: pad = 16; gap = 8; break;
        case Theme::Dock::Tray:  pad = 14; gap = 8; break;
        default:                 pad = 12; gap = 8; break;
    }
}
static void dock_layout_themed(DockItem* it, int n, int& bg_x, int& bg_w, bool scaled) {
    const Theme::Def& d = Theme::Cur();
    const Theme::Box box = Theme::DockBox(Taskbar::screen_width, Taskbar::screen_height);
    const bool vert = d.dock_edge != Theme::Edge::Bottom;
    const bool rail = d.dock == Theme::Dock::Rail, shelf = d.dock == Theme::Dock::Shelf;
    int pad, gap;
    dock_metrics(pad, gap);
    int base = d.dock_size;
    if (rail && d.dock_width >= 60) gap = 20;             // room for a label under each
    int total = 0;
    for (int pass = 0; pass < 2; pass++) {
        total = 0;
        for (int i = 0; i < n; i++) {
            float sc = scaled && d.dock_magnify && !vert ? 1.0f + Taskbar::DockScale(i) : 1.0f;
            it[i].size = it[i].kind == 2 ? 1 : (int)(base * sc + 0.5f);
            total += it[i].size + (i ? gap : 0);
        }
        // too many tiles: shrink them to fit the edge
        int room = (vert ? box.h : box.w) - 2 * pad - 16;
        if (pass || total <= room || n <= 0) break;
        base = (base * room) / total;
        if (base < 24) base = 24;
        if (gap > 8) gap = 8;
    }
    g_dg.vert = vert;
    if (!vert) {
        g_dg.w = shelf || rail ? box.w : total + 2 * pad + (d.dock == Theme::Dock::Tray ? 8 : 4);
        g_dg.x = box.x + (box.w - g_dg.w) / 2;
        g_dg.h = base + (d.dock == Theme::Dock::Bare ? 16 : d.dock == Theme::Dock::Shelf ? 16 : 18);
        g_dg.y = box.y + box.h - g_dg.h;
        if (d.dock == Theme::Dock::Pill) g_dg.y -= 6;
        int x = shelf ? g_dg.x + pad : g_dg.x + (g_dg.w - total) / 2;
        for (int i = 0; i < n; i++) {
            it[i].x = x; x += it[i].size + gap;
            it[i].y = g_dg.y + g_dg.h - (g_dg.h - base) / 2 - it[i].size;
        }
    } else {
        g_dg.w = rail ? box.w : base + 20;
        g_dg.h = rail ? box.h : total + 2 * pad + 4;
        g_dg.y = box.y + (box.h - g_dg.h) / 2;
        g_dg.x = d.dock_edge == Theme::Edge::Left ? box.x : box.x + box.w - g_dg.w;
        if (d.dock == Theme::Dock::Pill || d.dock == Theme::Dock::Bare)
            g_dg.x += d.dock_edge == Theme::Edge::Left ? (box.w - g_dg.w) / 2 : -(box.w - g_dg.w) / 2;
        int y = rail ? g_dg.y + pad : g_dg.y + (g_dg.h - total) / 2;
        for (int i = 0; i < n; i++) {
            it[i].y = y; y += it[i].size + gap;
            it[i].x = g_dg.x + (g_dg.w - it[i].size) / 2;
        }
    }
    bg_x = g_dg.x;
    bg_w = g_dg.w;
}
// the tile under the pointer, or -1
static int dock_hit(const DockItem* it, int n, int mx, int my) {
    int pad, gap;
    dock_metrics(pad, gap);
    for (int i = 0; i < n; i++) {
        if (it[i].kind == 2) continue;
        if (g_dg.vert) {
            if (mx >= g_dg.x && mx < g_dg.x + g_dg.w && my >= it[i].y - gap / 2 && my < it[i].y + it[i].size + gap / 2) return i;
        } else if (my >= g_dg.y - 4 && my < g_dg.y + g_dg.h && mx >= it[i].x - gap / 2 && mx < it[i].x + it[i].size + gap / 2) return i;
    }
    return -1;
}
static bool dock_over(int mx, int my) {
    return mx >= g_dg.x && mx < g_dg.x + g_dg.w && my >= g_dg.y && my < g_dg.y + g_dg.h;
}

static int dock_build(DockItem* it, int& bg_x, int& bg_w, bool scaled){
    int n = 0;
    for (int i = 0; i < TB_PINNED_COUNT && n < DOCK_MAX; i++) {
        // linux turned off in settings: no Alpine tile
        if (tb_pinned[i].launch == &DesktopEnvironment::LaunchAlpine && !LinuxSettings::ShowLinuxTile()) continue;
        it[n].kind = 0; it[n].pin = i; it[n].win_id = -1;
        it[n].icon = AppIcons::IdForName(tb_pinned[i].name); n++;
    }
    // guest apps pinned in settings > linux, kind 3 (pin = their index)
    for (int i = 0; i < LinuxSettings::DockAppCount() && n < DOCK_MAX; i++) {
        it[n].kind = 3; it[n].pin = i; it[n].win_id = -1;
        it[n].icon = AppIcons::GENERIC; n++;   // guest names would match native prefixes
    }
    Window* wl = WindowManager::GetWindows();
    bool any = false;
    for (int i = 0; i < WM_MAX_WINDOWS; i++) if (wl[i].state != WIN_CLOSED) { any = true; break; }
    if (any && n < DOCK_MAX) { it[n].kind = 2; it[n].pin = -1; it[n].win_id = -1; it[n].icon = -1; n++; }
    for (int i = 0; i < WM_MAX_WINDOWS && n < DOCK_MAX; i++) {
        if (wl[i].state == WIN_CLOSED || wl[i].id == EmojiPicker::WindowId() ||
            wl[i].id == ClipboardUI::WindowId()) continue;
        it[n].kind = 1; it[n].pin = -1; it[n].win_id = wl[i].id;
        it[n].icon = wl[i].app_icon >= 0 ? wl[i].app_icon : AppIcons::IdForName(wl[i].title); n++;
    }
    int total = MDOCK_PAD * 2;
    for (int i = 0; i < n; i++) {
        float sc = scaled ? 1.0f + Taskbar::DockScale(i) : 1.0f;
        it[i].size = it[i].kind == 2 ? 1 : (int)(MDOCK_ICON * sc + 0.5f);
        total += it[i].size + (i ? MDOCK_GAP : 0);
    }
    bg_w = total;
    bg_x = (Taskbar::screen_width - total) / 2;
    int x = bg_x + MDOCK_PAD;
    for (int i = 0; i < n; i++) { it[i].x = x; x += it[i].size + MDOCK_GAP; it[i].y = Taskbar::y_pos + MDOCK_PAD + MDOCK_ICON - it[i].size; }
    if (Theme::Active()) dock_layout_themed(it, n, bg_x, bg_w, scaled);
    return n;
}

static void m_logo(int x, int y, int h, uint32_t c = 0xFFF2F3F8){
    const int LBX0 = 97, LBY0 = 80, LBW = 99, LBH = 141;   // emblem bbox in logo_data
    int lw = (h * LBW) / LBH;
    for (int dy = 0; dy < h; dy++){
        int sy = LBY0 + (dy * LBH) / h;
        for (int dx = 0; dx < lw; dx++){
            int sx = LBX0 + (dx * LBW) / lw;
            uint32_t p = logo_data[sy * LOGO_WIDTH + sx];
            uint8_t a = (p >> 24) & 0xFF;
            if (a < 10) continue;
            Graphics::BlendPixel(x + dx, y + dy, (c >> 16) & 255, (c >> 8) & 255, c & 255, a);
        }
    }
}

// themed bar and dock fills. an opaque Graphics::FillRect marks new damage, and
// marks made while drawing come back every frame.
static void theme_fill(int x, int y, int w, int h, uint32_t c) { MDraw::RoundRect(x, y, w, h, 0, c, 255); }
static void theme_fill_a(int x, int y, int w, int h, uint8_t a, uint32_t c) {
    if (a == 255) theme_fill(x, y, w, h, c);
    else Graphics::FillRectAlpha(x, y, w, h, a, c);
}

static int g_dock_box[4];         // what the dock marks
static bool g_wp_force_full = false;   // see desk_wallpaper_needs_full
void Taskbar::RenderMenuBar(){
    const int sw = screen_width;
    const bool themed = Theme::Active();
    const int bh = mbar_h(), by0 = mbar_y();
    if (themed && !bh) return;
    Window* fw = WindowManager::GetFocusedWindow();
    const char* app = (fw && fw->state != WIN_MINIMIZED) ? fw->title : "Kurono";
    MBarLayout L = mbar_layout();
    uint32_t ink = 0xFFE8EAF2, textc = 0xFFF2F3F8, hole = 0xFF0E0F17;
    int cy = by0 + bh / 2, ty = by0 + 5, lx = 0;
    if (!themed) {
        // translucent bar over the wallpaper with a hairline underneath.
        Graphics::FillRectAlpha(0, 0, sw, MBAR_H, 150, 0xFF0E0F17);
        Graphics::FillRectAlpha(0, MBAR_H - 1, sw, 1, 40, 0xFFFFFFFF);
        if (start_menu_open) MDraw::RoundRect(6, 3, 34, MBAR_H - 6, 6, 0xFFFFFFFF, 40);
        m_logo(15, 6, MBAR_H - 12);
    } else {
        const Theme::Colors& C = Theme::C();
        const Theme::Bar shape = Theme::Cur().bar;
        ink = textc = Theme::Opaque(shape == Theme::Bar::Words ? C.labelInk : C.text);
        hole = Theme::Opaque(C.panel);
        uint32_t pc = Theme::Opaque(C.panel);
        const uint32_t ln = Theme::Opaque(C.line);
        int pa = Theme::Alpha(C.panel);
        if (Theme::Cur().bar_fill) { pc = hole = Theme::Cur().bar_fill; pa = 255; }
        if (Theme::Cur().bar_ink) ink = textc = Theme::Cur().bar_ink;
        ty = by0 + (bh - 18) / 2;
        if (shape == Theme::Bar::Islands) {
            const int ih = bh - 6, iy = by0 + 5;
            cy = iy + ih / 2;
            ty = iy + (ih - 18) / 2;
            lx = 10;
            int lw = 50 + FontTTF::MeasureText(MBAR_TEXT_PX, app, true) + 16;
            theme_surface(8, iy, lw, ih, ih / 2);
            theme_surface(L.search_x - 14, iy, sw - 8 - (L.search_x - 14), ih, ih / 2);
            int x0, n = mbar_ws_layout(x0);
            if (n) theme_surface(x0 - 10, iy, n * WS_DOT_PITCH + 20, ih, ih / 2);
        } else if (shape != Theme::Bar::Words) {
            theme_fill_a(0, by0, sw, bh, (uint8_t)pa, pc);
            const bool low = shape == Theme::Bar::Bottom;
            if (Theme::Cur().depth == Theme::Depth::Hard) theme_fill(0, low ? by0 : by0 + bh - 2, sw, 2, Theme::Opaque(C.edge));
            else theme_fill_a(0, low ? by0 : by0 + bh - 1, sw, 1, (uint8_t)Theme::Alpha(C.line), ln);
        } else {
            lx = 8;
        }
        if (Theme::Cur().bar_stripe) {
            static const uint32_t kStripe[6] = { 0xFFE4322B, 0xFF0A63D6, 0xFFFFC400, 0xFF0C9461, 0xFF8A45BC, 0xFFF26A1B };
            for (int i = 0; i < 6; i++)
                theme_fill(sw * i / 6, by0 + bh - 4, sw * (i + 1) / 6 - sw * i / 6, 4, kStripe[i]);
        }
        if (start_menu_open) MDraw::RoundRect(lx + 6, cy - bh / 2 + 6, 34, bh - 12, 6, ink, 40);
        m_logo(lx + 15, cy - 8, 16, ink);
    }
    FontTTF::DrawText(lx + 50, ty, MBAR_TEXT_PX, app, textc, true);

    // network: four rising bars (ethernet shows them all lit)
    {
        bool up = WiFi::IsLinkUp();
        int bars = WiFi::DetectedLink() == WiFi::LINK_ETHERNET ? 4 : WiFi::SignalBars();
        for (int i = 0; i < 4; i++) {
            int bh = 4 + i * 3;
            int a = (up && i < bars) ? 255 : 70;
            MDraw::RoundRect(L.net_x + i * 5, cy + 6 - bh, 3, bh, 1, ink, a);
        }
    }
    // search: a magnifier left of the network bars (super+space)
    SearchPanel::DrawGlyph(L.search_x, cy - 8, 17, ink, hole);
    // volume: speaker with sound waves
    {
        const int level = AudioMixer::GetMasterVolume();
        bool muted = AudioMixer::GetMasterMute() || level <= 0;
        int vx = L.vol_x, a = muted ? 110 : 255;
        MDraw::RoundRect(vx, cy - 3, 4, 6, 1, ink, a);
        for (int k = 0; k < 5; k++) MDraw::RoundRect(vx + 4 + k, cy - 3 - k, 1, 6 + 2 * k, 0, ink, a);
        if (!muted) { m_arc(vx + 9, cy, 4.0f, 1.4f, ink, 255); if (level > 50) m_arc(vx + 9, cy, 7.5f, 1.4f, ink, 200); }
        else Graphics::DrawLine(vx + 11, cy - 4, vx + 18, cy + 4, 0xFFFF6B6B);
    }
    // battery (only when a battery source reports one)
    if (Battery::Present()) {
        int bx = L.bat_x, by = cy - 6;
        MDraw::RoundOutline(bx, by, 22, 12, 3, ink, 170);
        MDraw::RoundRect(bx + 23, by + 4, 2, 4, 1, ink, 170);
        int fill = (battery_pct * 18) / 100; if (fill < 2) fill = 2;
        MDraw::RoundRect(bx + 2, by + 2, fill, 8, 2, battery_pct > 20 ? ink : 0xFFFF6B6B, 255);
        if (Battery::GetState() == Battery::S_CHARGING) {
            // a small bolt over the fill
            Graphics::DrawLine(bx + 12, by + 1, bx + 8, by + 6, 0xFF1C1C1E);
            Graphics::DrawLine(bx + 8, by + 6, bx + 13, by + 6, 0xFF1C1C1E);
            Graphics::DrawLine(bx + 13, by + 6, bx + 9, by + 11, 0xFF1C1C1E);
        }
    }
    // control center: two stacked toggles
    {
        int x = L.cc_x;
        MDraw::RoundRect(x, cy - 7, 18, 6, 3, ink, 120); MDraw::Circle(x + 13, cy - 4, 3, ink, 255);
        MDraw::RoundRect(x, cy + 1, 18, 6, 3, ink, 120); MDraw::Circle(x + 5,  cy + 4, 3, ink, 255);
    }
    // do not disturb: a moon while it is on, with the unseen count on it
    if (L.dnd_w) {
        int mcx = L.dnd_x + 8;
        MDraw::Circle(mcx, cy, 6, ink, 255);
        MDraw::Circle(mcx + 3, cy - 3, 5, hole, 255);
        int unseen = NotificationManager::UnseenCount();
        if (unseen > 0) {
            int bx = L.dnd_x + 15, by = cy - 6;
            MDraw::Circle(bx, by, 5, 0xFFFF6B6B, 255);
            char bn[4];
            if (unseen > 9) { bn[0] = '9'; bn[1] = '+'; bn[2] = 0; }
            else { bn[0] = (char)('0' + unseen); bn[1] = 0; }
            int bw = FontTTF::MeasureText(9.0f, bn);
            FontTTF::DrawText(bx - bw / 2, by - 5, 9.0f, bn, 0xFFFFFFFF, true);
        }
    }
    // magnifier: lens glyph + zoom percent (the spring's current value)
    if (L.mag_w) {
        int gx = L.mag_x, gy = cy - 6;
        MDraw::RoundOutline(gx, gy, 11, 11, 5, ink, 255);
        Graphics::DrawLine(gx + 9, gy + 9, gx + 14, gy + 14, ink);
        Graphics::DrawLine(gx + 10, gy + 9, gx + 15, gy + 14, ink);
        char zb[12]; int_to_str(Magnifier::CurrentZoomPct(), zb, 12);
        sapp(zb, "%", 12);
        FontTTF::DrawText(L.mag_x + 20, ty, MBAR_TEXT_PX, zb, textc);
    }
    // workspace dots: the current one filled and larger, the others small, a
    // brighter small dot when that workspace holds windows
    uint32_t ws_sig = 0;
    {
        int x0;
        int n = mbar_ws_layout(x0);
        int hov = mbar_ws_hit(dock_mouse_x, dock_mouse_y);
        int cur = Workspaces::Current();
        for (int i = 0; i < n; i++) {
            int dx = x0 + i * WS_DOT_PITCH + WS_DOT_PITCH / 2;
            bool occupied = Workspaces::CountOn(i) > 0;
            const uint32_t on = !themed ? 0 : Theme::Cur().ws_on ? Theme::Cur().ws_on : Theme::Opaque(Theme::C().accent);
            if (i == cur && themed && Theme::Cur().ws_ring) {
                MDraw::RoundOutline(dx - 7, cy - 7, 14, 14, 7, on, 255);
                MDraw::Circle(dx, cy, 4, on, 255);
            } else if (i == cur && themed) MDraw::RoundRect(dx - 9, cy - 3, 18, 6, 3, on, 255);
            else if (i == cur) MDraw::Circle(dx, cy, 4, ink, 255);
            else MDraw::Circle(dx, cy, i == hov ? 4 : 3, ink, i == hov ? 220 : (occupied ? 150 : 70));
            ws_sig = ws_sig * 31u + (uint32_t)(i == cur ? 3 : (occupied ? 2 : 1)) + (i == hov ? 8u : 0u);
        }
        ws_sig ^= (uint32_t)n << 24;
    }
    char clk[40]; mbar_clock_text(clk, 40);
    FontTTF::DrawText(L.clock_x, ty, MBAR_TEXT_PX, clk, textc);
    // the bar never damaged itself: a new minute, app name, battery or link
    // state reached the screen only when something else damaged the bar (the
    // default path presents the full screen every frame, so it never showed).
    // with damage-only rendering (kurono.gfx.scissor=1, kurono.wpdamage=1)
    // the bar damages itself when what it shows changed.
    if (Graphics::ScissorEnabled() || Graphics::WallpaperDamageOnly()) {
        static uint32_t s_sig = 0;
        uint32_t sig = 2166136261u;
        for (const char* p = clk; *p; p++) sig = (sig ^ (uint8_t)*p) * 16777619u;
        for (const char* p = app; *p; p++) sig = (sig ^ (uint8_t)*p) * 16777619u;
        sig = (sig ^ (uint32_t)battery_pct) * 16777619u;
        sig = (sig ^ (uint32_t)(WiFi::IsLinkUp() ? 1 : 0) ^ ((uint32_t)WiFi::SignalBars() << 1)) * 16777619u;
        sig = (sig ^ (uint32_t)(AudioMixer::GetMasterMute() ? 1 : 0) ^ ((uint32_t)AudioMixer::GetMasterVolume() << 8) ^ (start_menu_open ? 2u : 0u)) * 16777619u;
        sig = (sig ^ (uint32_t)L.dnd_w ^ ((uint32_t)NotificationManager::UnseenCount() << 8)) * 16777619u;
        sig = (sig ^ (uint32_t)L.mag_w ^ ((uint32_t)(L.mag_w ? Magnifier::CurrentZoomPct() : 0) << 8)) * 16777619u;
        sig = (sig ^ ws_sig) * 16777619u;   // workspace dots
        sig = (sig ^ Theme::Generation()) * 16777619u;
        if (sig != s_sig) { s_sig = sig; Graphics::MarkDirty(0, by0, sw, bh + 8); }
    }
}

static bool dock_menu_is_open();   // the dock right-click menu hides the tooltip

// a shell surface in the theme's panel tone and depth
static void theme_surface(int x, int y, int w, int h, int r) {
    const Theme::Def& d = Theme::Cur();
    const Theme::Colors& C = Theme::C();
    switch (d.depth) {
        case Theme::Depth::Soft: MDraw::Shadow(x, y, w, h, r, 6, 4, 90); break;
        case Theme::Depth::Wide: ThemeArt::WideShadow(x, y, w, h, r, 60); break;
        case Theme::Depth::Hard: MDraw::RoundRect(x + 6, y + 6, w, h, r, Theme::Opaque(C.shadow), 255); break;
        default: break;
    }
    MDraw::RoundRect(x, y, w, h, r, Theme::Opaque(C.panel), Theme::Alpha(C.panel));
    if (d.depth == Theme::Depth::Hard) MDraw::RoundOutline(x, y, w, h, r, Theme::Opaque(C.edge), 255);
    else if (d.depth == Theme::Depth::Outline) {
        MDraw::RoundOutline(x, y, w, h, r, Theme::Opaque(C.edge), 255);
        MDraw::RoundOutline(x + 1, y + 1, w - 2, h - 2, r > 0 ? r - 1 : 0, Theme::Opaque(C.edge), 255);
    } else MDraw::RoundOutline(x, y, w, h, r, Theme::Opaque(C.line), Theme::Alpha(C.line));
}

void Taskbar::RenderDockThemed(){
    const Theme::Def& D = Theme::Cur();
    const Theme::Colors& C = Theme::C();
    DockItem it[DOCK_MAX];
    int bg_x, bg_w;
    int n = dock_build(it, bg_x, bg_w, true);
    const bool vert = g_dg.vert;
    const int X = g_dg.x, Y = g_dg.y, W = g_dg.w, H = g_dg.h;
    const uint32_t ink = Theme::Opaque(C.text), line = Theme::Opaque(C.line);
    switch (D.dock) {
        case Theme::Dock::Pill: theme_surface(X, Y, W, H, D.r_tile + 11 > H / 2 ? H / 2 : D.r_tile + 11); break;
        case Theme::Dock::Tray:
            Graphics::PushClipRect(X - 2, Y - 20, W + 12, H + 20);
            theme_surface(X, Y, W, H + D.r_pop + 8, D.r_pop);
            Graphics::PopClipRect();
            break;
        case Theme::Dock::Rail:
        case Theme::Dock::Shelf: {
            theme_fill_a(X, Y, W, H, (uint8_t)Theme::Alpha(C.panel), Theme::Opaque(C.panel));
            int lx = D.dock_edge == Theme::Edge::Right ? X : X + W - (vert ? 2 : 0);
            if (vert) theme_fill(D.dock_edge == Theme::Edge::Right ? X : X + W - 2, Y, 2, H,
                                         D.depth == Theme::Depth::Outline ? Theme::Opaque(C.edge) : line);
            else theme_fill(X, Y, W, 1, line);
            (void)lx;
            break;
        }
        case Theme::Dock::Bare: break;
    }
    Window* wl = WindowManager::GetWindows();
    Window* fw = WindowManager::GetFocusedWindow();
    const bool labels = D.dock == Theme::Dock::Rail && vert && D.dock_width >= 60;
    // the line the stations of a rail sit on
    if (labels && n > 1)
        MDraw::RoundRect(X + W / 2 - 2, it[0].y + it[0].size / 2, 3, it[n - 1].y - it[0].y, 1, ink, 90);
    int hover = -1;
    uint32_t now = Timer::GetRealMs();
    for (int i = 0; i < n; i++) {
        DockItem& d = it[i];
        if (d.kind == 2) {
            if (vert) theme_fill(X + 12, d.y, W - 24, 1, line);
            else theme_fill(d.x, Y + 10, 1, H - 20, line);
            continue;
        }
        int sz = d.size, tx = d.x, ty = d.y;
        if (d.kind == 0 && !vert) {
            uint32_t lms = PinnedLaunchMs(d.pin);
            if (lms && now - lms < 900) {
                float t = (float)(now - lms);
                float ph = t / 380.0f;
                ph -= (float)(int)ph;
                float hs = 4.0f * ph * (1.0f - ph);
                ty -= (int)(hs * (t < 380.0f ? 18.0f : t < 760.0f ? 8.0f : 0.0f));
                Graphics::MarkDirty(tx - 4, Y - 40, sz + 8, H + 40);
            }
        }
        bool open_here = d.kind == 1, has_focus = d.kind == 1 && fw && fw->id == d.win_id;
        if (d.kind == 0)
            for (int w = 0; w < WM_MAX_WINDOWS; w++)
                if (tb_pin_owns(d.pin, &wl[w])) { open_here = true; if (fw == &wl[w]) has_focus = true; }
        if (D.station_ring && open_here) {
            const int cx = tx + sz / 2, cy = ty + sz / 2;
            MDraw::Circle(cx, cy, sz / 2 + 5, ink, 255);
            MDraw::Circle(cx, cy, sz / 2 + 2, Theme::Opaque(C.panel), 255);
        }
        int sx_q8 = 256, sy_q8 = 256, flash = 0;
        if (d.kind == 1 && WindowManager::TaskbarCatch(d.win_id, tx, ty, sz, sz, sx_q8, sy_q8, flash)) {
            int nw = (sz * sx_q8) >> 8, nh = (sz * sy_q8) >> 8;
            MDraw::AppTile(d.icon, tx + (sz - nw) / 2, ty + (sz - nh), nw < nh ? nw : nh);
            if (flash > 0) MDraw::RoundRect(tx + (sz - nw) / 2, ty + (sz - nh), nw, nh, (nw * 23) / 100, 0xFFFFFFFF, flash);
        } else {
            MDraw::AppTile(d.icon, tx, ty, sz);
        }
        bool running = d.kind == 1, focused = d.kind == 1 && fw && fw->id == d.win_id;
        bool other_only = d.kind == 1 && Workspaces::WindowOnOther(d.win_id);
        if (d.kind == 0) {
            bool here = false, elsewhere = false;
            for (int w = 0; w < WM_MAX_WINDOWS; w++)
                if (tb_pin_owns(d.pin, &wl[w])) {
                    running = true;
                    if (fw == &wl[w]) focused = true;
                    if (Workspaces::WindowOnOther(wl[w].id)) elsewhere = true; else here = true;
                }
            other_only = running && elsewhere && !here;
        }
        if (labels) {
            const char* nm = d.kind == 0 ? tb_pinned[d.pin].name : d.kind == 3 ? LinuxSettings::DockAppName(d.pin) : "";
            if (d.kind == 1) { Window* w = WindowManager::GetWindow(d.win_id); if (w) nm = w->title; }
            char lb[14];
            int k = 0;
            for (; nm[k] && k < 11; k++) lb[k] = D.title_upper && nm[k] >= 'a' && nm[k] <= 'z' ? (char)(nm[k] - 32) : nm[k];
            lb[k] = 0;
            while (k > 1 && FontTTF::MeasureText(9.0f, lb, true) > W - 6) lb[--k] = 0;
            const int lw = FontTTF::MeasureText(9.0f, lb, true), ly = d.y + sz + (D.station_ring ? 7 : 4);
            const bool plate = D.station_ring && has_focus;
            if (plate) theme_fill(X + W / 2 - lw / 2 - 3, ly - 1, lw + 6, 13, ink);
            FontTTF::DrawText(X + W / 2 - lw / 2, ly, 9.0f, lb, plate ? Theme::Opaque(C.panel) : ink, true);
        }
        if (running && !D.station_ring) {
            uint32_t dot = focused ? Theme::Opaque(C.focus) : ink;
            int cx = d.x + sz / 2, cy = d.y + sz + 4;
            if (vert) { cx = D.dock_edge == Theme::Edge::Left ? X + 5 : X + W - 5; cy = d.y + sz / 2; }
            else if (cy > Y + H - 3) cy = Y + H - 3;
            if (other_only) { MDraw::RoundOutline(cx - 3, cy - 3, 6, 6, 3, dot, 220); }
            else if (focused && !vert) MDraw::RoundRect(cx - 7, cy - 2, 14, 4, 2, dot, 255);
            else if (focused) MDraw::RoundRect(cx - 2, cy - 7, 4, 14, 2, dot, 255);
            else MDraw::Circle(cx, cy, 2, dot, 220);
        }
        if (dock_hit(it, n, dock_mouse_x, dock_mouse_y) == i) hover = i;
    }
    if (hover >= 0 && !labels && !dock_menu_is_open()) {
        const char* label = "";
        if (it[hover].kind == 0) label = tb_pinned[it[hover].pin].name;
        else if (it[hover].kind == 3) label = LinuxSettings::DockAppName(it[hover].pin);
        else { Window* w = WindowManager::GetWindow(it[hover].win_id); if (w) label = w->title; }
        int tw = FontTTF::MeasureText(14.0f, label);
        int tx, ty;
        if (vert) {
            tx = D.dock_edge == Theme::Edge::Left ? X + W + 8 : X - tw - 28;
            ty = it[hover].y + it[hover].size / 2 - 12;
        } else {
            tx = it[hover].x + it[hover].size / 2 - tw / 2 - 10;
            ty = it[hover].y - 36;
        }
        theme_surface(tx, ty, tw + 20, 24, D.r_ctl > 12 ? 12 : D.r_ctl);
        FontTTF::DrawText(tx + 10, ty + 4, 14.0f, label, ink);
    }
    int rx = X - 40, ry = Y - 60, rw = W + 80, rh = H + 70;
    if (vert) { rx = D.dock_edge == Theme::Edge::Left ? X : X - 260; ry = Y - 10; rw = W + 260; rh = H + 20; }
    static uint32_t s_sig = 0;
    static int s_rx = 0, s_ry = 0, s_rw = 0, s_rh = 0;
    uint32_t sig = 0x811C9DC5u ^ (uint32_t)n ^ ((uint32_t)(hover + 1) << 3) ^ Theme::Generation() * 2654435761u;
    for (int i = 0; i < n; i++) sig = (sig * 16777619u ^ (uint32_t)(it[i].x + it[i].y * 31 + it[i].size * 977)) * 31u + (uint32_t)it[i].win_id;
    for (int w = 0; w < WM_MAX_WINDOWS; w++) sig = sig * 31u + (uint32_t)wl[w].state * 3u + (fw == &wl[w] ? 7u : 0u);
    // the names under the stations are window titles, and a title can change
    if (labels)
        for (int i = 0; i < n; i++)
            if (Window* w = it[i].kind == 1 ? WindowManager::GetWindow(it[i].win_id) : nullptr)
                for (const char* q = w->title; *q; q++) sig = sig * 31u + (uint8_t)*q;
    bool moving = false;
    for (int i = 0; i < n && !moving; i++) {
        if (it[i].kind == 0) { uint32_t lms = PinnedLaunchMs(it[i].pin); if (lms && now - lms < 900) moving = true; }
        if (it[i].kind == 1) { int e = 0, f = 0, g = 0; if (WindowManager::TaskbarCatch(it[i].win_id, it[i].x, it[i].y, it[i].size, it[i].size, e, f, g)) moving = true; }
    }
    if (!Graphics::ScissorEnabled() || moving || sig != s_sig || rx != s_rx || ry != s_ry || rw != s_rw || rh != s_rh) {
        Graphics::MarkDirty(rx, ry, rw, rh);
        if (s_rw > 0) Graphics::MarkDirty(s_rx, s_ry, s_rw, s_rh);
    }
    s_sig = sig; s_rx = rx; s_ry = ry; s_rw = rw; s_rh = rh;
    g_dock_box[0] = rx; g_dock_box[1] = ry; g_dock_box[2] = rw; g_dock_box[3] = rh;
}

void Taskbar::RenderDock(){
    DockItem it[DOCK_MAX];
    int bg_x, bg_w;
    int n = dock_build(it, bg_x, bg_w, true);
    int dock_y = y_pos;
    int base_bottom = dock_y + MDOCK_PAD + MDOCK_ICON;

    MDraw::Shadow(bg_x, dock_y, bg_w, MDOCK_H, 18, 6, 4, 120);
    MDraw::RoundRect(bg_x, dock_y, bg_w, MDOCK_H, 18, 0xFF2A2B38, 0xFF1A1B24, 170);
    MDraw::RoundOutline(bg_x, dock_y, bg_w, MDOCK_H, 18, 0xFFFFFFFF, 40);

    Window* wl = WindowManager::GetWindows();
    uint32_t now = Timer::GetRealMs();
    int hover = -1;
    for (int i = 0; i < n; i++) {
        DockItem& d = it[i];
        if (d.kind == 2) {
            Graphics::FillRectAlpha(d.x, dock_y + 12, 1, MDOCK_H - 24, 60, 0xFFFFFFFF);
            continue;
        }
        int sz = d.size, tx = d.x, ty = base_bottom - sz;
        // launch bounce: a pinned app hops while its window opens.
        if (d.kind == 0) {
            uint32_t lms = PinnedLaunchMs(d.pin);
            if (lms && now - lms < 900) {
                // two hops, the second smaller, like a ball settling: |sin| under
                // a decaying envelope
                float t = (float)(now - lms);
                float ph = t / 380.0f * 3.14159265f;
                float sn = ph - 3.14159265f * (float)(int)(ph / 3.14159265f);   // fold to 0..pi
                float x2 = (sn - 1.5707963f) * (sn - 1.5707963f);
                float hs = 1.0f - x2 / 2.0f * (1.0f - x2 / 12.0f * (1.0f - x2 / 30.0f));   // sin via cos(x - pi/2)
                if (hs < 0.0f) hs = 0.0f;
                float env = t < 380.0f ? 1.0f : (t < 760.0f ? 0.42f : 0.0f);
                float hop = hs * env;
                ty -= (int)(hop * 18.0f + 0.5f);
                Graphics::MarkDirty(tx - 4, dock_y - 40, sz + 8, MDOCK_H + 40);
            }
        }
        // window tiles take the minimize catch / restore press from the wm.
        int sx_q8 = 256, sy_q8 = 256, flash = 0;
        if (d.kind == 1 && WindowManager::TaskbarCatch(d.win_id, tx, ty, sz, sz, sx_q8, sy_q8, flash)) {
            int nw = (sz * sx_q8) >> 8, nh = (sz * sy_q8) >> 8;
            MDraw::AppTile(d.icon, tx + (sz - nw) / 2, ty + (sz - nh), nw < nh ? nw : nh);
            if (flash > 0) MDraw::RoundRect(tx + (sz - nw) / 2, ty + (sz - nh), nw, nh, (nw * 23) / 100, 0xFFFFFFFF, flash);
        } else {
            MDraw::AppTile(d.icon, tx, ty, sz);
        }
        // running dot
        bool running = d.kind == 1;
        // running only on other workspaces: a ring instead of a dot
        bool other_only = d.kind == 1 && Workspaces::WindowOnOther(d.win_id);
        if (d.kind == 0) {
            bool here = false, elsewhere = false;
            for (int w = 0; w < WM_MAX_WINDOWS; w++)
                if (tb_pin_owns(d.pin, &wl[w])) {
                    running = true;
                    if (Workspaces::WindowOnOther(wl[w].id)) elsewhere = true; else here = true;
                }
            other_only = running && elsewhere && !here;
        }
        if (running && !other_only) MDraw::Circle(d.x + d.size / 2, dock_y + MDOCK_H - 4, 2, 0xFFE8EAF2, 220);
        else if (other_only) {
            MDraw::Circle(d.x + d.size / 2, dock_y + MDOCK_H - 4, 3, 0xFFE8EAF2, 200);
            MDraw::Circle(d.x + d.size / 2, dock_y + MDOCK_H - 4, 2, 0xFF1A1B24, 255);
        }
        // the same bounds a click uses, so the label names what a click opens
        if (dock_mouse_y >= dock_y - 4 && dock_mouse_x >= d.x - MDOCK_GAP / 2 &&
            dock_mouse_x < d.x + d.size + MDOCK_GAP / 2) hover = i;
    }
    // tooltip above the hovered tile
    if (hover >= 0 && it[hover].kind != 2 && !dock_menu_is_open()) {
        const char* label = "";
        if (it[hover].kind == 0) label = tb_pinned[it[hover].pin].name;
        else if (it[hover].kind == 3) label = LinuxSettings::DockAppName(it[hover].pin);
        else { Window* w = WindowManager::GetWindow(it[hover].win_id); if (w) label = w->title; }
        int tw = FontTTF::MeasureText(14.0f, label);
        int cx = it[hover].x + it[hover].size / 2;
        int ty = base_bottom - it[hover].size - 34;
        MDraw::Shadow(cx - tw / 2 - 10, ty, tw + 20, 24, 8, 3, 2, 70);
        MDraw::RoundRect(cx - tw / 2 - 10, ty, tw + 20, 24, 8, 0xFF2C2D3A, 235);
        MDraw::RoundOutline(cx - tw / 2 - 10, ty, tw + 20, 24, 8, 0xFFFFFFFF, 30);
        FontTTF::DrawText(cx - tw / 2, ty + 4, 14.0f, label, 0xFFF2F3F8);
    }
    // the dock damages itself only when what it shows changed: item layout, hover, running
    // dots, a bounce or a catch. under the damage scissor (kurono.gfx.scissor=1) a full
    // self-damage would add an extra render pass every frame.
    if (Graphics::ScissorEnabled()) {
        static uint32_t s_sig = 0;
        static int s_rx = 0, s_ry = 0, s_rw = 0, s_rh = 0;
        uint32_t sig = 0x811C9DC5u ^ (uint32_t)n ^ ((uint32_t)bg_x << 8) ^ ((uint32_t)bg_w << 20) ^ ((uint32_t)(hover + 1) << 3);
        for (int i = 0; i < n; i++) {
            sig = sig * 16777619u ^ (uint32_t)it[i].x;
            sig = sig * 16777619u ^ (uint32_t)(it[i].size * 7 + it[i].kind * 131 + it[i].icon * 977);
            sig = sig * 16777619u ^ (uint32_t)it[i].win_id;
        }
        for (int w = 0; w < WM_MAX_WINDOWS; w++) sig = sig * 31u + (uint32_t)(wl[w].state != WIN_CLOSED) + (uint32_t)wl[w].state * 3u + (wl[w].state != WIN_CLOSED && Workspaces::WindowOnOther(wl[w].id) ? 11u : 0u);
        bool moving = false;
        for (int i = 0; i < n && !moving; i++) {
            if (it[i].kind == 0) { uint32_t lms = PinnedLaunchMs(it[i].pin); if (lms && now - lms < 900) moving = true; }
            if (it[i].kind == 1) { int e = 0, f = 0, g = 0; if (WindowManager::TaskbarCatch(it[i].win_id, it[i].x, y_pos, it[i].size, it[i].size, e, f, g)) moving = true; }
        }
        int rx = bg_x - 40, ry = dock_y - 60, rw = bg_w + 80, rh = MDOCK_H + 70;
        if (moving || sig != s_sig || rx != s_rx || rw != s_rw || ry != s_ry || rh != s_rh) {
            Graphics::MarkDirty(rx, ry, rw, rh);
            if (s_rw > 0) Graphics::MarkDirty(s_rx, s_ry, s_rw, s_rh);
        }
        s_sig = sig; s_rx = rx; s_ry = ry; s_rw = rw; s_rh = rh;
        g_dock_box[0] = rx; g_dock_box[1] = ry; g_dock_box[2] = rw; g_dock_box[3] = rh;
        return;
    }
    Graphics::MarkDirty(bg_x - 40, dock_y - 60, bg_w + 80, MDOCK_H + 70);
}

void Taskbar::RenderStartMenuModern(){
    if(!start_menu_open && start_menu_phase <= 0.01f) return;
    float t  = ease_in_out_cubic(start_menu_phase);
    if (Theme::Active()) {
        ThemeShell::Launcher(screen_width,screen_height,dock_mouse_x,dock_mouse_y,(int)(255*t));
        return;
    }
    int full_h = START_MENU_H;
    int lift   = (int)((1.0f - t) * 12.0f);
    int mx0, my0;
    tb_start_menu_xy(full_h, lift, mx0, my0);
    int alpha = (int)(t * 255.0f);
    MDraw::Shadow(mx0, my0, START_MENU_W, full_h, 14, 8, 6, (int)(t * 110));
    MDraw::RoundRect(mx0, my0, START_MENU_W, full_h, 14, 0xFF262734, 0xFF1C1D27, alpha * 240 / 255);
    MDraw::RoundOutline(mx0, my0, START_MENU_W, full_h, 14, 0xFFFFFFFF, alpha * 36 / 255);
    Graphics::MarkDirty(mx0 - 12, my0 - 12, START_MENU_W + 24, full_h + 30);
    if (t < 0.55f) return;
    int ta = (int)((t - 0.55f) / 0.45f * 255.0f);
    uint32_t ink = MDraw::Mix(0xFF1C1D27, 0xFFF2F3F8, ta), sub = MDraw::Mix(0xFF1C1D27, 0xFF9AA0B8, ta);
    FontTTF::DrawText(mx0 + 16, my0 + 12, 17.0f, "Kurono", ink, true);
    FontTTF::DrawText(mx0 + 16, my0 + 32, 14.0f, "v1.0", sub);
    Graphics::FillRectAlpha(mx0 + 14, my0 + 50, START_MENU_W - 28, 1, ta / 5, 0xFFFFFFFF);
    static const char* items[] = {
        "Terminal", "File Browser", "Calculator", "Text Editor", "Browser", "Media Player",
        "Settings", "Task Manager", "Clock", "Camera", "---", "Restart Shell", "Sign Out", "Shut Down",
    };
    static const int icons[] = {
        AppIcons::TERMINAL, AppIcons::FILES, AppIcons::CALCULATOR, AppIcons::EDITOR,
        AppIcons::BROWSER,  AppIcons::MEDIA, AppIcons::SETTINGS,   AppIcons::TASKS, AppIcons::CLOCK, AppIcons::CAMERA, -1, -1, -1, -1,
    };
    int iy = my0 + 56;
    for (int i = 0; i < 14; i++) {
        if (items[i][0] == '-') { Graphics::FillRectAlpha(mx0 + 14, iy + 6, START_MENU_W - 28, 1, ta / 5, 0xFFFFFFFF); iy += 12; continue; }
        if (dock_mouse_x >= mx0 + 6 && dock_mouse_x < mx0 + START_MENU_W - 6 && dock_mouse_y >= iy && dock_mouse_y < iy + 32)
            MDraw::RoundRect(mx0 + 6, iy + 1, START_MENU_W - 12, 30, 7, 0xFF5C8AFF, ta * 200 / 255);
        if (icons[i] >= 0) {
            MDraw::AppTile(icons[i], mx0 + 14, iy + 4, 24);
            FontTTF::DrawText(mx0 + 48, iy + 8, 15.0f, items[i], ink);
        } else {
            FontTTF::DrawText(mx0 + 18, iy + 8, 15.0f, items[i], i == 13 ? MDraw::Mix(0xFF1C1D27, 0xFFFF8A8A, ta) : ink);
        }
        iy += 32;
    }
}

static void dock_menu_render();   // the dock right-click menu, below

// the bar and the dock look every frame whether they changed, and mark themselves. that is
// once: a further pass of the same frame that does not touch them has nothing to ask.
void Taskbar::RenderModern(){
    static uint32_t s_bar = 0, s_dock = 0;
    const uint32_t seq = WindowManager::FrameSeq();
    const bool idle = FrameCost::g_exact && !g_wp_force_full;
    if (!(idle && s_bar == seq && Graphics::OutsidePass(0, mbar_y() - 16, screen_width, mbar_h() + 32))) RenderMenuBar();
    s_bar = seq;
    if (!(idle && s_dock == seq && g_dock_box[2] > 0 && Graphics::OutsidePass(g_dock_box[0], g_dock_box[1], g_dock_box[2], g_dock_box[3]))) {
        if (Theme::Active()) RenderDockThemed(); else RenderDock();
    }
    s_dock = seq;
    RenderStartMenuModern();
    RenderVolumePopup();
    dock_menu_render();
}

void Taskbar::TickModern(uint32_t delta_ms, int mx, int my){
    dock_mouse_x = mx; dock_mouse_y = my;
    // magnification follows the pointer along the dock and glides with a
    // first-order lag, so tiles swell and settle rather than snap.
    DockItem it[DOCK_MAX];
    int bg_x, bg_w;
    int n = dock_build(it, bg_x, bg_w, false);
    bool near = my >= y_pos - 12 && my < screen_height && mx >= bg_x - 30 && mx < bg_x + bg_w + 30;
    if (Theme::Active())
        near = Theme::Cur().dock_magnify && !g_dg.vert && my >= g_dg.y - 12 && my < g_dg.y + g_dg.h &&
               mx >= bg_x - 30 && mx < bg_x + bg_w + 30;
    float k = (float)delta_ms / 90.0f; if (k > 1.0f) k = 1.0f;
    for (int i = 0; i < DOCK_MAX; i++) {
        float target = 0.0f;
        if (near && i < n && it[i].kind != 2) {
            float d = (float)(mx - (it[i].x + it[i].size / 2)) / (float)MDOCK_ICON;
            if (d < 0) d = -d;
            float tt = 1.0f - d / 2.3f;
            if (tt > 0.0f) target = 0.40f * tt * tt * (3.0f - 2.0f * tt);
        }
        dock_scale[i] += (target - dock_scale[i]) * k;
        if (dock_scale[i] < 0.001f && target == 0.0f) dock_scale[i] = 0.0f;
        g_dock_target[i] = target;
    }
}

bool Taskbar::HandleClickModern(int mx, int my){
    // menu bar
    if (my >= mbar_y() && my < mbar_y() + mbar_h()) {
        if (mx < 44 + (Theme::Active() ? 10 : 0)) { VolumePopupSet(false); StartMenuSet(!start_menu_open); return true; }
        MBarLayout L = mbar_layout();
        // a workspace dot goes to that workspace
        { int wsi = mbar_ws_hit(mx, my); if (wsi >= 0) { Workspaces::SwitchTo(wsi); StartMenuSet(false); VolumePopupSet(false); return true; } }
        // the moon opens Settings on the notifications page; checked before the
        // control center strip (everything right of the network slot)
        if (L.dnd_w && mx >= L.dnd_x - 4 && mx < L.dnd_x + L.dnd_w + 4) {
            SystemSettings::OpenPage("notifications");
            StartMenuSet(false); VolumePopupSet(false);
            return true;
        }
        // the zoom percent opens Settings > Accessibility
        if (L.mag_w && mx >= L.mag_x - 4 && mx < L.mag_x + L.mag_w + 4) {
            SystemSettings::OpenPage("a11y");
            StartMenuSet(false); VolumePopupSet(false);
            return true;
        }
        if (mx >= L.vol_x - 4 && mx < L.vol_x + 24) {
            VolumePopupSet(!volume_popup_open);
            StartMenuSet(false);
            if (volume_popup_open) volume_slider_val = AudioMixer::GetMasterVolume();
            return true;
        }
        if (mx >= L.search_x - 5 && mx < L.search_x + 22) {
            StartMenuSet(false); VolumePopupSet(false);
            SearchPanel::Request();
            return true;
        }
        if (Battery::Present() && mx >= L.bat_x - 6 && mx < L.bat_x + 31) {
            BatteryMenu::Toggle(L.bat_x + 12, screen_width);
            StartMenuSet(false); VolumePopupSet(false);
            return true;
        }
        if (mx >= L.net_x - 6) {
            ControlCenter::ToggleAt(mx, mbar_y() > 0 ? mbar_y() - 4 : mbar_h() + 4);
            VolumePopupSet(false); StartMenuSet(false);
            return true;
        }
        StartMenuSet(false); VolumePopupSet(false);
        return true;
    }
    // dock
    DockItem it[DOCK_MAX];
    int bg_x, bg_w;
    int n = dock_build(it, bg_x, bg_w, true);
    const bool themed = Theme::Active();
    const int th = themed ? dock_hit(it, n, mx, my) : -1;
    if (themed ? dock_over(mx, my) : (my >= y_pos && mx >= bg_x && mx < bg_x + bg_w)) {
        StartMenuSet(false); VolumePopupSet(false);
        for (int i = 0; i < n; i++) {
            if (themed ? i != th : (it[i].kind == 2 || mx < it[i].x - MDOCK_GAP / 2 || mx >= it[i].x + it[i].size + MDOCK_GAP / 2)) continue;
            if (it[i].kind == 0) {
                PinnedLaunched(it[i].pin);
                tb_pinned[it[i].pin].launch();
                return true;
            }
            if (it[i].kind == 3) { LinuxSettings::LaunchDockApp(it[i].pin); return true; }
            Window* w = WindowManager::GetWindow(it[i].win_id);
            if (!w) return true;
            // a tile of a window on another workspace goes there first
            if (Workspaces::WindowOnOther(w->id)) {
                Workspaces::EnsureVisibleFor(w->id);
                if (w->state == WIN_MINIMIZED || w->anim_kind == 3) WindowManager::Unminimize(w->id);
                WindowManager::Focus(w->id);
                WindowManager::BringToFront(w->id);
                return true;
            }
            if (w->state == WIN_MINIMIZED || w->anim_kind == 3) {
                WindowManager::Unminimize(w->id);
                WindowManager::BringToFront(w->id);
            } else if (WindowManager::GetFocusedWindow() == w) {
                WindowManager::Minimize(w->id);
            } else {
                WindowManager::Focus(w->id);        // the keyboard goes along, as in the old bar
                WindowManager::BringToFront(w->id);
            }
            return true;
        }
        return true;
    }
    StartMenuSet(false);
    VolumePopupSet(false);
    return false;
}

// the dock's right-click menu
// a pinned tile or a window tile of the Terminal offers "New Window" (another terminal process
// with its own pty and shell); the Linux tile, its console window and the guest's foot windows
// offer the console and "New Linux Terminal" (foot in the guest over the wayland bridge). a
// plain left click on a tile still raises the running window as before.
static const int DM_W = 210, DM_TOP = 6, DM_IH = 30;
static bool     g_dm_open = false;
static int      g_dm_kind = 0;           // 1 terminal, 2 linux
static int      g_dm_x = 0, g_dm_y = 0;
static uint32_t g_dm_open_ms = 0;

static int dm_items(int kind, const char** out){
    if (kind == 1) { out[0] = "New Window"; return 1; }
    if (kind == 2) { out[0] = "Linux Console"; out[1] = "New Linux Terminal"; return 2; }
    return 0;
}
static int dm_h(int n){ return DM_TOP * 2 + n * DM_IH; }

static bool dm_title_is(const char* t, const char* want){
    int k = 0;
    while (want[k] && t[k] == want[k]) k++;
    return !want[k] && !t[k];
}
// which menu a window tile gets: the terminal by its title, the linux console by its distro name
// title, a guest foot window by its default title.
static int dm_kind_for_window(const Window* w){
    if (!w) return 0;
    if (dm_title_is(w->title, "Terminal")) return 1;
    for (int d = 0; d < VMHost::DistroCount(); d++) {
        const VMHost::DistroDesc* dd = VMHost::GetDistro(d);
        if (dd && dd->name && dm_title_is(w->title, dd->name)) return 2;
    }
    if (w->title[0] == 'f' && w->title[1] == 'o' && w->title[2] == 'o' && w->title[3] == 't' &&
        WaylandServer::IsWaylandWindow(w->id)) return 2;
    return 0;
}
static int dm_kind_for_pin(int pin){
    if (pin < 0 || pin >= TB_PINNED_COUNT) return 0;
    if (tb_pinned[pin].launch == &DesktopEnvironment::LaunchTerminal) return 1;
    if (tb_pinned[pin].launch == &DesktopEnvironment::LaunchAlpine) return 2;
    return 0;
}

static bool dock_menu_is_open(){ return g_dm_open; }

static void dock_menu_close(){
    if (!g_dm_open) return;
    const char* it[4];
    int n = dm_items(g_dm_kind, it);
    Graphics::MarkDirty(g_dm_x - 30, g_dm_y - 30, DM_W + 60, dm_h(n) + 70);
    g_dm_open = false;
}

// a new Linux terminal, started from the gui thread. a toast keeps the wait for the
// vm and its agent visible.
static void dm_new_linux_terminal(){
    if (!VMHost::Enabled()) { LinuxSettings::OpenPage(); return; }
    bool was_up = VMHost::AgentReady();
    if (LinuxSettings::LaunchTerminal(nullptr))
        NotificationManager::Post("Linux", was_up ? "Opening a new terminal..." : "Starting Linux for a new terminal...",
                                  NotificationManager::ICON_INFO, 4000);
    else
        NotificationManager::Post("Linux", "Too many terminals are already waiting to open.",
                                  NotificationManager::ICON_WARNING, 4000);
}

// right click: open the menu for the tile under the pointer. false = not on a tile with a menu.
static bool dock_menu_right_click(int mx, int my){
    dock_menu_close();
    int kind = 0, ax = mx, atop = Taskbar::y_pos, abot = Taskbar::y_pos + TASKBAR_HEIGHT;
    if (UIStyle::Modern()) {
        DockItem it[DOCK_MAX];
        int bg_x, bg_w;
        int n = dock_build(it, bg_x, bg_w, true);
        const bool themed = Theme::Active();
        const int th = themed ? dock_hit(it, n, mx, my) : -1;
        if (themed ? !dock_over(mx, my) : !(my >= Taskbar::y_pos && mx >= bg_x && mx < bg_x + bg_w)) return false;
        for (int i = 0; i < n; i++) {
            if (themed ? i != th : (it[i].kind == 2 || mx < it[i].x - MDOCK_GAP / 2 || mx >= it[i].x + it[i].size + MDOCK_GAP / 2)) continue;
            if (it[i].kind == 0) kind = dm_kind_for_pin(it[i].pin);
            else if (it[i].kind == 1) kind = dm_kind_for_window(WindowManager::GetWindow(it[i].win_id));
            ax = it[i].x + it[i].size / 2;
            break;
        }
    } else {
        int strip_x = tb_pin_strip_x();
        int strip_y = tb_bar_y() + (TASKBAR_HEIGHT - TB_PIN_SZ) / 2;
        for (int i = 0; i < TB_PINNED_COUNT; i++) {
            int ix = strip_x + i * (TB_PIN_SZ + TB_PIN_GAP);
            if (mx >= ix && mx < ix + TB_PIN_SZ && my >= strip_y && my < strip_y + TB_PIN_SZ) {
                kind = dm_kind_for_pin(i);
                ax = ix + TB_PIN_SZ / 2;
                atop = tb_bar_y(); abot = tb_bar_y() + TASKBAR_HEIGHT;
                break;
            }
        }
    }
    if (!kind) return false;
    const char* items[4];
    int h = dm_h(dm_items(kind, items));
    int x = ax - DM_W / 2;
    // above a bottom dock, below a top bar
    int y = (atop > Taskbar::screen_height / 2) ? atop - h - 8 : abot + 8;
    if (x + DM_W > Taskbar::screen_width - 4) x = Taskbar::screen_width - 4 - DM_W;
    if (x < 4) x = 4;
    if (y < 4) y = 4;
    if (y + h > Taskbar::screen_height - 4) y = Taskbar::screen_height - 4 - h;
    g_dm_kind = kind; g_dm_x = x; g_dm_y = y;
    g_dm_open = true;
    g_dm_open_ms = Timer::GetRealMs();
    WindowManager::CloseContextMenu();
    Graphics::MarkDirty(x - 30, y - 30, DM_W + 60, h + 70);
    return true;
}

// left click while the menu is open: run the row under the pointer. a click elsewhere only closes
// the menu and goes on to whatever is under it.
static bool dock_menu_click(int mx, int my){
    if (!g_dm_open) return false;
    const char* items[4];
    int n = dm_items(g_dm_kind, items);
    int kind = g_dm_kind;
    bool inside = mx >= g_dm_x && mx < g_dm_x + DM_W && my >= g_dm_y && my < g_dm_y + dm_h(n);
    dock_menu_close();
    if (!inside) return false;
    int row = (my - g_dm_y - DM_TOP) / DM_IH;
    if (my < g_dm_y + DM_TOP || row < 0 || row >= n) return true;
    if (kind == 1 && row == 0) {
        if (!KuiKernel::OpenNew("terminal", nullptr)) DesktopEnvironment::LaunchTerminal();
    } else if (kind == 2 && row == 0) {
        DesktopEnvironment::LaunchAlpine();
    } else if (kind == 2 && row == 1) {
        dm_new_linux_terminal();
    }
    return true;
}

static void dock_menu_render(){
    if (!g_dm_open) return;
    const char* items[4];
    int n = dm_items(g_dm_kind, items);
    uint32_t e = Timer::GetRealMs() - g_dm_open_ms;
    float t = (e >= KSS::Motion::Window) ? 1.0f
                                         : Animation::EaseMs(e, KSS::Motion::Window, Animation::EaseOutCubic);
    int hv = -1;
    if (Mouse::mx >= g_dm_x && Mouse::mx < g_dm_x + DM_W && Mouse::my >= g_dm_y + DM_TOP) {
        hv = (Mouse::my - g_dm_y - DM_TOP) / DM_IH;
        if (hv >= n) hv = -1;
    }
    MDraw::Menu(g_dm_x, g_dm_y, DM_W, DM_TOP, DM_IH, items, n, hv, t);
    Graphics::MarkDirty(g_dm_x - 30, g_dm_y - 30, DM_W + 60, dm_h(n) + 70);
}

void Taskbar::RenderClock(){
    // Time + date packed in the right cluster slot.
    char timebuf[8];
    int h12 = clock_h % 12;
    if(h12 == 0) h12 = 12;
    int2(h12, timebuf);
    timebuf[2]=':';
    int2(clock_m, timebuf+3);
    timebuf[5]=0;
    const char* ampm = (clock_h < 12) ? " AM" : " PM";
    char full_time[16] = {0};
    scpy(full_time, timebuf, 16);
    sapp(full_time, ampm, 16);

    // date pulled from the once-per-second cache, not recomputed here.
    char datebuf[16] = {0};
    int_to_str(clock_mon, datebuf, 16);
    sapp(datebuf, "/", 16);
    char daybuf[4]; int_to_str(clock_dom, daybuf, 4); sapp(datebuf, daybuf, 16);
    sapp(datebuf, "/", 16);
    char yearbuf[8]; int_to_str(clock_year, yearbuf, 8); sapp(datebuf, yearbuf, 16);

    int cx = tb_clock_x() + 4;
    Graphics::DrawString(cx, y_pos+6,  full_time, 0xFFF0F0FF, 0xFF000000);
    Graphics::DrawString(cx, y_pos+24, datebuf,   0xFF8898C0, 0xFF000000);
}

void Taskbar::RenderSystemTray(){
    // System tray cluster: bell, network, volume, battery - packed
    // from right to left using helpers.

    // workspace boxes
    {
        int n = Workspaces::Count();
        if (n >= 2) {
            int x0 = tb_ws_x() + 4;
            int cur = Workspaces::Current();
            for (int i = 0; i < n; i++) {
                int bx = x0 + i * TB_WS_BOX, by = y_pos + 11;
                bool on = i == cur;
                Graphics::FillRoundedRect(bx, by, TB_WS_BOX - 4, TASKBAR_HEIGHT - 22, 4, on ? 0xFF4A5CC8 : 0xFF22223A);
                char nb[2]; nb[0] = (char)('1' + i); nb[1] = 0;
                int tw = FontTTF::MeasureText(13.0f, nb, on);
                FontTTF::DrawText(bx + (TB_WS_BOX - 4 - tw) / 2, by + 2, 13.0f, nb, on ? 0xFFFFFFFF : 0xFF8890B0, on);
                if (!on && Workspaces::CountOn(i) > 0)
                    Graphics::FillRect(bx + (TB_WS_BOX - 4) / 2 - 3, by + TASKBAR_HEIGHT - 22 - 4, 6, 2, 0xFF8890B0);
            }
        }
    }

    // a click opens ControlCenter.
    {
        int x = tb_bell_x();
        int by_ = y_pos + 10;
        int bell_h = TASKBAR_HEIGHT - 20;
        // bell body
        Graphics::FillRoundedRect(x+5, by_+1, 10, bell_h-4, 4, 0xFFD0D8F0);
        // bell rim
        Graphics::FillRect(x+3, by_+bell_h-4, 14, 2, 0xFFD0D8F0);
        // clapper
        Graphics::FillRect(x+9, by_+bell_h-2, 2, 2, 0xFFD0D8F0);
    }

    // Network indicator
    {
        int x = tb_net_x();
        WiFi::LinkKind link = WiFi::DetectedLink();
        int bars = WiFi::SignalBars();
        bool up   = WiFi::IsLinkUp();
        unsigned int on  = up ? 0xFFD0D8F0 : 0xFF606080;
        unsigned int off = 0xFF303050;
        if (link == WiFi::LINK_ETHERNET) {
            int ex = x + 4, ey = y_pos + 14;
            Graphics::FillRect(ex, ey + 2, 16, 12, on);
            Graphics::FillRect(ex + 6, ey, 4, 4, on);
            unsigned int pin = up ? 0xFF1A1A24 : 0xFF202030;
            for (int i = 0; i < 4; i++) Graphics::FillRect(ex + 2 + i*4, ey + 12, 2, 2, pin);
        } else {
            for (int i = 0; i < 4; i++) {
                int bh = 5 + i*3;
                unsigned int bc = (i < bars) ? on : off;
                Graphics::FillRect(x + 3 + i*5, y_pos + 26 - bh, 3, bh, bc);
            }
        }
    }

    // Volume speaker icon
    {
        int x = tb_vol_x();
        int vy = y_pos + 14;
        bool muted = AudioMixer::GetMasterMute();
        uint32_t vc = muted ? 0xFF707088 : COL_TRAY_TEXT;
        Graphics::FillRect(x+4, vy+4, 4, 6, vc);
        Graphics::FillRect(x+8, vy+2, 3, 10, vc);
        if (!muted) {
            for(int a=0; a<2; a++) {
                int r = 4 + a*3;
                for(int dy=-r; dy<=r; dy++) {
                    int dx_sq = r*r - dy*dy;
                    if(dx_sq < 0) continue;
                    int dx = 0;
                    while((dx+1)*(dx+1) <= dx_sq) dx++;
                    int px = x + 12 + dx;
                    int py = vy + 7 + dy;
                    if(py >= vy && py < vy+14)
                        Graphics::DrawPixel(px, py, 0xFFAAAABB);
                }
            }
        } else {
            // mute slash
            Graphics::DrawLine(x+12, vy+2, x+22, vy+12, 0xFFE74C3C);
        }
    }

    // Battery
    {
        int bx = tb_bat_x();
        int by_ = y_pos + 14;
        Graphics::FillRoundedRect(bx, by_, 22, 12, 3, 0xFF2A2A44);
        Graphics::FillRect(bx+22, by_+3, 2, 5, 0xFF2A2A44);
        int fill = (battery_pct * 18) / 100;
        if (fill < 2) fill = 2;
        unsigned int bclr = (battery_pct>20) ? 0xFF2ECC71 : 0xFFE74C3C;
        Graphics::FillRoundedRect(bx+2, by_+2, fill, 8, 2, bclr);
    }
}

void Taskbar::RenderStartMenu(){
    // Skip render entirely when fully closed; while closing keep drawing
    // until the eased phase decays to ~0.
    if(!start_menu_open && start_menu_phase <= 0.01f) return;

    float t  = ease_in_out_cubic(start_menu_phase);

    // Slide-up + scale: the menu grows from 92% -> 100% of full height
    // and lifts a few pixels into place.
    int full_h = START_MENU_H;
    int draw_h = (int)(full_h * (0.92f + 0.08f * t) + 0.5f);
    int lift   = (int)((1.0f - t) * 16.0f);

    // left-aligned off the k button (which is anchored to the floating bar) - 
    // above the bar when docked bottom, below it when docked top.
    int mx0, my0;
    tb_start_menu_xy(draw_h, lift, mx0, my0);

    // shadow
    Graphics::FillRoundedRect(mx0+6, my0+6, START_MENU_W, draw_h, 14, 0xFF040408);
    // background
    Graphics::FillRoundedRect(mx0, my0, START_MENU_W, draw_h, 14, COL_START_MENU);
    // border
    Graphics::DrawRect(mx0, my0, START_MENU_W, draw_h, 0xFF2A2A48);
    // Skip drawing the content while still small to avoid jarring text squish.
    if (t < 0.35f) {
        Graphics::MarkDirty(mx0-2, my0-2, START_MENU_W+8, draw_h+10);
        return;
    }

    // header
    Graphics::FillRoundedRect(mx0+1, my0+1, START_MENU_W-2, 52, 14, 0xFF0E0E1C);
    Graphics::FillRect(mx0+1, my0+40, START_MENU_W-2, 13, 0xFF0E0E1C);
    Graphics::DrawString(mx0+16, my0+12, "Kurono OS", 0xFFF0F0FF, 0xFF000000);
    Graphics::DrawString(mx0+16, my0+30, "v1.0", 0xFF606090, 0xFF000000);
    Graphics::FillRect(mx0+16, my0+50, START_MENU_W-32, 1, 0xFF5C8AFF);

    static const char* items[] = {
        " Terminal",
        " File Browser",
        " Calculator",
        " Text Editor",
        " Browser",
        " Media Player",
        " Settings",
        " Task Manager",
        " Clock",
        " Camera",
        "---",
        " Restart Shell",
        " Sign Out",
        " Shutdown",
    };
    static const unsigned int item_accents[] = {
        0xFF2ECC71, 0xFFF39C12, 0xFF9B59B6, 0xFFE74C3C,
        0xFF3498DB, 0xFFE91E63, 0xFF607D8B, 0xFF00BCD4,
        0xFFFF9F0A, 0xFF34C759, 0, 0xFF5C8AFF, 0xFFFFA726, 0xFFFF5252,
    };
    // per-row vector icon for the app launchers (rows 0..7). the separator and
    // the session-control rows (restart/sign out/shutdown) keep their accent bar
    // and carry no icon (-1).
    static const int item_icons[] = {
        AppIcons::TERMINAL, AppIcons::FILES, AppIcons::CALCULATOR, AppIcons::EDITOR,
        AppIcons::BROWSER,  AppIcons::MEDIA, AppIcons::SETTINGS,   AppIcons::TASKS,
        AppIcons::CLOCK, AppIcons::CAMERA, -1, -1, -1, -1,
    };
    static const int nit = 14;

    int iy = my0 + 56;
    for(int i=0;i<nit;i++){
        if(items[i][0]=='-'){
            Graphics::FillRect(mx0+16, iy+6, START_MENU_W-32, 1, 0xFF2A2A48);
            iy += 12;
            continue;
        }
        if (item_icons[i] >= 0){
            // 24px vector glyph on the left; text shifts right to clear it. the
            // accent bar is dropped here since the icon already carries the
            // accent color.
            AppIcons::Draw(item_icons[i], mx0+12, iy+1, 24);
            Graphics::DrawString(mx0+44, iy+4, items[i], COL_ICON_TEXT, 0xFF000000);
        } else {
            if (item_accents[i])
                Graphics::FillRoundedRect(mx0+8, iy+4, 3, 20, 1, item_accents[i]);
            Graphics::DrawString(mx0+20, iy+4, items[i], COL_ICON_TEXT, 0xFF000000);
        }
        iy += 32;
    }
    Graphics::MarkDirty(mx0-2, my0-2, START_MENU_W+8, draw_h+10);
}

void Taskbar::Render(){
    if (UIStyle::Modern()) { RenderModern(); return; }
    int bx = tb_bar_x();
    int by = tb_bar_y();
    int bw = tb_bar_w();
    int bh = tb_bar_h();
    int br = tb_bar_r();

    // Soft drop shadow under the floating bar.  Two stacked alpha
    // fills produce a quick gradient feel without per-pixel maths.
    Graphics::FillRectAlpha(bx + 2, by + bh + 2, bw - 4, 4, 90,  0xFF000000);
    Graphics::FillRectAlpha(bx + 4, by + bh + 6, bw - 8, 3, 50,  0xFF000000);

    // Bar body - rounded "card"
    Graphics::FillRoundedRect(bx, by, bw, bh, br, COL_TASKBAR);
    // Subtle top inner highlight (fakes a glossy edge)
    Graphics::FillRoundedRect(bx, by, bw, 1, 0, COL_TASKBAR_TOP);

    RenderStartButton();
    RenderTaskButtons();
    RenderSystemTray();
    RenderClock();
    RenderStartMenu();
    RenderVolumePopup();

    if (search_active && search_buf[0]) {
        RenderSearchResults();
    }
    dock_menu_render();
}

void Taskbar::RenderSearchResults(){
    // apps database
    static const char* app_names[] = {
        "Terminal", "Files", "Calculator", "Editor",
        "Settings", "Browser", "Media Player", "Task Manager", "Clock"
    };
    static const int app_count = 9;

    // substring matching (case-insensitive)
    int matches[9]; int match_count = 0;
    int qlen = slen(search_buf);
    if (qlen <= 0) return;
    for(int i=0; i<app_count && match_count < 9; i++){
        // check if search_buf is a substring of app_names[i]
        int alen = slen(app_names[i]);
        bool found = false;
        for(int s=0; s <= alen - qlen && !found; s++){
            bool ok = true;
            for(int j=0; j<qlen && ok; j++){
                char a = app_names[i][s+j];
                char b = search_buf[j];
                if(a>='A' && a<='Z') a += 32;
                if(b>='A' && b<='Z') b += 32;
                if(a != b) ok = false;
            }
            if(ok) found = true;
        }
        if(found) matches[match_count++] = i;
    }
    if(match_count == 0){
        // no matches: show "no results" anchored under the search pill.
        int sx = tb_search_x();
        int sw = tb_search_w();
        int sh_ = 36;
        int sy = tb_popup_y(sh_, 4, 0);
        Graphics::FillRoundedRect(sx, sy, sw, sh_, 10, 0xFF141424);
        Graphics::DrawRect(sx, sy, sw, sh_, 0xFF2A2A48);
        Graphics::DrawString(sx+12, sy+10, "No results", 0xFF606080, 0xFF000000);
        Graphics::MarkDirty(sx-2, sy-2, sw+8, sh_+8);
        return;
    }

    int sx = tb_search_x();
    int sh = match_count * 30 + 12;
    int sy = tb_popup_y(sh, 4, 0);
    int sw = tb_search_w();

    // shadow + bg
    Graphics::FillRoundedRect(sx+4, sy+4, sw, sh, 10, 0xFF060610);
    Graphics::FillRoundedRect(sx, sy, sw, sh, 10, 0xFF141424);
    Graphics::DrawRect(sx, sy, sw, sh, 0xFF2A2A48);

    int iy = sy + 6;
    for(int i=0; i<match_count; i++){
        Graphics::DrawString(sx+12, iy+6, app_names[matches[i]], 0xFFD0D0E0, 0xFF000000);
        iy += 30;
    }
    Graphics::MarkDirty(sx-2, sy-2, sw+8, sh+8);
}

void Taskbar::RenderVolumePopup(){
    if(!volume_popup_open && volume_popup_phase <= 0.01f) return;
    float t = ease_in_out_cubic(volume_popup_phase);

    int pop_w = 52, pop_h_full = 180;
    int pop_h = (int)(pop_h_full * (0.5f + 0.5f * t) + 0.5f);
    int pop_x, pop_y;
    tb_volume_popup_xy(pop_h, (int)((1.0f - t) * 10.0f), pop_x, pop_y);

    // shadow + background
    Graphics::FillRoundedRect(pop_x+4, pop_y+4, pop_w, pop_h, 8, 0xFF060610);
    Graphics::FillRoundedRect(pop_x, pop_y, pop_w, pop_h, 8, 0xFF181828);
    Graphics::DrawRect(pop_x, pop_y, pop_w, pop_h, 0xFF333355);
    Graphics::MarkDirty(pop_x-4, pop_y-4, pop_w+12, pop_h_full+16);
    if (t < 0.55f) return;   // skip content while still squat - looks smoother

    // mute/unmute icon at top
    int icon_cx = pop_x + pop_w/2;
    bool muted = AudioMixer::GetMasterMute();
    if (!volume_slider_dragging) volume_slider_val = AudioMixer::GetMasterVolume();   // the keys and the headphones move it too
    if(muted){
        Graphics::DrawString(icon_cx-8, pop_y+8, "XX", 0xFFE74C3C, 0xFF000000);
    } else {
        // speaker icon
        Graphics::FillRect(icon_cx-5, pop_y+12, 4, 8, COL_WHITE);
        Graphics::FillRect(icon_cx-1, pop_y+9, 3, 14, COL_WHITE);
        Graphics::DrawCircle(icon_cx+7, pop_y+16, 4, COL_WHITE);
    }

    // vertical slider track
    int track_x = pop_x + pop_w/2 - 2;
    int track_y = pop_y + 36;
    int track_h = 110;
    // track background
    Graphics::FillRect(track_x, track_y, 4, track_h, 0xFF2A2A44);

    // filled portion (bottom = 0%, top = 100%)
    int fill_h = (volume_slider_val * track_h) / 100;
    if(fill_h > 0){
        Graphics::FillRect(track_x, track_y + track_h - fill_h, 4, fill_h, 0xFF5C8AFF);
    }

    // slider knob
    int knob_y = track_y + track_h - fill_h - 6;
    if(knob_y < track_y - 6) knob_y = track_y - 6;
    Graphics::FillCircle(track_x + 2, knob_y + 6, 7, COL_WHITE);
    Graphics::DrawCircle(track_x + 2, knob_y + 6, 7, 0xFF5C8AFF);

    // volume percentage text
    char vol_str[8];
    int_to_str(volume_slider_val, vol_str, 8);
    sapp(vol_str, "%", 8);
    int tw = slen(vol_str) * 8;
    Graphics::DrawString(icon_cx - tw/2, pop_y + pop_h - 20, vol_str, COL_TRAY_TEXT, 0xFF000000);
}

bool Taskbar::HandleClick(int mx,int my){
    if(volume_popup_open && volume_popup_phase > 0.5f){
        int pop_w = 52, pop_h = 180;
        int pop_x, pop_y;
        tb_volume_popup_xy(pop_h, 0, pop_x, pop_y);

        if(mx>=pop_x && mx<pop_x+pop_w && my>=pop_y && my<pop_y+pop_h){
            if(my < pop_y + 32){
                tb_toggle_mute();
                return true;
            }
            int track_y = pop_y + 36, track_h = 110;
            if(my >= track_y - 6 && my <= track_y + track_h + 6){
                int rel = track_y + track_h - my;
                int vol = (rel * 100) / track_h;
                if(vol < 0) vol = 0; if(vol > 100) vol = 100;
                volume_slider_val = vol;
                tb_set_volume(vol);
                volume_slider_dragging = true;
            }
            return true;
        }
        VolumePopupSet(false);
    }

    // popups (start menu / search results) float off the bar: above it for a
    // bottom dock (my < y_pos), below it for a top dock. handle those clicks
    // here; bar-row clicks fall through to the widgets below.
    bool off_bar = cfg_position_top ? (my >= y_pos + TASKBAR_HEIGHT) : (my < y_pos);
    if (UIStyle::Modern()) off_bar = true;     // menus hang off the menu bar
    if(off_bar){
        // start menu handling
        if(start_menu_open){
            int mx0, my0;
            tb_start_menu_xy(START_MENU_H, 0, mx0, my0);
            int item = Theme::Active() ? ThemeShell::Launcher(screen_width,screen_height,mx,my,0) : -1;
            if (item == ThemeShell::LAUNCH_SEARCH) { StartMenuSet(false); SearchPanel::Request(); return true; }
            if(Theme::Active() ? item != -1 : (mx>=mx0 && mx<mx0+START_MENU_W && my>=my0 && my<my0+START_MENU_H)){
                int iy = my0 + 56;
                static const int nit = 14;
                for(int i=0;i<nit;i++){
                    if(i==10){ iy+=12; continue; }
                    if(Theme::Active() ? item == i : (my>=iy && my<iy+32)){
                        StartMenuSet(false);
                        HwTrial::NoteUse();
                        switch(i){
                            case 0: DesktopEnvironment::LaunchTerminal(); break;
                            case 1: DesktopEnvironment::LaunchFileBrowser(); break;
                            case 2: DesktopEnvironment::LaunchCalculator(); break;
                            case 3: DesktopEnvironment::LaunchTextEditor(); break;
                            case 4: DesktopEnvironment::LaunchBrowser(); break;
                            case 5: DesktopEnvironment::LaunchMediaPlayer(); break;
                            case 6: DesktopEnvironment::LaunchSettings(); break;
                            case 7: DesktopEnvironment::LaunchTaskManager(); break;
                            case 8: DesktopEnvironment::LaunchClock(); break;
                            case 9: DesktopEnvironment::LaunchCamera(); break;
                            case 11: KuronoShell::Init(); TerminalApp::Init();
                                    DesktopEnvironment::LaunchTerminal(); break;
                            case 12: DesktopEnvironment::RequestLogout(); break;
                            // shutdown: the one power sequence saves, stops
                            // services and power-offs (acpi s5).
                            case 13: PowerManager::Request(PowerManager::ACTION_SHUTDOWN, "start menu"); break;
                        }
                        return true;
                    }
                    iy+=32;
                }
                return true;
            }
            StartMenuSet(false);
            // a click on the logo while the menu is open just closes it.
            if (UIStyle::Modern() && my >= mbar_y() && my < mbar_y() + mbar_h() && mx < 44) return true;
        }
        if (UIStyle::Modern()) return HandleClickModern(mx, my);
        // search results click
        if(search_active && search_buf[0]){
            // check if click is in search results area
            static const char* sr_names[] = {
                "Terminal","Files","Calculator","Editor",
                "Settings","Browser","Media Player","Task Manager","Clock"
            };
            int qlen = slen(search_buf);
            int matches2[9]; int mc2=0;
            for(int i=0;i<9 && mc2<9;i++){
                int alen = slen(sr_names[i]); bool found=false;
                for(int s=0;s<=alen-qlen && !found;s++){
                    bool ok=true;
                    for(int j=0;j<qlen && ok;j++){
                        char a=sr_names[i][s+j], b=search_buf[j];
                        if(a>='A'&&a<='Z') a+=32; if(b>='A'&&b<='Z') b+=32;
                        if(a!=b) ok=false;
                    }
                    if(ok) found=true;
                }
                if(found) matches2[mc2++]=i;
            }
            if(mc2 > 0){
                int sh2 = mc2*30+12, sy2 = tb_popup_y(sh2, 4, 0), sx2=tb_search_x(), sw2=tb_search_w();
                if(mx>=sx2 && mx<sx2+sw2 && my>=sy2 && my<sy2+sh2){
                    int ry = sy2+6;
                    for(int i=0;i<mc2;i++){
                        if(my>=ry && my<ry+30){
                            search_active=false; search_buf[0]=0; search_len=0;
                            switch(matches2[i]){
                                case 0: DesktopEnvironment::LaunchTerminal(); break;
                                case 1: DesktopEnvironment::LaunchFileBrowser(); break;
                                case 2: DesktopEnvironment::LaunchCalculator(); break;
                                case 3: DesktopEnvironment::LaunchTextEditor(); break;
                                case 4: DesktopEnvironment::LaunchSettings(); break;
                                case 5: DesktopEnvironment::LaunchBrowser(); break;
                                case 6: DesktopEnvironment::LaunchMediaPlayer(); break;
                                case 7: DesktopEnvironment::LaunchTaskManager(); break;
                                case 8: DesktopEnvironment::LaunchClock(); break;
                            }
                            return true;
                        }
                        ry+=30;
                    }
                    return true;
                }
            }
        }
        return false;
    }

    // a click that is neither off-bar (handled above) nor inside the bar row is
    // in the thin wallpaper gap on the bar's far side - pass it through rather
    // than swallow it (swallowing it is what broke all input with a top dock).
    if(my < y_pos || my >= y_pos + TASKBAR_HEIGHT){
        StartMenuSet(false);
        VolumePopupSet(false);
        search_active = false;
        return false;
    }

    // a workspace box goes to that workspace
    {
        int n = Workspaces::Count();
        int x0 = tb_ws_x() + 4;
        if (n >= 2 && mx >= x0 && mx < x0 + n * TB_WS_BOX) {
            int i = (mx - x0) / TB_WS_BOX;
            if (i >= 0 && i < n) { Workspaces::SwitchTo(i); return true; }
        }
    }

    // K button - anchored to the floating bar's left edge
    {
        int k_x = tb_bar_x() + 6;
        if(mx>=k_x && mx<k_x+44 && my>=y_pos+4 && my<y_pos+TASKBAR_HEIGHT-4){
            StartMenuSet(!start_menu_open);
            VolumePopupSet(false);
            search_active = false;
            return true;
        }
    }

    // Quick-launch pinned icons
    {
        int strip_x = tb_pin_strip_x();
        int strip_y = tb_bar_y() + (TASKBAR_HEIGHT - TB_PIN_SZ) / 2;
        for (int i = 0; i < TB_PINNED_COUNT; i++) {
            int ix = strip_x + i * (TB_PIN_SZ + TB_PIN_GAP);
            if (mx >= ix && mx < ix + TB_PIN_SZ &&
                my >= strip_y && my < strip_y + TB_PIN_SZ) {
                PinnedLaunched(i);                 // spring bounce feedback
                if (tb_pinned[i].launch) tb_pinned[i].launch();
                StartMenuSet(false);
                VolumePopupSet(false);
                search_active   = false;
                return true;
            }
        }
    }

    // Search pill
    {
        int sb_x = tb_search_x(), sb_w = tb_search_w();
        if(mx>=sb_x && mx<sb_x+sb_w && my>=y_pos+7 && my<y_pos+TASKBAR_HEIGHT-7){
            search_active = true;
            search_cursor_t0_ms = Timer::GetRealMs();
            StartMenuSet(false);
            VolumePopupSet(false);
            return true;
        }
    }

    // Task buttons - centered, layout matches RenderTaskButtons.
    {
        int win_ids[WM_MAX_WINDOWS];
        int wcount = 0;
        Window* wlist = WindowManager::GetWindows();
        for(int i=0;i<WM_MAX_WINDOWS && wcount<WM_MAX_WINDOWS;i++){
            Window* w = &wlist[i];
            if(w->state!=WIN_CLOSED){
                win_ids[wcount++] = w->id;
            }
        }
        int bw=40, gap2=4;
        int total_w = wcount*bw + (wcount>1?(wcount-1)*gap2:0);
        int center = tb_bar_x() + tb_bar_w() / 2;
        int x = center - total_w/2;
        int min_x = tb_search_x() + tb_search_w() + 12;
        int max_x = tb_cluster_left() - 8;
        if(x < min_x) x = min_x;

        for(int i=0;i<wcount;i++){
            Window* w = WindowManager::GetWindow(win_ids[i]);
            if(!w || w->state==WIN_CLOSED) continue;
            if(x + bw > max_x) break;
            if(mx>=x && mx<x+bw){
                // minimized -> restore (the old direct state write left
                // visible=false, so the window never came back); focused ->
                // minimize (standard taskbar toggle); else raise + focus
                // (BringToFront alone never moved keyboard focus).
                if(w->state==WIN_MINIMIZED || w->anim_kind==3){
                    WindowManager::Unminimize(w->id);
                    WindowManager::Focus(w->id);
                    WindowManager::BringToFront(w->id);
                } else if(WindowManager::GetFocusedIndex() == w->id){
                    WindowManager::Minimize(w->id);
                } else {
                    WindowManager::Focus(w->id);
                    WindowManager::BringToFront(w->id);
                }
                return true;
            }
            x += bw + gap2;
        }
    }

    // Right cluster: bell, network, volume, battery, clock.
    {
        // Volume icon - opens dedicated volume popup
        int vol_x3 = tb_vol_x();
        if(mx>=vol_x3 && mx<vol_x3+TB_VOL_W && my>=y_pos){
            bool was_open = volume_popup_open;
            VolumePopupSet(!was_open);
            StartMenuSet(false);
            if(volume_popup_open)
                volume_slider_val = AudioMixer::GetMasterVolume();
            return true;
        }

        // Anything else in the cluster (bell / network / battery / clock)
        // opens the Control Center.
        int cluster_left  = tb_bell_x() - 4;
        int cluster_right = tb_bar_x() + tb_bar_w();
        if(mx >= cluster_left && mx < cluster_right && my >= y_pos){
            ControlCenter::ToggleAt(mx, y_pos);
            VolumePopupSet(false);
            StartMenuSet(false);
            search_active     = false;
            return true;
        }
    }

    StartMenuSet(false);
    VolumePopupSet(false);
    search_active=false;
    return true;
}

void Taskbar::Update(){
    // refresh the clock from the real rtc-backed time at most once per second
    // instead of every render frame; renderclock() reads the cached fields.
    uint32_t now = Timer::GetRealMs();
    if (clock_last_update_ms != 0 && (now - clock_last_update_ms) < 1000) return;
    clock_last_update_ms = now;
    Battery::Tick();
    if (Battery::Present()) battery_pct = Battery::Percent();
    DateTime dt = TimeManager::NowLocalDateTime();
    clock_h = dt.h;
    clock_m = dt.m;
    clock_mon = dt.mon;
    clock_dom = dt.dom;
    clock_year = dt.year;
    clock_dow = dt.dow;
}

void Taskbar::Tick(uint32_t delta_ms, int mx, int my){
    if (delta_ms == 0) delta_ms = 1;
    if (delta_ms > 100) delta_ms = 100;   // ignore huge stalls
    if (UIStyle::Modern()) TickModern(delta_ms, mx, my);

    // Start menu phase (220 ms open, 160 ms close)
    {
        uint32_t now = Timer::GetRealMs();
        uint32_t dur = start_menu_anim_opening ? 220u : 160u;
        uint32_t e   = now - start_menu_anim_start_ms;
        float raw    = (e >= dur) ? 1.0f : (float)e / (float)dur;
        start_menu_phase = start_menu_anim_opening ? raw : (1.0f - raw);
    }
    // Volume popup phase (180 ms / 140 ms)
    {
        uint32_t now = Timer::GetRealMs();
        uint32_t dur = volume_popup_anim_opening ? 180u : 140u;
        uint32_t e   = now - volume_popup_anim_start_ms;
        float raw    = (e >= dur) ? 1.0f : (float)e / (float)dur;
        volume_popup_phase = volume_popup_anim_opening ? raw : (1.0f - raw);
    }

    // Pinned-icon hover phase - ease toward 1 if hovered, 0 if not
    int strip_x = tb_pin_strip_x();
    int strip_y = tb_bar_y() + (TASKBAR_HEIGHT - TB_PIN_SZ) / 2;
    int hover = -1;
    if (my >= strip_y - 4 && my < strip_y + TB_PIN_SZ + 4) {
        for (int i = 0; i < TB_PINNED_COUNT; i++) {
            int ix = strip_x + i * (TB_PIN_SZ + TB_PIN_GAP);
            if (mx >= ix - 2 && mx < ix + TB_PIN_SZ + 2) { hover = i; break; }
        }
    }
    pinned_hover_target = hover;
    // rate: ~1.0 / 140ms toward target -> approximately 7px per frame
    // at 60fps.  Ease-out cubic curve applied at render time.
    for (int i = 0; i < TB_PINNED_COUNT && i < 8; i++) {
        float target = (i == hover) ? 1.0f : 0.0f;
        pinned_hover_phase[i] = approach(pinned_hover_phase[i], target,
                                        1.0f / 140.0f, delta_ms);
    }
}

bool Taskbar::IsAnimating(){
    // dock magnification glides in and out. "animating" means a value is still travelling
    // to its target, not that it is non-zero; otherwise a pointer resting on the dock or
    // pinned icon would keep the gui loop rendering at full refresh rate.
    if (UIStyle::Modern())
        for (int i = 0; i < 24; i++) {
            float d = dock_scale[i] - g_dock_target[i];
            if (d > 0.003f || d < -0.003f) return true;
        }
    // open popups animate; closing ones keep a decaying phase until ~0.
    // kurono.gui.rest (default): an open popup that has finished moving draws
    // only when something changes, like the rest of the desktop.
    if (!FrameCost::g_gui_rest) {
        if (start_menu_open   || start_menu_phase   > 0.01f) return true;
        if (volume_popup_open || volume_popup_phase > 0.01f) return true;
    } else {
        const uint32_t t = Timer::GetRealMs();
        if ((start_menu_open   || start_menu_phase   > 0.01f) && t - start_menu_anim_start_ms   < 280u) return true;
        if ((volume_popup_open || volume_popup_phase > 0.01f) && t - volume_popup_anim_start_ms < 240u) return true;
    }
    if (BatteryMenu::IsAnimating() || BatteryCritical::IsActive() || HotPanel::IsActive()) return true;
    if (CameraPrompt::IsActive()) return true;   // batt pair
    // hover-lift on pinned icons eases out after the pointer leaves.
    for (int i = 0; i < TB_PINNED_COUNT && i < 8; i++) {
        float t = (i == pinned_hover_target) ? 1.0f : 0.0f;
        float d = pinned_hover_phase[i] - t;
        if (d > 0.01f || d < -0.01f) return true;
    }
    // a launch bounce is in flight until ~Motion::Window after the tap.
    uint32_t now = Timer::GetRealMs();
    for (int i = 0; i < TB_PINNED_COUNT && i < 8; i++)
        if (pinned_launch_ms[i] && (now - pinned_launch_ms[i]) < (UIStyle::Modern() ? 900u : (uint32_t)KSS::Motion::Window)) return true;   // the dock's two-hop bounce
    // blinking search cursor needs periodic repaint while typing.
    if (search_active) return true;
    return false;
}

//  desktop (icons + wallpaper)
int           Desktop::screen_width    = 0;
int           Desktop::screen_height   = 0;
unsigned int  Desktop::wallpaper_color = COL_DESK_BG;
DesktopIcon   Desktop::icons[DESKTOP_MAX_ICONS];
int           Desktop::icon_count      = 0;
int           Desktop::selected_icon   = -1;
bool          Desktop::context_menu_open = false;
int           Desktop::context_menu_x  = 0;
int           Desktop::context_menu_y  = 0;
uint32_t      Desktop::context_menu_open_ms = 0;
int           Desktop::context_menu_target = -1;
int           Desktop::new_folder_counter  = 1;
int           Desktop::new_file_counter    = 1;
bool          Desktop::icon_dragging       = false;
bool          Desktop::icon_drag_moved     = false;
int           Desktop::drag_icon           = -1;
int           Desktop::drag_offset_x       = 0;
int           Desktop::drag_offset_y       = 0;
int           Desktop::drag_start_x        = 0;
int           Desktop::drag_start_y        = 0;
uint32_t      Desktop::last_file_sync_ms   = 0;
uint32_t*     Desktop::gradient_cache  = nullptr;
int           Desktop::gradient_cache_h = 0;
size_t        Desktop::gradient_cache_bytes = 0;
bool          Desktop::have_image_wallpaper = false;
uint8_t*      Desktop::wallpaper_src       = nullptr;
// a builtin wallpaper already lives in rodata for the whole boot; point the
// scaler straight at it instead of copying 2 mb into the pmm.
static bool   g_wallpaper_src_borrowed     = false;
int           Desktop::wallpaper_src_w     = 0;
int           Desktop::wallpaper_src_h     = 0;
int           Desktop::wallpaper_src_order = 0;
size_t        Desktop::wallpaper_src_bytes = 0;

int      Desktop::cfg_icon_size     = ICON_SIZE;
int      Desktop::cfg_spacing_x    = ICON_SPACING_X;
int      Desktop::cfg_spacing_y    = ICON_SPACING_Y;
int      Desktop::cfg_margin_x     = ICON_MARGIN_X;
int      Desktop::cfg_margin_y     = ICON_MARGIN_Y;
uint32_t Desktop::cfg_col_desk_bg  = COL_DESK_BG;
uint32_t Desktop::cfg_col_icon_text= COL_ICON_TEXT;
uint32_t Desktop::cfg_col_icon_sel = COL_ICON_SEL;
uint32_t Desktop::cfg_col_ctx_bg   = 0xFF121228;
uint32_t Desktop::cfg_col_ctx_border = 0xFF5C8AFF;
uint32_t Desktop::cfg_col_ctx_text = COL_ICON_TEXT;
int      Desktop::cfg_ctx_item_h   = 30;
int      Desktop::cfg_ctx_width    = 180;
bool     Desktop::cfg_allow_edit   = true;

float    Desktop::icon_hover_phase[DESKTOP_MAX_ICONS] = {0};
int      Desktop::icon_hover_target  = -1;
uint32_t Desktop::icon_anim_last_ms  = 0;
uint32_t Desktop::last_render_ms     = 0;
int      Desktop::hovered_icon       = -1;

void Desktop::ReloadFromConfig(){
    cfg_icon_size    = UIConfig::Int  ("desktop.icon_size",       ICON_SIZE);
    cfg_spacing_x    = UIConfig::Int  ("desktop.icon_spacing_x",  ICON_SPACING_X);
    cfg_spacing_y    = UIConfig::Int  ("desktop.icon_spacing_y",  ICON_SPACING_Y);
    cfg_margin_x     = UIConfig::Int  ("desktop.icon_margin_x",   ICON_MARGIN_X);
    cfg_margin_y     = UIConfig::Int  ("desktop.icon_margin_y",   ICON_MARGIN_Y);
    cfg_col_desk_bg  = UIConfig::Color("desktop.bg",              COL_DESK_BG);
    cfg_col_icon_text= UIConfig::Color("desktop.icon_text",       COL_ICON_TEXT);
    cfg_col_icon_sel = UIConfig::Color("desktop.icon_selected",   COL_ICON_SEL);
    cfg_col_ctx_bg   = UIConfig::Color("ctxmenu.bg",              0xFF121228);
    cfg_col_ctx_border = UIConfig::Color("ctxmenu.border",        0xFF5C8AFF);
    cfg_col_ctx_text = UIConfig::Color("ctxmenu.text",            COL_ICON_TEXT);
    cfg_ctx_item_h   = UIConfig::Int  ("ctxmenu.item_h",          30);
    cfg_ctx_width    = UIConfig::Int  ("ctxmenu.width",            180);
    cfg_allow_edit   = UIConfig::Bool ("desktop.allow_edit",       true);
    ArrangeIcons();
}

// a plain colour is up: the picture it replaced must not be scaled back over it
static bool g_wp_plain = false;

void Desktop::Init(int sw,int sh){
    screen_width=sw; screen_height=sh;
    if (!g_wp_plain) wallpaper_color=COL_DESK_BG;   // the saved colour is set before the desktop starts
    icon_count=0; selected_icon=-1;
    context_menu_open=false;
    context_menu_target=-1;
    icon_hover_target = -1;
    hovered_icon = -1;
    for (int i = 0; i < DESKTOP_MAX_ICONS; i++) icon_hover_phase[i] = 0.0f;

    ReloadFromConfig();

    // ensure desktop directory exists in kvfs for user files
    KVFS::Mkdirs("/home/user/Desktop");

    // default desktop icons
    AddIcon("Terminal",    "/usr/bin/terminal",      2);
    AddIcon("Files",       "/usr/bin/filebrowser",   2);
    AddIcon("Calculator",  "/usr/bin/calc",          2);
    AddIcon("Editor",      "/usr/bin/editor",        2);
    AddIcon("Settings",    "/usr/bin/settings",      2);
    AddIcon("Task Manager","/usr/bin/tasks",         3);
    AddIcon("Browser",     "/usr/bin/browser",       2);
    AddIcon("Home",        "/home/user",             1);
    AddIcon("Media",       "/usr/bin/mediaplayer",   2);
    AddIcon("Clock",       "/usr/bin/clock",         2);
    AddIcon("Debug Mode",  "/usr/bin/debugmode",     2);
    if (!InstallerGUI::IsInstalled() && InstallerService::PayloadAvailable())
        AddIcon("Install Kurono", "/usr/bin/installer", 2);

    ArrangeIcons();
    RefreshFiles();
}

void Desktop::AddIcon(const char* name,const char* path,int tp){
    if(icon_count>=DESKTOP_MAX_ICONS)return;
    DesktopIcon* ic=&icons[icon_count];
    icon_hover_phase[icon_count] = 0.0f;
    icon_count++;
    scpy(ic->name,name,32);
    scpy(ic->path,path,DESKTOP_ICON_PATH_MAX);
    ic->icon_type=tp;
    ic->selected=false;
    ic->x=0; ic->y=0;
}

int Desktop::FindIconByPath(const char* path){
    for(int icon_index=0;icon_index<icon_count;icon_index++){
        if(seq(icons[icon_index].path,path)) return icon_index;
    }
    return -1;
}

bool Desktop::IsDesktopFileIcon(const DesktopIcon* icon){
    if(!icon) return false;
    if(icon->icon_type!=0 && icon->icon_type!=1) return false;
    return starts_with(icon->path,"/home/user/Desktop/");
}

void Desktop::ClampIcon(int index){
    if(index<0 || index>=icon_count) return;
    int icon_sz = cfg_icon_size;
    int min_x = 4;
    int min_y = 4 + Taskbar::TopInset();
    int max_x = screen_width - icon_sz - 8;
    int max_y = Taskbar::GetY() - icon_sz - 26;
    if (Theme::Active()) {
        Theme::Insets in = Theme::ShellInsets();
        min_x += in.l; max_x -= in.r;
    }
    if(max_x < min_x) max_x = min_x;
    if(max_y < min_y) max_y = screen_height - icon_sz - 8;
    if(icons[index].x < min_x) icons[index].x = min_x;
    if(icons[index].x > max_x) icons[index].x = max_x;
    if(icons[index].y < min_y) icons[index].y = min_y;
    if(icons[index].y > max_y) icons[index].y = max_y;
}

void Desktop::PlaceIcon(int index){
    if(index<0 || index>=icon_count) return;
    // the last row ClampIcon leaves alone: a slot below it was pushed back up onto the icon above
    int last_y = Taskbar::GetY() - cfg_icon_size - 26;
    if(last_y < 4 + Taskbar::TopInset()) last_y = screen_height - cfg_icon_size - 8;
    const Theme::Insets in = Theme::ShellInsets();
    for(int slot_x=cfg_margin_x+in.l;slot_x<screen_width-cfg_icon_size-in.r;slot_x+=cfg_spacing_x){
        for(int slot_y=cfg_margin_y+Taskbar::TopInset();slot_y<=last_y;slot_y+=cfg_spacing_y){
            bool occupied=false;
            for(int other_index=0;other_index<icon_count;other_index++){
                if(other_index==index) continue;
                int delta_x = icons[other_index].x - slot_x;
                int delta_y = icons[other_index].y - slot_y;
                if(delta_x<0) delta_x=-delta_x;
                if(delta_y<0) delta_y=-delta_y;
                if(delta_x < cfg_spacing_x/2 && delta_y < cfg_spacing_y/2){ occupied=true; break; }
                if(delta_x < cfg_icon_size && delta_y < cfg_icon_size+20){ occupied=true; break; }   // name included
            }
            if(!occupied){
                icons[index].x = slot_x;
                icons[index].y = slot_y;
                ClampIcon(index);
                return;
            }
        }
    }
    ClampIcon(index);
}

void Desktop::SettleIcon(int index){
    if(index<0 || index>=icon_count) return;
    const int x = icons[index].x, y = icons[index].y;
    ClampIcon(index);
    if(icons[index].x == x && icons[index].y == y) return;
    for(int i=0;i<icon_count;i++){
        if(i==index) continue;
        int dx = icons[i].x - icons[index].x, dy = icons[i].y - icons[index].y;
        if(dx<0) dx=-dx;
        if(dy<0) dy=-dy;
        if(dx < cfg_icon_size && dy < cfg_icon_size+20){ PlaceIcon(index); return; }
    }
}

void Desktop::AddOrUpdateDesktopFile(const char* name, bool is_dir){
    if(!name || !name[0] || name[0]=='.') return;
    char path[DESKTOP_ICON_PATH_MAX];
    scpy(path,"/home/user/Desktop/",DESKTOP_ICON_PATH_MAX);
    sapp(path,name,DESKTOP_ICON_PATH_MAX);
    int existing = FindIconByPath(path);
    int icon_type = is_dir ? 1 : 0;
    if(existing>=0){
        scpy(icons[existing].name,name,32);
        icons[existing].icon_type = icon_type;
        SettleIcon(existing);
        return;
    }
    if(icon_count>=DESKTOP_MAX_ICONS) return;
    AddIcon(name,path,icon_type);
    PlaceIcon(icon_count-1);
}

void Desktop::RefreshFiles(){
    KVFS::Mkdirs("/home/user/Desktop");
    // the icon set changes here without any damage (only the ui dirty flag):
    // under the damage scissor the added or dropped icon never reached the
    // screen. a signature of the set before and after, a full repaint when it
    // differs.
    auto icon_sig = [&]() {
        uint32_t h = 2166136261u + (uint32_t)icon_count;
        for (int i = 0; i < icon_count; i++) {
            h = (h ^ (uint32_t)icons[i].x) * 16777619u;
            h = (h ^ (uint32_t)icons[i].y) * 16777619u;
            for (const char* c = icons[i].name; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
        }
        return h;
    };
    const uint32_t sig_before = icon_sig();

    for(int icon_index=0;icon_index<icon_count;){
        if(IsDesktopFileIcon(&icons[icon_index]) && !KVFS::Exists(icons[icon_index].path)){
            for(int shift_index=icon_index;shift_index<icon_count-1;shift_index++){
                icons[shift_index]=icons[shift_index+1];
                icon_hover_phase[shift_index] = icon_hover_phase[shift_index+1];
            }
            icon_count--;
            if (icon_count >= 0 && icon_count < DESKTOP_MAX_ICONS)
                icon_hover_phase[icon_count] = 0.0f;
            if(selected_icon==icon_index) selected_icon=-1;
            else if(selected_icon>icon_index) selected_icon--;
            if(drag_icon==icon_index) drag_icon=-1;
            else if(drag_icon>icon_index) drag_icon--;
            if(icon_hover_target==icon_index) icon_hover_target=-1;
            else if(icon_hover_target>icon_index) icon_hover_target--;
            if(hovered_icon==icon_index) hovered_icon=-1;
            else if(hovered_icon>icon_index) hovered_icon--;
            continue;
        }
        icon_index++;
    }

    // twice a second on the gui cpu: a folder on the data volume is only read again
    // when its time changed, and for 2 s after, since that time counts in seconds
    {
        static uint64_t seen_mtime=0, seen_ino=0; static int again=0;
        KVFSStatInfo ds;
        if(KVFS::StatInfo("/home/user/Desktop",&ds,false)==KVFS_OK){
            if(ds.dev==1 || ds.mtime!=seen_mtime || ds.ino!=seen_ino){ again=5; seen_mtime=ds.mtime; seen_ino=ds.ino; }
            if(again>0){
                again--;
                int n=0;
                KVFSEntry* kids=KVFS::ListCopy("/home/user/Desktop",&n);
                for(int k=0;k<n;k++) AddOrUpdateDesktopFile(kids[k].name, kids[k].type==KVFS_DIR || kids[k].type==KVFS_MOUNTPOINT);
                if(kids) KernelHeap::Free(kids);
            }
        }
    }
    SyncFirefoxIcon();
    last_file_sync_ms = Timer::GetRealMs();
    if (Graphics::ScissorEnabled() && icon_sig() != sig_before) Graphics::MarkFullScreenDirty();
}

void Desktop::SyncFirefoxIcon(){
    // show the firefox icon when it is installed in the live tree or on the disk, unless
    // the user deleted it. the disk answer comes from a boot cache, because the gui
    // process must not touch the filesystem while the shell may be restoring it.
    bool user_wants = UIConfig::Int("desktop.firefox_icon", 1) != 0;
    bool installed  = FirefoxLauncher::IsInstalled();
    bool present = installed || PersistStore::HasPersistedFirefoxCached();
    int idx = FindIconByPath("/apps/firefox/firefox");
    if(present && user_wants && idx < 0 && icon_count < DESKTOP_MAX_ICONS){
        AddIcon("Firefox", "/apps/firefox/firefox", 2);
        PlaceIcon(icon_count - 1);
        Graphics::MarkUIDirty();
    } else if((!present || !user_wants) && idx >= 0){
        DropIconAt(idx);
        Graphics::MarkUIDirty();
    }
}

static void icons_arranged();
void Desktop::ArrangeIcons(){
    icons_arranged();
    int gx = cfg_margin_x + Theme::ShellInsets().l;
    int gy = cfg_margin_y + Taskbar::TopInset();
    int tb_h = Taskbar::cfg_height;
    int col_h = screen_height - tb_h - cfg_margin_y - 40;
    for(int i=0;i<icon_count;i++){
        icons[i].x = gx;
        icons[i].y = gy;
        gy += cfg_spacing_y;
        if(gy > col_h){
            gy = cfg_margin_y + Taskbar::TopInset();
            gx += cfg_spacing_x;
        }
    }
}

void Desktop::DropIconAt(int index){
    if(index<0 || index>=icon_count) return;
    // shift remaining icons (and their hover phases) down one slot.
    for(int i=index;i<icon_count-1;i++){
        icons[i]=icons[i+1];
        icon_hover_phase[i] = icon_hover_phase[i+1];
    }
    icon_count--;
    if (icon_count >= 0 && icon_count < DESKTOP_MAX_ICONS)
        icon_hover_phase[icon_count] = 0.0f;
    if(selected_icon==index) selected_icon=-1;
    else if(selected_icon>index) selected_icon--;
    if(drag_icon==index) drag_icon=-1;
    else if(drag_icon>index) drag_icon--;
    if(icon_hover_target==index) icon_hover_target=-1;
    else if(icon_hover_target>index) icon_hover_target--;
    if(hovered_icon==index) hovered_icon=-1;
    else if(hovered_icon>index) hovered_icon--;
}

void Desktop::RemoveIcon(int index){
    if(index<0 || index>=icon_count) return;
    if(IsDesktopFileIcon(&icons[index])){
        const char* p = icons[index].path;
        if(KVFS::IsDir(p)){
            KVFS::Rmdir(p);
        } else if(KVFS::IsFile(p)){
            KVFS::Unlink(p);
        }
    }
    // deleting the firefox app icon is a persisted user choice - it stays
    // gone across boots until a fresh install re-enables it.
    if(icons[index].icon_type==2 && starts_with(icons[index].path,"/apps/firefox/"))
        UIConfig::SetInt("desktop.firefox_icon", 0, true);
    DropIconAt(index);
    RefreshFiles();
    FileManagerApp::NotifyFilesystemChanged("/home/user/Desktop");
}

bool Desktop::CreateFolderInteractive(){
    if(!cfg_allow_edit || icon_count>=DESKTOP_MAX_ICONS) return false;
    // build name "new folder", "new folder 2", etc.
    char name[32]; char path[64];
    if(new_folder_counter==1){
        scpy(name,"New Folder",32);
    } else {
        scpy(name,"New Folder ",32);
        char nb[8]; int_to_str(new_folder_counter,nb,8);
        sapp(name,nb,32);
    }
    scpy(path,"/home/user/Desktop/",64); sapp(path,name,64);
    new_folder_counter++;
    KVFS::Mkdirs(path);
    RefreshFiles();
    FileManagerApp::NotifyFilesystemChanged("/home/user/Desktop");
    return true;
}

bool Desktop::CreateFileInteractive(){
    if(!cfg_allow_edit || icon_count>=DESKTOP_MAX_ICONS) return false;
    char name[32]; char path[64];
    if(new_file_counter==1){
        scpy(name,"New File.txt",32);
    } else {
        scpy(name,"New File ",32);
        char nb[8]; int_to_str(new_file_counter,nb,8);
        sapp(name,nb,32);
        sapp(name,".txt",32);
    }
    scpy(path,"/home/user/Desktop/",64); sapp(path,name,64);
    new_file_counter++;
    KVFS::WriteString(path, "");
    RefreshFiles();
    FileManagerApp::NotifyFilesystemChanged("/home/user/Desktop");
    return true;
}

void Desktop::WallpaperPicked(){
    UIConfig::Set("desktop.wallpaper_theme", UIConfig::Str("ui.theme", "kurono"), true);
}

void Desktop::SetWallpaper(unsigned int c){
    ThemeWall::Override();
    g_wp_plain = true;
    // crossfade from the picture on screen (not while a live one covers it)
    if (gradient_cache && gradient_cache_bytes == (size_t)screen_width * (size_t)screen_height * 4u &&
        !LiveWP::Picture(0, nullptr, nullptr, nullptr))
        LiveWP::BeginFade(gradient_cache, screen_width, screen_height);
    wallpaper_color=c;
    have_image_wallpaper = false;
    if (gradient_cache) {
        TaskMem::UnchargeFrames(gradient_cache); PMM::FreeBytes(gradient_cache, gradient_cache_bytes);
        gradient_cache = nullptr;
        gradient_cache_bytes = 0;
        gradient_cache_h = 0;
    }
    Graphics::MarkUIDirty();   // wallpaper swap is async (Settings); must repaint
}

// (re)build the full-screen wallpaper cache at w x h from the retained source
// image using nearest-neighbor scaling. shared by SetWallpaperImage (initial)
// and RenderWallpaper (on a mode change) so an image wallpaper survives
// resolution switches instead of dropping to the procedural gradient.
bool Desktop::ScaleWallpaperCache(int w, int h){
    if (!wallpaper_src || wallpaper_src_w <= 0 || wallpaper_src_h <= 0) return false;
    if (w <= 0 || h <= 0) return false;

    if (gradient_cache) { TaskMem::UnchargeFrames(gradient_cache); PMM::FreeBytes(gradient_cache, gradient_cache_bytes); gradient_cache = nullptr; }
    size_t bytes = (size_t)w * (size_t)h * sizeof(uint32_t);
    gradient_cache = (uint32_t*)PMM::AllocBytes(bytes); TaskMem::ChargeFrames(gradient_cache, bytes);
    if (!gradient_cache) { gradient_cache_bytes = 0; gradient_cache_h = 0; have_image_wallpaper = false; return false; }
    gradient_cache_bytes = bytes;
    gradient_cache_h = h;
    have_image_wallpaper = true;

    for (int y = 0; y < h; y++) {
        int src_y = (y * wallpaper_src_h) / h;
        if (src_y >= wallpaper_src_h) src_y = wallpaper_src_h - 1;
        for (int x = 0; x < w; x++) {
            int src_x = (x * wallpaper_src_w) / w;
            if (src_x >= wallpaper_src_w) src_x = wallpaper_src_w - 1;
            uint8_t* p = wallpaper_src + (size_t)(src_y * wallpaper_src_w + src_x) * 4;
            uint8_t r, g, b;
            if (wallpaper_src_order == 1) { // bgra
                b = p[0]; g = p[1]; r = p[2];
            } else { // rgba
                r = p[0]; g = p[1]; b = p[2];
            }
            gradient_cache[y * w + x] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
    }
    return true;
}

static uint32_t g_wp_gen = 1;   // bumped when the wallpaper pixels change (secondary outputs repaint)

void Desktop::SetWallpaperImage(const MediaDecoder::Image& img){
    if (gradient_cache && gradient_cache_bytes == (size_t)screen_width * (size_t)screen_height * 4u &&
        !LiveWP::Picture(0, nullptr, nullptr, nullptr))
        LiveWP::BeginFade(gradient_cache, screen_width, screen_height);   // crossfade
    ThemeWall::Override();
    g_wp_gen++;
    g_wp_plain = false;
    if (!img.valid || !img.data || img.width <= 0 || img.height <= 0) {
        have_image_wallpaper = false;
        if (wallpaper_src) {
            if (!g_wallpaper_src_borrowed) {
                TaskMem::UnchargeFrames(wallpaper_src); PMM::FreeBytes(wallpaper_src, wallpaper_src_bytes);
            }
            wallpaper_src = nullptr; wallpaper_src_bytes = 0;
            wallpaper_src_w = 0; wallpaper_src_h = 0;
            g_wallpaper_src_borrowed = false;
        }
        if (gradient_cache) {
            TaskMem::UnchargeFrames(gradient_cache); PMM::FreeBytes(gradient_cache, gradient_cache_bytes);
            gradient_cache = nullptr;
            gradient_cache_bytes = 0;
            gradient_cache_h = 0;
        }
        Graphics::MarkUIDirty();   // cleared image wallpaper -> repaint
        return;
    }

    // retain a copy of the source pixels so the wallpaper can be re-scaled on a
    // later resolution change (the display backend may finalize a different mode
    // after boot, e.g. virtio-gpu coming up at 1080p).
    size_t src_bytes = (size_t)img.width * (size_t)img.height * 4u;
    if (wallpaper_src) {
        if (!g_wallpaper_src_borrowed) {
            TaskMem::UnchargeFrames(wallpaper_src); PMM::FreeBytes(wallpaper_src, wallpaper_src_bytes);
        }
        wallpaper_src = nullptr;
    }
    if (!img.owns) {
        // embedded builtin: the rodata never goes away, use it in place.
        wallpaper_src = (uint8_t*)img.data;
        g_wallpaper_src_borrowed = true;
    } else {
        wallpaper_src = (uint8_t*)PMM::AllocBytes(src_bytes); TaskMem::ChargeFrames(wallpaper_src, src_bytes);
        if (!wallpaper_src) { wallpaper_src_bytes = 0; have_image_wallpaper = false; return; }
        memcpy(wallpaper_src, img.data, src_bytes);
        g_wallpaper_src_borrowed = false;
    }
    wallpaper_src_bytes = src_bytes;
    wallpaper_src_w     = img.width;
    wallpaper_src_h     = img.height;
    wallpaper_src_order = img.order;

    // Floating taskbar leaves a strip of wallpaper visible at the bottom and
    // behind the bar's rounded corners - render full screen height.
    if (screen_width <= 0 || screen_height <= 0) return;
    ScaleWallpaperCache(screen_width, screen_height);
    Graphics::MarkUIDirty();   // new wallpaper image ready -> repaint
}

// decode + apply one of the embedded builtin wallpapers (0 = primary, 1 =
// secondary). used by the settings personalization page to switch the wallpaper
// live, and at boot to honour the persisted desktop.wallpaper_index.
const uint8_t* Desktop::BuiltinWallpaperRGBA(int idx, int* w, int* h){
    if (idx == 1) { if (w) *w = (int)wallpaper2_rgba_w; if (h) *h = (int)wallpaper2_rgba_h; return wallpaper2_rgba_data; }
    if (w) *w = (int)wallpaper_rgba_w;
    if (h) *h = (int)wallpaper_rgba_h;
    return wallpaper_rgba_data;
}

bool Desktop::ApplyBuiltinWallpaper(int idx){
    // the builtin wallpapers are embedded as pre-decoded raw rgba (decoded on the
    // host) so we never run the freestanding image decoder on them -- it corrupts
    // a band of rows on large images. just point an Image at the rodata.
    MediaDecoder::Image img = {};
    if (idx == 1) {
        img.width  = (int)wallpaper2_rgba_w;
        img.height = (int)wallpaper2_rgba_h;
        img.data   = (uint8_t*)wallpaper2_rgba_data;
    } else {
        img.width  = (int)wallpaper_rgba_w;
        img.height = (int)wallpaper_rgba_h;
        img.data   = (uint8_t*)wallpaper_rgba_data;
    }
    img.valid = true;
    img.order = 0;   // rgba
    img.owns  = false;
    SetWallpaperImage(img);
    return true;
}

// live wallpaper hooks
void Desktop::PrimarySize(int* w, int* h) { if (w) *w = screen_width; if (h) *h = screen_height; }
const uint32_t* Desktop::StaticCache() {
    return (gradient_cache && gradient_cache_bytes == (size_t)screen_width * (size_t)screen_height * 4u) ? gradient_cache : nullptr;
}
// an image wallpaper's cache is rebuilt from wallpaper_src on demand, so it can
// go while a live picture covers the primary (one screen of ram). a gradient or
// colour cache is cheap to keep and costly to recompute: it stays.
void Desktop::DropStaticCache() {
    if (!gradient_cache || !have_image_wallpaper || !wallpaper_src) return;
    // with ram to spare the still picture stays: a pause, a new clip or the
    // daemon leaving then costs no rebuild (35 ms for a theme picture).
    // kurono.wallpaper.keepstill=0 drops it as before.
    if (FrameCost::g_wp_keepstill && PMM::GetTotalMemory() >= (3ull << 29)) return;
    SerialLogger::Log("[livewp] static wallpaper cache dropped kb=");
    SerialLogger::LogDec((int)(gradient_cache_bytes >> 10)); SerialLogger::Log("\r\n");
    TaskMem::UnchargeFrames(gradient_cache); PMM::FreeBytes(gradient_cache, gradient_cache_bytes);
    gradient_cache = nullptr; gradient_cache_bytes = 0; gradient_cache_h = 0;
}
void Desktop::EnsureStaticCache() {
    // under a theme the still picture belongs to the theme, not to the retained image.
    // a dropped cache is not rebuilt during render, so ask the theme first. otherwise
    // the retained image would stay up after the live one.
    if (FrameCost::g_wp_stillfix && screen_width > 0 && screen_height > 0)
        ThemeWall::Update(gradient_cache,screen_width,screen_height,gradient_cache_bytes,gradient_cache_h,have_image_wallpaper,g_wp_gen);
    if (!gradient_cache && wallpaper_src && !g_wp_plain && screen_width > 0 && screen_height > 0) ScaleWallpaperCache(screen_width, screen_height);
    Graphics::MarkUIDirty();
}

// every output except the primary shows its own copy of the wallpaper. with
// damage-only drawing, only damaged parts are copied, and a full copy happens when
// the wallpaper or outputs change.
static bool g_wp_painted = false;
static uint32_t g_wp_painted_gen = 0;
static uint32_t g_wp_painted_color = 0;
static bool g_wp_painted_img = false;
static const uint32_t* g_wp_painted_cache = nullptr;
static int g_wp_painted_w = 0, g_wp_painted_h = 0;
// the gfx oracle's reference pass needs the wallpaper blitted in full even when
// every pixel is technically "painted" (the partial frame it judges already has
// it): translucent/shadow layers are multiplicative, so drawing them again over
// their own result drifts. set only by RenderReference.

static bool desk_wallpaper_needs_full(int w, int h, uint32_t color, bool img, const uint32_t* cache) {
    if (g_wp_force_full) return true;
    bool changed = !g_wp_painted || g_wp_painted_w != w || g_wp_painted_h != h ||
                   g_wp_painted_gen != g_wp_gen || g_wp_painted_color != color ||
                   g_wp_painted_img != img || g_wp_painted_cache != cache;
    // a damage scissor pass paints only its region: a changed cache asks the
    // compositor for one full pass (which then paints everything).
    int sx, sy, sw, sh;
    if (Graphics::GetScissor(sx, sy, sw, sh)) {
        bool whole = sx == 0 && sy == 0 && sw >= w && sh >= h;
        if (changed && !whole) Graphics::MarkFullScreenDirty();
        return false;
    }
    if (!Graphics::WallpaperDamageOnly()) return true;
    return changed;
}

static void desk_wallpaper_mark_painted(int w, int h, uint32_t color, bool img, const uint32_t* cache) {
    g_wp_painted = true;
    g_wp_painted_w = w;
    g_wp_painted_h = h;
    g_wp_painted_gen = g_wp_gen;
    g_wp_painted_color = color;
    g_wp_painted_img = img;
    g_wp_painted_cache = cache;
}

// the rects the wallpaper repaints: the frame's damage, or exactly the region
// of the damage scissor pass that is running (kurono.gfx.scissor=1), which is
// repainted from the wallpaper up.
static int desk_damage_rects(Graphics::Rect* rr, int max) {
    int sx, sy, sw, sh;
    if (Graphics::GetScissor(sx, sy, sw, sh)) {
        if (sw <= 0 || sh <= 0 || max < 1) return 0;
        rr[0].x = sx; rr[0].y = sy; rr[0].w = sw; rr[0].h = sh;
        return 1;
    }
    return Graphics::GetDirtyRects(rr, max);
}

// blits the cached wallpaper into the render target, only over damaged rows and
// columns unless the cache changed. parts covered by opaque windows are skipped when
// kurono.gfx.wpocclude is on.
static void desk_wp_copy(uint8_t* buf, uint32_t pitch, const uint32_t* cache, int w,
                         int x0, int y0, int x1, int y1, bool simd,
                         const Graphics::Rect* oc, int no) {
    auto row = [&](int y, int a, int b) {
        if (b <= a) return;
        if (simd) BlitSIMD::Copy((uint32_t*)(buf + (size_t)y * pitch + (size_t)a * 4), cache + (size_t)y * w + a, (size_t)(b - a));
        else memcpy(buf + (size_t)y * pitch + (size_t)a * 4, cache + (size_t)y * w + a, (size_t)(b - a) * 4);
    };
    if (no <= 0) {
        for (int y = y0; y < y1; y++) row(y, x0, x1);
        return;
    }
    int ys[2 + 2 * 64];
    int ny = 0;
    ys[ny++] = y0; ys[ny++] = y1;
    for (int k = 0; k < no && k < 64; k++) {
        const Graphics::Rect& o = oc[k];
        if (o.x >= x1 || o.x + o.w <= x0) continue;
        if (o.y > y0 && o.y < y1) ys[ny++] = o.y;
        if (o.y + o.h > y0 && o.y + o.h < y1) ys[ny++] = o.y + o.h;
    }
    for (int i = 1; i < ny; i++) {   // insertion sort, few entries
        int v = ys[i], j = i - 1;
        while (j >= 0 && ys[j] > v) { ys[j + 1] = ys[j]; j--; }
        ys[j + 1] = v;
    }
    for (int bi = 0; bi + 1 < ny; bi++) {
        int a = ys[bi], b = ys[bi + 1];
        if (b <= a) continue;
        int is[64], ie[64], ni = 0;
        for (int k = 0; k < no && k < 64; k++) {
            const Graphics::Rect& o = oc[k];
            if (o.y > a || o.y + o.h < b) continue;          // not over the whole band
            int s0 = o.x > x0 ? o.x : x0, s1 = o.x + o.w < x1 ? o.x + o.w : x1;
            if (s1 <= s0) continue;
            int j = ni - 1;                                   // sorted by start
            while (j >= 0 && is[j] > s0) { is[j + 1] = is[j]; ie[j + 1] = ie[j]; j--; }
            is[j + 1] = s0; ie[j + 1] = s1; ni++;
        }
        for (int y = a; y < b; y++) {
            int cur = x0;
            for (int k = 0; k < ni; k++) {
                if (is[k] > cur) row(y, cur, is[k]);
                if (ie[k] > cur) cur = ie[k];
            }
            row(y, cur, x1);
        }
    }
}

// a large wallpaper copy (a new video frame is the whole screen, 16 mb at
// 2560x1600) goes over several cpus (ui/ap_help.h).
struct WpJob {
    uint8_t* buf; uint32_t pitch; const uint32_t* cache; int w, x0, x1; bool simd;
    const Graphics::Rect* oc; int no;
};
static void desk_wp_band(void* ctx, int ya, int yb) {
    const WpJob* j = (const WpJob*)ctx;
    desk_wp_copy(j->buf, j->pitch, j->cache, j->w, j->x0, ya, j->x1, yb, j->simd, j->oc, j->no);
}
static void desk_wp_copy_big(uint8_t* buf, uint32_t pitch, const uint32_t* cache, int w,
                             int x0, int y0, int x1, int y1, bool simd,
                             const Graphics::Rect* oc, int no) {
    if (x1 > x0 && y1 > y0 && (int64_t)(x1 - x0) * (y1 - y0) >= (1 << 18)) {
        WpJob j = { buf, pitch, cache, w, x0, x1, simd, oc, no };
        if (WMMotion::ParallelBands(desk_wp_band, &j, y0, y1, (size_t)(x1 - x0) * 4u)) return;
    }
    desk_wp_copy(buf, pitch, cache, w, x0, y0, x1, y1, simd, oc, no);
}

// one visible wallpaper piece for the onepass region copy
struct WpSeg { int x0, y0, x1, y1; };
struct WpSegJob { uint8_t* buf; uint32_t pitch; const uint32_t* cache; int w; bool simd; const WpSeg* s; int n; };
static void desk_wp_seg_band(void* p, int ya, int yb) {
    const WpSegJob& j = *(const WpSegJob*)p;
    for (int i = 0; i < j.n; i++) {
        const WpSeg& q = j.s[i];
        int a = q.y0 > ya ? q.y0 : ya, b = q.y1 < yb ? q.y1 : yb;
        if (b <= a) continue;
        int len = q.x1 - q.x0;
        for (int y = a; y < b; y++) {
            uint8_t* d = j.buf + (size_t)y * j.pitch + (size_t)q.x0 * 4u;
            const uint32_t* s = j.cache + (size_t)y * j.w + q.x0;
            if (j.simd) BlitSIMD::Copy((uint32_t*)d, s, (size_t)len);
            else memcpy(d, s, (size_t)len * 4u);
        }
    }
}

static void desk_wallpaper_primary(const uint32_t* cache, int w, int h, bool full) {
    if (!cache || w <= 0 || h <= 0) return;
    FrameCost::Prof _p(FrameCost::S_WP);   // kurono.fcprof
    uint8_t* buf = Graphics::GetBackBuffer();
    if (!buf) return;
    uint32_t pitch = Graphics::GetPitch();
    // kurono.gfx.fastblit (default): the rows go through the SSE2 copy; the
    // kernel memcpy is a 64-bit loop, ~1.8 ms for a 2560x1600 screen.
    const bool simd = Graphics::FastBlit();
    // the oracle's reference pass forces the whole wallpaper: it is the
    // unoptimised truth the partial frame is judged against.
    Graphics::Rect oc[64];
    int no = g_wp_force_full ? 0 : WindowManager::OpaqueRects(oc, 64);
    if (full) {
        desk_wp_copy_big(buf, pitch, cache, w, 0, 0, w, h, simd, oc, no);
        Graphics::MarkDirty(0, 0, w, h);
        return;
    }
    if (Graphics::ClipRegionOn() && !g_wp_force_full) {
        // onepass: cut the region boxes against the opaque windows once and
        // copy all visible pieces in one parallel job
        static WpSeg segs[512];
        int ns = 0;
        bool overflow = false;
        int miny = h, maxy = 0;
        uint64_t total = 0;
        int rn = Graphics::ClipRegionCount();
        for (int i = 0; i < rn && !overflow; i++) {
            Graphics::Rect r = Graphics::ClipRegionBox(i);
            int x0 = r.x, y0 = r.y, x1 = r.x + r.w, y1 = r.y + r.h;
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > w) x1 = w;
            if (y1 > h) y1 = h;
            if (x1 <= x0 || y1 <= y0) continue;
            bool hit = false;
            for (int k = 0; k < no; k++)
                if (oc[k].x < x1 && oc[k].x + oc[k].w > x0 && oc[k].y < y1 && oc[k].y + oc[k].h > y0) { hit = true; break; }
            if (!hit) {
                if (ns >= 512) { overflow = true; break; }
                segs[ns++] = WpSeg{ x0, y0, x1, y1 };
                total += (uint64_t)(x1 - x0) * (uint64_t)(y1 - y0);
                if (y0 < miny) miny = y0;
                if (y1 > maxy) maxy = y1;
                continue;
            }
            int ys[2 + 2 * 64], ny = 0;
            ys[ny++] = y0; ys[ny++] = y1;
            for (int k = 0; k < no; k++) {
                const Graphics::Rect& o = oc[k];
                if (o.x >= x1 || o.x + o.w <= x0) continue;
                if (o.y > y0 && o.y < y1) ys[ny++] = o.y;
                if (o.y + o.h > y0 && o.y + o.h < y1) ys[ny++] = o.y + o.h;
            }
            for (int a = 1; a < ny; a++) { int v = ys[a], j = a - 1; while (j >= 0 && ys[j] > v) { ys[j + 1] = ys[j]; j--; } ys[j + 1] = v; }
            for (int bi = 0; bi + 1 < ny; bi++) {
                int a = ys[bi], b = ys[bi + 1];
                if (b <= a) continue;
                int is[64], ie[64], ni = 0;
                for (int k = 0; k < no; k++) {
                    const Graphics::Rect& o = oc[k];
                    if (o.y > a || o.y + o.h < b) continue;
                    int s0 = o.x > x0 ? o.x : x0, s1 = o.x + o.w < x1 ? o.x + o.w : x1;
                    if (s1 <= s0) continue;
                    int j = ni - 1;
                    while (j >= 0 && is[j] > s0) { is[j + 1] = is[j]; ie[j + 1] = ie[j]; j--; }
                    is[j + 1] = s0; ie[j + 1] = s1; ni++;
                }
                int cur = x0;
                for (int k = 0; k < ni; k++) {
                    if (is[k] > cur) {
                        if (ns >= 512) { overflow = true; break; }
                        int sx0 = cur, sx1 = is[k];
                        segs[ns++] = WpSeg{ sx0, a, sx1, b };
                        total += (uint64_t)(sx1 - sx0) * (uint64_t)(b - a);
                    }
                    if (ie[k] > cur) cur = ie[k];
                }
                if (overflow) break;
                if (cur < x1) {
                    if (ns >= 512) { overflow = true; break; }
                    segs[ns++] = WpSeg{ cur, a, x1, b };
                    total += (uint64_t)(x1 - cur) * (uint64_t)(b - a);
                }
            }
        }
        if (!overflow) {
            if (ns <= 0) return;
            for (int i = 0; i < ns; i++) {
                if (segs[i].y0 < miny) miny = segs[i].y0;
                if (segs[i].y1 > maxy) maxy = segs[i].y1;
            }
            WpSegJob j = { buf, pitch, cache, w, simd, segs, ns };
            if (!(total >= (1ULL << 18) && WMMotion::ParallelBands(desk_wp_seg_band, &j, miny, maxy, (size_t)w * 4u)))
                desk_wp_seg_band(&j, 0, h);
            return;
        }
    }
    Graphics::Rect rr[64];
    int n = desk_damage_rects(rr, 64);
    for (int i = 0; i < n; i++) {
        int x0 = rr[i].x, y0 = rr[i].y;
        int x1 = x0 + rr[i].w, y1 = y0 + rr[i].h;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > w) x1 = w;
        if (y1 > h) y1 = h;
        if (x1 <= x0 || y1 <= y0) continue;
        desk_wp_copy_big(buf, pitch, cache, w, x0, y0, x1, y1, simd, oc, no);
    }
}

// an output with its own live wallpaper ring: a 1:1 copy of its picture into
// its rect, under the damage (FrameBegin damaged what a new frame changes) or
// whole when its picture identity or the output changed.
static const void* g_own_ident[OUTPUT_MAX];
static bool desk_wallpaper_own(int i, const Output* o, bool full_all) {
    int lw = 0, lh = 0; const void* id = nullptr;
    const uint32_t* px = LiveWP::Picture(i, &lw, &lh, &id);
    if (!px || lw != o->w || lh != o->h) { g_own_ident[i] = nullptr; return false; }
    uint8_t* buf = Graphics::GetBackBuffer();
    if (!buf) return true;
    uint32_t pitch = Graphics::GetPitch();
    bool full = full_all || g_own_ident[i] != id;
    int sx, sy, sw, sh;
    if (Graphics::GetScissor(sx, sy, sw, sh)) {
        if (full && g_own_ident[i] != id) Graphics::MarkFullScreenDirty();
        full = false;
    } else if (!Graphics::WallpaperDamageOnly()) full = true;
    g_own_ident[i] = id;
    auto copy = [&](int x0, int y0, int x1, int y1) {
        for (int y = y0; y < y1; y++)
            memcpy(buf + (size_t)y * pitch + (size_t)x0 * 4, px + (size_t)(y - o->y) * lw + (x0 - o->x), (size_t)(x1 - x0) * 4u);
    };
    if (full) { copy(o->x, o->y, o->x + o->w, o->y + o->h); Graphics::MarkDirty(o->x, o->y, o->w, o->h); return true; }
    Graphics::Rect rr[64];
    int n = desk_damage_rects(rr, 64);
    for (int r = 0; r < n; r++) {
        int x0 = rr[r].x > o->x ? rr[r].x : o->x, y0 = rr[r].y > o->y ? rr[r].y : o->y;
        int x1 = rr[r].x + rr[r].w < o->x + o->w ? rr[r].x + rr[r].w : o->x + o->w;
        int y1 = rr[r].y + rr[r].h < o->y + o->h ? rr[r].y + rr[r].h : o->y + o->h;
        if (x1 > x0 && y1 > y0) copy(x0, y0, x1, y1);
    }
    return true;
}

static void desk_wallpaper_secondary(const uint32_t* cache, int cw, int ch, uint32_t color, bool full, const void* ident) {
    if (!cache || !Outputs::Multi() || cw <= 0 || ch <= 0) return;
    uint8_t* buf = Graphics::GetBackBuffer();
    if (!buf) return;
    uint32_t pitch = Graphics::GetPitch();
    static uint32_t last_sig = 0;
    uint32_t sig = g_wp_gen * 2654435761u ^ (uint32_t)(uintptr_t)ident ^ color ^
                   ((uint32_t)cw * 131u + (uint32_t)ch * 17u);
    for (int i = 1; i < Outputs::Total(); i++) {
        const Output* o = Outputs::Get(i);
        if (!o) continue;
        sig = sig * 31u + (uint32_t)(o->connected ? (o->x + 7 * o->y + 13 * o->w + 17 * o->h) : 0);
    }
    bool force = full || !Graphics::WallpaperDamageOnly() || sig != last_sig;
    // a scissor pass repaints only its region; a changed wallpaper or output
    // set asks the compositor for a full pass instead.
    {
        int sx, sy, sw, sh;
        if (Graphics::GetScissor(sx, sy, sw, sh)) {
            if (full || sig != last_sig) Graphics::MarkFullScreenDirty();
            force = false;
        }
    }
    last_sig = sig;
    if (!force) {
        Graphics::Rect rr[64];
        int n = desk_damage_rects(rr, 64);
        if (!n) return;
        for (int i = 1; i < Outputs::Total(); i++) {
            const Output* o = Outputs::Get(i);
            if (!o || !o->connected || o->w <= 0 || o->h <= 0) continue;
            if (desk_wallpaper_own(i, o, false)) continue;   // its own live ring
            for (int r = 0; r < n; r++) {
                int x0 = rr[r].x > o->x ? rr[r].x : o->x;
                int y0 = rr[r].y > o->y ? rr[r].y : o->y;
                int x1 = rr[r].x + rr[r].w < o->x + o->w ? rr[r].x + rr[r].w : o->x + o->w;
                int y1 = rr[r].y + rr[r].h < o->y + o->h ? rr[r].y + rr[r].h : o->y + o->h;
                if (x1 <= x0 || y1 <= y0) continue;
                // same nearest mapping as before, src x = (x - o->x) * cw / o->w,
                // but stepped with a running remainder instead of a 64-bit
                // divide per pixel (the laptop panel is the secondary output,
                // so every damaged pixel there paid one), and a straight row
                // copy when the widths match. pixel for pixel identical.
                const int dx0 = x0 - o->x;
                const long long num0 = (long long)dx0 * cw;
                for (int y = y0; y < y1; y++) {
                    int sy = (int)(((long long)(y - o->y) * ch) / o->h);
                    const uint32_t* src = cache + (size_t)sy * cw;
                    uint32_t* dst = (uint32_t*)(buf + (size_t)y * pitch) + x0;
                    if (o->w == cw) {
                        memcpy(dst, src + dx0, (size_t)(x1 - x0) * 4u);
                        continue;
                    }
                    int sx = (int)(num0 / o->w);
                    int rem = (int)(num0 % o->w);
                    for (int x = x0; x < x1; x++) {
                        dst[x - x0] = src[sx];
                        rem += cw;
                        while (rem >= o->w) { rem -= o->w; sx++; }
                    }
                }
            }
        }
        return;
    }
    for (int i = 1; i < Outputs::Total(); i++) {
        const Output* o = Outputs::Get(i);
        if (!o || !o->connected || o->w <= 0 || o->h <= 0) continue;
        if (desk_wallpaper_own(i, o, true)) continue;   // its own live ring
        for (int y = 0; y < o->h; y++) {
            uint32_t* d = (uint32_t*)(buf + (size_t)(o->y + y) * pitch) + o->x;
            int sy = (int)(((long long)y * ch) / o->h);
            const uint32_t* src = cache + (size_t)sy * cw;
            if (o->w == cw) { memcpy(d, src, (size_t)cw * 4); continue; }
            // stepped nearest mapping, identical to x * cw / o->w
            int sx = 0, rem = 0;
            for (int x = 0; x < o->w; x++) {
                d[x] = src[sx];
                rem += cw;
                while (rem >= o->w) { rem -= o->w; sx++; }
            }
        }
        Graphics::MarkDirty(o->x, o->y, o->w, o->h);
    }
}

void Desktop::RenderWallpaper(){
    int h = screen_height;
    if (h <= 0) return;
    int w = screen_width;
    size_t need_bytes = (size_t)w * (size_t)h * sizeof(uint32_t);
    // a still cache dropped under a live picture stays dropped while that picture is up.
    // without that, the theme wallpaper would be read from disk and scaled again on every
    // frame, 35 to 40 ms each. kurono.wallpaper.stillfix=0 restores that path.
    bool live_covers = false;
    if (FrameCost::g_wp_stillfix) {
        int lw = 0, lh = 0;
        live_covers = LiveWP::Picture(0, &lw, &lh, nullptr) && lw == w && lh == h;
    }
    ThemeWall::Update(gradient_cache,w,h,gradient_cache_bytes,gradient_cache_h,have_image_wallpaper,g_wp_gen,live_covers);
    // If the screen dimensions changed since the cache was built (mode switch),
    // rebuild it at the new size. when an image wallpaper is set we re-scale it
    // from the retained source so it survives the resolution change; otherwise
    // we drop the stale cache and let the procedural gradient regenerate.
    if (gradient_cache && (gradient_cache_h != h || gradient_cache_bytes != need_bytes)) {
        if (wallpaper_src && !g_wp_plain) {
            ScaleWallpaperCache(w, h);
        } else {
            TaskMem::UnchargeFrames(gradient_cache); PMM::FreeBytes(gradient_cache, gradient_cache_bytes);
            gradient_cache = nullptr;
            gradient_cache_bytes = 0;
            gradient_cache_h = 0;
            have_image_wallpaper = false;
        }
    }

    // the software cursor is painted outside RenderWallpaper, so make sure the
    // wallpaper repaints under wherever it was last drawn. without this a
    // damage-only pass can leave stale arrows behind on real hardware.
    Mouse::DamageLastSoftware();
    // a moving/animated window marks its old footprint while it renders, which
    // is after this wallpaper pass: damage the last painted rects here too so
    // the old pixels are repainted in the frame they moved.
    {
        int sx_, sy_, sw_, sh_;
        // a damage scissor pass collected these before its first pass.
        if (Graphics::WallpaperDamageOnly() && !Graphics::GetScissor(sx_, sy_, sw_, sh_))
            WindowManager::CollectLastPaintedDamage();
    }
    // arm the scanned-vs-back crc check once the damage-only path is really
    // exercised, so a missed damage case disables it instead of corrupting the
    // screen. skipped while zero-copy owns the present path.
    static bool s_wp_check_armed = false;
    if (Graphics::WallpaperDamageOnly() && !Graphics::ZeroCopyActive() && !s_wp_check_armed &&
        !Graphics::ScissorEnabled()) {   // the scissor arms its own check
        s_wp_check_armed = true;
        Graphics::ArmSelfCheck(Graphics::SELFCHECK_WPDAMAGE, 24);
    }

    // one blit of a primary picture: the live ring frame, the crossfade or the
    // static cache. `ident` is what the "changed" check compares: a live ring
    // keeps one identity across its frames (FrameBegin damaged the change).
    auto blit = [&](const uint32_t* pic, const void* ident) {
        bool full = desk_wallpaper_needs_full(w, h, wallpaper_color, true, (const uint32_t*)ident);
        desk_wallpaper_primary(pic, w, h, full);
        desk_wallpaper_secondary(pic, w, h, wallpaper_color, full, ident);
        desk_wallpaper_mark_painted(w, h, wallpaper_color, true, (const uint32_t*)ident);
    };
    {
        int lw = 0, lh = 0; const void* lid = nullptr;
        const uint32_t* live = LiveWP::Picture(0, &lw, &lh, &lid);
        if (live && (lw != w || lh != h)) live = nullptr;
        if (live) {
            const uint32_t* pic = LiveWP::FadeCompose(live, w, h, &lid);
            blit(pic ? pic : live, lid);
            return;
        }
        // a live ring is attached but its first picture is not in yet: hold
        // the outgoing picture of the crossfade
        if (LiveWP::Fading() && LiveWP::Waiting(0)) {
            const void* fid = nullptr;
            const uint32_t* pic = LiveWP::FadeCompose(nullptr, w, h, &fid);
            if (pic) { blit(pic, fid); return; }
        }
    }
    if (!gradient_cache && wallpaper_src && !g_wp_plain) ScaleWallpaperCache(w, h);   // dropped under a live picture

    // if we have an image wallpaper, skip procedural generation
    if (have_image_wallpaper && gradient_cache && gradient_cache_h == h) {
        // fast blit image wallpaper - row-wise memcpy for maximum throughput
        if (LiveWP::Fading()) {
            const void* fid = gradient_cache;
            const uint32_t* pic = LiveWP::FadeCompose(gradient_cache, w, h, &fid);
            blit(pic ? pic : gradient_cache, fid);
            return;
        }
        bool full = desk_wallpaper_needs_full(w, h, wallpaper_color, have_image_wallpaper, gradient_cache);
        desk_wallpaper_primary(gradient_cache, w, h, full);
        desk_wallpaper_secondary(gradient_cache, w, h, wallpaper_color, full, gradient_cache);
        desk_wallpaper_mark_painted(w, h, wallpaper_color, have_image_wallpaper, gradient_cache);
        return;
    }

    // build gradient cache once - warm modern abstract gradient (fallback)
    if (!gradient_cache || gradient_cache_h != h) {
        // allocate full screen cache (w * h pixels)
        int total = w * h;
        if (!gradient_cache || gradient_cache_h != h) {
            if (gradient_cache) { TaskMem::UnchargeFrames(gradient_cache); PMM::FreeBytes(gradient_cache, gradient_cache_bytes); gradient_cache = nullptr; }
            size_t bytes = (size_t)total * sizeof(uint32_t);
            gradient_cache = (uint32_t*)PMM::AllocBytes(bytes); TaskMem::ChargeFrames(gradient_cache, bytes);
            gradient_cache_bytes = bytes;
        }
        gradient_cache_h = h;
        if (!gradient_cache) return;

        if (wallpaper_color != COL_DESK_BG) {
            for (int i = 0; i < total; i++) {
                gradient_cache[i] = wallpaper_color;
            }
        } else {

            for (int y = 0; y < h; y++) {
                float ty = (float)y / (float)(h > 1 ? h - 1 : 1);
                for (int x = 0; x < w; x++) {
                    float tx = (float)x / (float)(w > 1 ? w - 1 : 1);

                    // base colour: a dark blue-purple.
                    float r = 8.0f, g = 5.0f, b = 22.0f;

                    // warm orb (upper-right) - amber/orange glow
                    float dx1 = tx - 0.78f;
                    float dy1 = ty - 0.18f;
                    float d1 = dx1*dx1 + dy1*dy1;
                    float orb1 = 1.0f / (1.0f + d1 * 6.0f);
                    r += 200.0f * orb1;
                    g += 110.0f * orb1;
                    b += 25.0f * orb1;

                    // cool orb (lower-left) - deep blue glow
                    float dx2 = tx - 0.15f;
                    float dy2 = ty - 0.82f;
                    float d2 = dx2*dx2 + dy2*dy2;
                    float orb2 = 1.0f / (1.0f + d2 * 8.0f);
                    r += 40.0f * orb2;
                    g += 30.0f * orb2;
                    b += 140.0f * orb2;

                    // accent orb (center) - soft magenta/pink
                    float dx3 = tx - 0.5f;
                    float dy3 = ty - 0.42f;
                    float d3 = dx3*dx3 + dy3*dy3;
                    float orb3 = 1.0f / (1.0f + d3 * 12.0f);
                    r += 90.0f * orb3;
                    g += 25.0f * orb3;
                    b += 70.0f * orb3;

                    // aurora ribbon (upper-center) - teal/cyan sweep
                    float dx4 = tx - 0.4f;
                    float dy4 = ty - 0.1f;
                    float d4 = dx4*dx4*0.5f + dy4*dy4*4.0f;
                    float orb4 = 1.0f / (1.0f + d4 * 20.0f);
                    r += 10.0f * orb4;
                    g += 80.0f * orb4;
                    b += 90.0f * orb4;

                    // subtle warm accent (lower-right)
                    float dx5 = tx - 0.85f;
                    float dy5 = ty - 0.7f;
                    float d5 = dx5*dx5 + dy5*dy5;
                    float orb5 = 1.0f / (1.0f + d5 * 16.0f);
                    r += 60.0f * orb5;
                    g += 20.0f * orb5;
                    b += 50.0f * orb5;

                    // vignette - darken edges for depth
                    float vx = (tx - 0.5f) * 2.0f;
                    float vy = (ty - 0.5f) * 2.0f;
                    float vignette = 1.0f - (vx*vx + vy*vy) * 0.15f;
                    if (vignette < 0.6f) vignette = 0.6f;
                    r *= vignette;
                    g *= vignette;
                    b *= vignette;

                    // subtle dither noise (deterministic based on position)
                    int noise = ((x * 7 + y * 13) & 7) - 4;
                    r += (float)noise * 0.5f;
                    g += (float)noise * 0.4f;
                    b += (float)noise * 0.5f;

                    // clamp
                    if (r > 255.0f) r = 255.0f; if (r < 0.0f) r = 0.0f;
                    if (g > 255.0f) g = 255.0f; if (g < 0.0f) g = 0.0f;
                    if (b > 255.0f) b = 255.0f; if (b < 0.0f) b = 0.0f;

                    gradient_cache[y * w + x] = 0xFF000000u |
                        ((uint32_t)(uint8_t)r << 16) |
                        ((uint32_t)(uint8_t)g << 8) |
                        (uint32_t)(uint8_t)b;
                }
            }
        }
    }

    // fast blit: row-wise memcpy from cache to back buffer
    // mark full desktop area dirty so swapbuffers copies it to the framebuffer
    if (LiveWP::Fading()) {
        const void* fid = gradient_cache;
        const uint32_t* pic = LiveWP::FadeCompose(gradient_cache, w, h, &fid);
        blit(pic ? pic : gradient_cache, fid);
        return;
    }
    bool full = desk_wallpaper_needs_full(w, h, wallpaper_color, have_image_wallpaper, gradient_cache);
    desk_wallpaper_primary(gradient_cache, w, h, full);
    desk_wallpaper_secondary(gradient_cache, w, h, wallpaper_color, full, gradient_cache);
    desk_wallpaper_mark_painted(w, h, wallpaper_color, have_image_wallpaper, gradient_cache);
}

static void guard_section(const char* what);
bool Desktop::ContextMenuOpen() { return context_menu_open; }

bool Desktop::AnyIconOverlaps(const Graphics::Rect* oc, int no) {
    if (no <= 0) return false;
    const int sz = cfg_icon_size;
    for (int i = 0; i < icon_count; i++) {
        int fx0 = icons[i].x + sz / 2 - 70, fy0 = icons[i].y - 14, fx1 = fx0 + 140, fy1 = fy0 + sz + 50;
        for (int k = 0; k < no; k++) {
            const Graphics::Rect& o = oc[k];
            if (fx0 < o.x + o.w && fx1 > o.x && fy0 < o.y + o.h && fy1 > o.y) return true;
        }
    }
    return false;
}

void Desktop::RenderIcon(DesktopIcon* ic, float hover_t){
    int ix=ic->x, iy=ic->y;
    int icon_sz = cfg_icon_size;

    // Hover lift - eased pop, max 3 px lift.  Drawn before the icon body
    // by offsetting iy so the label below stays put.
    int lift = (int)(hover_t * 3.0f + 0.5f);
    iy -= lift;

    // modern: gradient app tile and a smooth label with a soft shadow instead
    // of the boxed pixel-font caption.
    if (UIStyle::Modern()) {
        int gid = ic->icon_type == 1 ? AppIcons::FILES
                : ic->icon_type == 0 ? AppIcons::EDITOR
                : AppIcons::IdForName(ic->name);
        int label_y = ic->y + icon_sz + 6;
        if (Theme::Active()) return ThemeShell::DesktopTile(ic->icon_type == 1 ? TileArt::folder : gid,ix,iy,icon_sz,label_y,ic->name,ic->selected);
        int lw = FontTTF::MeasureText(14.0f, ic->name);
        int span = lw > icon_sz + 20 ? icon_sz + 20 : lw;
        guard_section("icon-start");
        if (ic->selected)
            MDraw::RoundRect(ix - 8, iy - 6, icon_sz + 16, icon_sz + 32, 10, 0xFFFFFFFF, 46);
        guard_section("icon-plate");
        MDraw::AppTile(gid, ix, iy, icon_sz);
        guard_section("icon-tile");
        char lbl[24]; scpy(lbl, ic->name, 20);
        int tx = ix + icon_sz / 2 - span / 2;
        if (ic->selected)
            MDraw::RoundRect(tx - 5, label_y - 3, span + 10, 19, 5, 0xFF2F64E8, 230);   // even room over and under the letters
        Graphics::PushClipRect(tx - 2, label_y - 2, span + 4, 22);
        FontTTF::DrawText(tx + 1, label_y + 1, 14.0f, lbl, 0xFF000000);
        FontTTF::DrawText(tx, label_y, 14.0f, lbl, 0xFFF4F5FA);
        Graphics::PopClipRect();
        return;
    }

    // selection highlight - glowing aura
    if(ic->selected){
        Graphics::FillRoundedRect(ix-6, iy-6, icon_sz+12, icon_sz+26, 8, cfg_col_icon_sel);
    }

    // determine icon colors from name
    unsigned int ic_top, ic_bot;
    const char* nm = ic->name;
    if(nm[0]=='T' && nm[1]=='e' && nm[2]=='r') {
        ic_top=0xFF34D058; ic_bot=0xFF1E8C3A;
    } else if(nm[0]=='F' && nm[1]=='i' && nm[2]=='r') {
        // firefox: dark night-sky tile so the fox mark pops.
        ic_top=0xFF1E1852; ic_bot=0xFF0E0A30;
    } else if(nm[0]=='F' && nm[1]=='i') {
        ic_top=0xFFFFA726; ic_bot=0xFFE08A1E;
    } else if(nm[0]=='C' && nm[1]=='o') {
        ic_top=0xFF5C8AFF; ic_bot=0xFF3557C9;
    } else if(nm[0]=='C') {
        ic_top=0xFF42A5F5; ic_bot=0xFF1E7BC8;
    } else if(nm[0]=='E') {
        ic_top=0xFFAB47BC; ic_bot=0xFF7B2D8E;
    } else if(nm[0]=='S') {
        ic_top=0xFF90A4AE; ic_bot=0xFF607D8B;
    } else if(nm[0]=='H') {
        ic_top=0xFFFFA726; ic_bot=0xFFE08A1E;
    } else if(nm[0]=='B') {
        ic_top=0xFF3498DB; ic_bot=0xFF2176AE;
    } else if(nm[0]=='M') {
        ic_top=0xFFE91E63; ic_bot=0xFFBE164F;
    } else {
        ic_top=0xFF42A5F5; ic_bot=0xFF1E7BC8;
    }

    // drop shadow
    Graphics::FillRoundedRect(ix+3, iy+4, icon_sz, icon_sz, 14, 0xFF060610);

    // icon body - rounded square with gradient effect
    Graphics::FillRoundedRect(ix, iy, icon_sz, icon_sz, 13, ic_top);
    // bottom gradient half
    Graphics::FillRoundedRect(ix, iy + icon_sz/2, icon_sz, icon_sz/2, 13, ic_bot);
    // smooth blend zone
    Graphics::FillRect(ix + 4, iy + icon_sz/2, icon_sz - 8, 6, ic_top);

    // inner highlight (top glossy shine - lighter version of top color)
    // skip: these used alpha blending and are expensive, icon already looks good

    // flat vector glyph centered on the tile (replaces the old per-name symbol
    // block). desktop file/folder entries carry arbitrary filenames, so map by
    // icon_type first (0=file -> document, 1=folder -> files); app/system
    // entries (2/3) map by name. the glyph follows the lifted tile y.
    int gid;
    if(ic->icon_type==1)       gid = AppIcons::FILES;
    else if(ic->icon_type==0)  gid = AppIcons::EDITOR;
    else                       gid = AppIcons::IdForName(nm);
    int gpad = (icon_sz * 5 + 14) / 28;           // ~18% inset so glyph fills ~64%
    AppIcons::Draw(gid, ix + gpad, iy + gpad, icon_sz - gpad*2);

    // label - centered below the un-lifted icon position so it stays put.
    char lbl[14]; scpy(lbl, ic->name, 13);
    int tw=slen(lbl)*8;
    int tx=ix + icon_sz/2 - tw/2;
    if(tx<ix-8)tx=ix-8;
    int label_y = ic->y + icon_sz + 1;     // anchor to original y (no lift)
    Graphics::FillRoundedRect(tx-4, label_y, tw+8, 14, 4, 0xFF080812);
    Graphics::DrawString(tx, label_y+2, lbl, cfg_col_icon_text, 0xFF000000);
}

// context menu item lists - icon-targeted vs empty-desktop.
// Ordered so trimming with nit=2 yields a sensible (Open / Refresh) menu
// when editing is disabled.  The "Delete" row stays last.
static const char* ctx_items_icon[]  = { "Open", "Refresh", "Delete" };
static const int   ctx_icon_count    = 3;
static const char* ctx_items_empty[] = { "New Folder", "New File", "Refresh", "Settings" };
static const int   ctx_empty_count   = 4;

void Desktop::RenderContextMenu(){
    if(!context_menu_open) return;
    bool on_icon = (context_menu_target >= 0 && context_menu_target < icon_count);
    const char** items = on_icon ? ctx_items_icon : ctx_items_empty;
    int nit = on_icon ? ctx_icon_count : ctx_empty_count;

    // hide "delete" when editing disabled
    if(on_icon && !cfg_allow_edit) nit = 2; // only open, refresh

    int mw = cfg_ctx_width;
    int ih = cfg_ctx_item_h;
    int mh = nit * ih + 12;

    // fade+scale-from-origin: the menu unfolds downward from its top-left anchor
    // (the click point) while a dim overlay fades out. driven off elapsed ms so it
    // looks right at any frame rate; eased ease-out-cubic to match the desktop's
    // standard reveal feel.
    uint32_t e = Timer::GetRealMs() - context_menu_open_ms;
    float t = (e >= KSS::Motion::Window) ? 1.0f
                                         : Animation::EaseMs(e, KSS::Motion::Window, Animation::EaseOutCubic);
    if (UIStyle::Modern()) {
        // the shared shell menu: glass panel, accent hover pill, "Delete" in red
        const char* mi[8];
        for (int i = 0; i < nit && i < 8; i++) mi[i] = items[i];
        if (on_icon && nit > 2) mi[2] = "!Delete";
        int hv = -1;
        if (Mouse::mx >= context_menu_x && Mouse::mx < context_menu_x + mw && Mouse::my >= context_menu_y + 6) {
            hv = (Mouse::my - context_menu_y - 6) / ih;
            if (hv >= nit) hv = -1;
        }
        MDraw::Menu(context_menu_x, context_menu_y, mw, 6, ih, mi, nit, hv, t);
        Graphics::MarkDirty(context_menu_x - 30, context_menu_y - 30, mw + 60, mh + 70);
        return;
    }
    int draw_h = (int)(mh * (0.62f + 0.38f * t) + 0.5f);   // grow 62% -> 100% height
    if (draw_h < 8) draw_h = 8;

    // shadow
    Graphics::FillRoundedRect(context_menu_x+5, context_menu_y+5, mw, draw_h, 8, 0xFF060610);
    // background
    Graphics::FillRoundedRect(context_menu_x, context_menu_y, mw, draw_h, 8, cfg_col_ctx_bg);
    // accent border
    Graphics::DrawRect(context_menu_x, context_menu_y, mw, draw_h, cfg_col_ctx_border);

    // clip item rows to the growing body so they reveal as the menu unfolds.
    Graphics::PushClipRect(context_menu_x, context_menu_y, mw, draw_h);
    int iy = context_menu_y + 6;
    for(int i=0;i<nit;i++){
        if(i > 0){
            Graphics::FillRect(context_menu_x+12, iy-1, mw-24, 1, 0xFF1A1A30);
        }
        uint32_t txt_col = cfg_col_ctx_text;
        // tint "Delete" red - it's the last icon-menu row.
        if(on_icon && i==2) txt_col = 0xFFFF6666;
        Graphics::DrawString(context_menu_x+16, iy + (ih-14)/2, items[i], txt_col, 0xFF000000);
        iy += ih;
    }
    Graphics::PopClipRect();
    // fade overlay over the menu footprint, fully clear by t=1.
    if (t < 1.0f) {
        uint8_t dim = (uint8_t)((1.0f - t) * 150.0f);
        if (dim > 0) Graphics::FillRectAlpha(context_menu_x, context_menu_y, mw, draw_h, dim, 0xFF000000u);
    }
    Graphics::MarkDirty(context_menu_x-2, context_menu_y-2, mw+10, mh+10);
}

// a theme change moves the icons along with the edges of the shell, so a left
// rail or a lower bar never covers them and going back puts them back.
static int g_icon_left, g_icon_top;
static uint32_t g_icon_theme;
static void icons_arranged() {
    g_icon_left = Theme::Active() ? Theme::ShellInsets().l : 0;
    g_icon_top = Taskbar::TopInset();
    g_icon_theme = Theme::Generation();
}
void Desktop::FollowTheme() {
    const int left = Theme::Active() ? Theme::ShellInsets().l : 0, top = Taskbar::TopInset();
    if (g_icon_theme != Theme::Generation()) {
        g_icon_theme = Theme::Generation();
        for (int i = 0; i < icon_count; i++) {
            icons[i].x += left - g_icon_left;
            icons[i].y += top - g_icon_top;
        }
        for (int i = 0; i < icon_count; i++) SettleIcon(i);
    }
    g_icon_left = left; g_icon_top = top;
}

void Desktop::Render(){
    FollowTheme();
    RenderWallpaper();
    guard_section("wallpaper");
    // kurono.gfx.iconocclude (default): an icon whose whole footprint (the
    // box DamageIcon marks) lies inside one opaque window inside is drawn and
    // then painted over in this same pass; skip it. never for the oracle's
    // reference pass or while an icon is dragged.
    Graphics::Rect oc[64];
    int no = (FrameCost::g_icon_occlude && !g_wp_force_full && !icon_dragging) ? WindowManager::OpaqueRects(oc, 64) : 0;
    // an icon marks its own box whenever it changes (DamageIcon). what it draws is no new damage: carried to the next
    // frame it filled the damage list, whose merged boxes covered the screen, so one full repaint made every frame
    // after it a full repaint too.
    const bool quiet = !FrameCost::g_icon_carry && !icon_dragging;
    if (quiet) Graphics::SetContentDraw(true);
    for(int i=0;i<icon_count;i++){
        if (Graphics::ClipRegionOn() &&
            !Graphics::ClipRegionIntersects(icons[i].x + cfg_icon_size / 2 - 70, icons[i].y - 14, 140, cfg_icon_size + 50)) continue;
        if (no > 0) {
            int sz = cfg_icon_size;
            int fx0 = icons[i].x + sz / 2 - 70, fy0 = icons[i].y - 14, fx1 = fx0 + 140, fy1 = fy0 + sz + 50;
            // the first column's box begins left of the screen: no window ever covered that part, and the whole column
            // was drawn under a maximised one.
            if (quiet && fx0 < 0) fx0 = 0;
            if (quiet && fy0 < 0) fy0 = 0;
            bool hidden = false;
            for (int k = 0; k < no && !hidden; k++)
                hidden = oc[k].x <= fx0 && oc[k].y <= fy0 && oc[k].x + oc[k].w >= fx1 && oc[k].y + oc[k].h >= fy1;
            if (hidden) continue;
        }
        if (FrameCost::g_exact && Graphics::OutsidePass(icons[i].x + cfg_icon_size / 2 - 110, icons[i].y - 50, 220, cfg_icon_size + 130)) continue;
        float ht = (i < DESKTOP_MAX_ICONS) ? ease_out_cubic(icon_hover_phase[i]) : 0.0f;
        RenderIcon(&icons[i], ht);
    }
    if (quiet) Graphics::SetContentDraw(false);
    RenderContextMenu();
    last_render_ms = Timer::GetRealMs();
}

// an icon's whole footprint: the selection plate, the lifted tile and the label
// pill, which is wider than the tile for a long name. a selection or hover change
// marked nothing, so under kurono.gfx.scissor=1 the old plate stayed on screen.
void Desktop::DamageIcon(int i){
    if(i<0 || i>=icon_count) return;
    int sz=cfg_icon_size;
    const DesktopIcon& ic=icons[i];
    Graphics::MarkDirty(ic.x + sz/2 - 70, ic.y - 14, 140, sz + 50);
}

bool Desktop::BenchIcon(int i, int* x, int* y, bool set){
    if(i<0 || i>=icon_count) return false;
    if(set){ DamageIcon(i); icons[i].x=*x; icons[i].y=*y; ClampIcon(i); DamageIcon(i); Graphics::MarkUIDirty(); }
    else { *x=icons[i].x; *y=icons[i].y; }
    return true;
}

void Desktop::Tick(uint32_t delta_ms, int mx, int my){
    if (delta_ms == 0) delta_ms = 1;
    if (delta_ms > 100) delta_ms = 100;

    int hover = IconAt(mx, my);
    if (icon_dragging) hover = -1;            // no hover-pop while dragging
    icon_hover_target = hover;
    hovered_icon = hover;

    // Per-icon: ease toward 1 if hovered, 0 otherwise (160 ms full).
    for (int i = 0; i < icon_count && i < DESKTOP_MAX_ICONS; i++) {
        float target = (i == hover) ? 1.0f : 0.0f;
        float before = icon_hover_phase[i];
        icon_hover_phase[i] = approach(icon_hover_phase[i], target,
                                      1.0f / 160.0f, delta_ms);
        if (icon_hover_phase[i] != before) DamageIcon(i);
    }
}

bool Desktop::IsAnimating(){
    // hover-pop lift eases in/out over ~160ms; keep rendering until settled
    // so the lift never freezes mid-transition once the pointer comes to
    // rest on (or just off) an icon. mirrors Taskbar::IsAnimating().
    // settled at the target (fully lifted under a resting pointer, or fully
    // down) is not animating; only a phase still in transit is.
    for (int i = 0; i < icon_count && i < DESKTOP_MAX_ICONS; i++) {
        float t = (i == icon_hover_target) ? 1.0f : 0.0f;
        float d = icon_hover_phase[i] - t;
        if (d > 0.01f || d < -0.01f) return true;
    }
    // context menu fade+scale-in needs continuous frames until it settles.
    if (context_menu_open && (Timer::GetRealMs() - context_menu_open_ms) < KSS::Motion::Window)
        return true;
    return false;
}

int Desktop::IconAt(int mx,int my){
    int sz = cfg_icon_size;
    for(int i=0;i<icon_count;i++){
        if(mx>=icons[i].x-8 && mx<icons[i].x+sz+8 &&
           my>=icons[i].y-8 && my<icons[i].y+sz+22){
            return i;
        }
    }
    return -1;
}

bool Desktop::HandleClick(int mx,int my){
    // ignore clicks that land on the taskbar's own row; the desktop owns the
    // rest of the screen. with a top dock the desktop is *below* the bar, so the
    // old `my >= GetY()` guard rejected nearly everything.
    if(Taskbar::cfg_position_top){
        if(my < Taskbar::GetY() + TASKBAR_HEIGHT) return false;
    } else {
        if(my >= Taskbar::GetY()) return false;
    }

    // if context menu is open, check for menu item click first
    if(context_menu_open){
        bool on_icon = (context_menu_target >= 0 && context_menu_target < icon_count);
        int nit = on_icon ? ctx_icon_count : ctx_empty_count;
        if(on_icon && !cfg_allow_edit) nit = 2;
        int mw = cfg_ctx_width;
        int ih = cfg_ctx_item_h;
        int mh = nit * ih + 12;

        if(mx >= context_menu_x && mx < context_menu_x + mw &&
           my >= context_menu_y && my < context_menu_y + mh){
            // which row?
            int row = (my - context_menu_y - 6) / ih;
            if(row < 0) row = 0;
            if(row >= nit) row = nit - 1;
            context_menu_open = false;

            if(on_icon){
                // 0=open, 1=refresh, 2=delete
                if(row==0){ HandleDoubleClick(icons[context_menu_target].x+4, icons[context_menu_target].y+4); }
                else if(row==1){ RefreshFiles(); }
                else if(row==2 && cfg_allow_edit){ RemoveIcon(context_menu_target); }
            } else {
                // 0=new folder, 1=new file, 2=refresh, 3=settings
                if(row==0 && cfg_allow_edit){ CreateFolderInteractive(); }
                else if(row==1 && cfg_allow_edit){ CreateFileInteractive(); }
                else if(row==2){ RefreshFiles(); }
                else if(row==3){ DesktopEnvironment::LaunchSettings(); }
            }
            return true;
        }
        // click outside menu - close it
        context_menu_open = false;
    }

    // deselect all
    for(int i=0;i<icon_count;i++){ if(icons[i].selected) DamageIcon(i); icons[i].selected=false; }
    selected_icon=-1;

    int idx=IconAt(mx,my);
    if(idx>=0){
        icons[idx].selected=true;
        DamageIcon(idx);
        selected_icon=idx;
        icon_dragging=true;
        icon_drag_moved=false;
        drag_icon=idx;
        drag_offset_x=mx-icons[idx].x;
        drag_offset_y=my-icons[idx].y;
        drag_start_x=mx;
        drag_start_y=my;
        return true;
    }
    icon_dragging=false;
    drag_icon=-1;
    return false;
}

void Desktop::HandleDoubleClick(int mx,int my){
    int idx=IconAt(mx,my);
    if(idx<0) return;
    icon_dragging=false;
    icon_drag_moved=false;
    drag_icon=-1;

    if(icons[idx].icon_type==0){
        // a file on the desktop opens by its kind, the same table Files uses
        KuiKernel::OpenFile(icons[idx].path);
        return;
    }
    if(icons[idx].icon_type==1){
        // ring 3 when files is enabled, else the same source in the kernel.
        KuiKernel::OpenArg("files", icons[idx].path);
        return;
    }

    // launch app based on icon name (prefix matching)
    const char* nm = icons[idx].name;
    // firefox before the broad 'F' files test.
    if(nm[0]=='I' && nm[1]=='n' && nm[2]=='s') DesktopEnvironment::LaunchInstaller();
    else if(nm[0]=='F' && nm[1]=='i' && nm[2]=='r') DesktopEnvironment::LaunchFirefox();
    else if(nm[0]=='T' && nm[1]=='e' && nm[2]=='r') DesktopEnvironment::LaunchTerminal();
    else if(nm[0]=='T' && nm[1]=='a') DesktopEnvironment::LaunchTaskManager();
    else if(nm[0]=='T' && nm[1]=='e' && nm[2]=='x') DesktopEnvironment::LaunchTextEditor();
    else if(nm[0]=='F') DesktopEnvironment::LaunchFileBrowser();
    else if(nm[0]=='D' && nm[1]=='e' && nm[2]=='b') DesktopEnvironment::LaunchDebugMode();
    else if(nm[0]=='C' && nm[1]=='l') DesktopEnvironment::LaunchClock();
    else if(nm[0]=='C') DesktopEnvironment::LaunchCalculator();
    else if(nm[0]=='E') DesktopEnvironment::LaunchTextEditor();
    else if(nm[0]=='S') DesktopEnvironment::LaunchSettings();
    else if(nm[0]=='H') DesktopEnvironment::LaunchFileBrowser();
    else if(nm[0]=='B') DesktopEnvironment::LaunchBrowser();
    else if(nm[0]=='M') DesktopEnvironment::LaunchMediaPlayer();
}

void Desktop::HandleRightClick(int mx,int my){
    context_menu_target = IconAt(mx, my);
    bool on_icon = (context_menu_target >= 0 && context_menu_target < icon_count);
    int nit = on_icon ? ctx_icon_count : ctx_empty_count;
    if(on_icon && !cfg_allow_edit) nit = 2;
    int mw = cfg_ctx_width;
    int mh = nit * cfg_ctx_item_h + 12;

    // clamp so the whole menu stays on screen (and above the taskbar).
    int max_x = screen_width - mw - 4;
    int max_y = Taskbar::GetY() - mh - 4;
    if (max_x < 0) max_x = 0;
    if (max_y < 0) max_y = 0;
    if (mx > max_x) mx = max_x;
    if (my > max_y) my = max_y;
    if (mx < 0) mx = 0;
    if (my < 0) my = 0;

    context_menu_x = mx;
    context_menu_y = my;
    context_menu_open = true;
    context_menu_open_ms = Timer::GetRealMs();   // start the fade+scale-in
}

void Desktop::Update(int mx,int my,bool mouse_down,bool clicked){
    (void)clicked;
    if(icon_dragging && drag_icon>=0 && drag_icon<icon_count){
        if(mouse_down){
            int delta_x = mx - drag_start_x;
            int delta_y = my - drag_start_y;
            if(delta_x<0) delta_x=-delta_x;
            if(delta_y<0) delta_y=-delta_y;
            if(delta_x>3 || delta_y>3) icon_drag_moved=true;
            if(icon_drag_moved){
                DamageIcon(drag_icon);   // the old place; the scissor repaints only damage
                icons[drag_icon].x = mx - drag_offset_x;
                icons[drag_icon].y = my - drag_offset_y;
                ClampIcon(drag_icon);
                DamageIcon(drag_icon);
            }
            return;
        }
        DamageIcon(drag_icon);
        ClampIcon(drag_icon);
        DamageIcon(drag_icon);
        icon_dragging=false;
        icon_drag_moved=false;
        drag_icon=-1;
    }

    uint32_t now = Timer::GetRealMs();
    if(now - last_file_sync_ms > 500){
        RefreshFiles();
    }
}

// set by a whole-scene render while the damage scissor is enabled
static bool g_scis_need_full = true;
// kurono.anim.dmgfix=0 restores the old "clustered box covers most of the
// screen -> one full repaint" decision.
static bool g_anim_full_legacy = false;
void DesktopEnvironment::SetAnimDmgLegacy(bool on) { g_anim_full_legacy = on; }

//  desktopenvironment
void DesktopEnvironment::Init(int sw,int sh){
    UIStyle::Apply();
    // multi-monitor: the window manager spans the whole virtual desktop but the
    // menu bar, dock, desktop icons and control center belong to the primary
    // output only. one screen: psw/psh == sw/sh, nothing changes.
    int psw = sw, psh = sh;
    if (Outputs::Multi()) {
        const Output* po = Outputs::Get(0);
        if (po && po->connected && po->w > 0 && po->h > 0) { psw = po->w; psh = po->h; }
    }
    WindowManager::Init(sw, sh);
    Desktop::Init(psw, psh);
    Taskbar::Init(psw, psh);
    ControlCenter::Init(psw, psh);
    // adjust wm desktop area to exclude taskbar
    Taskbar::ApplyDesktopArea();
    WsOverview::Init();   // Super+Tab key hook
}

void DesktopEnvironment::Relayout(int sw, int sh, const int* old_x, const int* old_y, int swap_a, int swap_b){
    int psw = sw, psh = sh;
    if (Outputs::Multi()) {
        const Output* po = Outputs::Get(0);
        if (po && po->connected && po->w > 0 && po->h > 0) { psw = po->w; psh = po->h; }
    }
    WindowManager::SetScreenSize(sw, sh);
    Desktop::Init(psw, psh);
    if (GUI::wallpaper.valid) Desktop::SetWallpaperImage(GUI::wallpaper);
    Taskbar::Init(psw, psh);
    ControlCenter::Init(psw, psh);
    Taskbar::ApplyDesktopArea();
    if (old_x && old_y) WindowManager::RelocateForOutputs(old_x, old_y, swap_a, swap_b);
    WindowManager::ClampAllToDesktop();
    Graphics::MarkUIDirty();
}

// true when the scene behind a dragged window is clean enough that a cached backdrop is
// safe: nothing that animates or overlays the window is active. otherwise the render
// falls back to a normal full one, so the backdrop cannot show stale content.
static bool de_drag_backdrop_safe(){
    if (WindowManager::HasActiveAnimations())       return false; // open/close/min/restore
    if (ControlCenter::IsOpen() || ControlCenter::IsAnimating()) return false;
    if (NotificationManager::ActiveCount() > 0)     return false; // a toast is visible
    if (OsdView::Visible())                         return false; // an osd pill is up
    if (Taskbar::IsAnimating())                     return false; // start menu / tray anim
    if (Taskbar::volume_popup_open)                 return false; // volume slider popup
    if (Desktop::IsAnimating())                     return false; // icon hover-pop behind win
    if (WindowManager::IsContextMenuOpen())         return false; // wm titlebar menu
    return true;
}

// compose the full desktop once: wallpaper + icons, every window, taskbar,
// control center, toasts. shared by the normal path and the drag-backdrop
// capture (which first arms the wm to omit the dragged window).
// a settled full screen window in front owns the whole output: no menu bar,
// no dock (super+f or the window menu brings them back).
static bool de_fullscreen_front(){
    Window* fw = WindowManager::GetFocusedWindow();
    return fw && fw->state == WIN_FULLSCREEN && fw->fx_mode == 0 && fw->visible &&
           fw->y <= 0 && fw->h >= Graphics::GetHeight();   // only when it covers the output
}

// kurono.gfx.scissorguard=1 (debug): after every section of a scissored pass, check that
// no pixel outside the pass box changed and say which section wrote it.
static bool g_guard_on = false;
static uint8_t* g_guard_snap = nullptr;
static size_t g_guard_cap = 0;
static int g_gb[4] = {0, 0, 0, 0};
static int g_guard_logs = 0;
static void guard_section(const char* what) {
    if (!g_guard_on || !g_guard_snap) return;
    uint8_t* bb = Graphics::GetBackBuffer();
    if (!bb) return;
    const int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    const uint32_t pitch = Graphics::GetPitch();
    uint64_t n = 0; int x0 = sw, y0 = sh, x1 = -1, y1 = -1;
    for (int y = 0; y < sh; y++) {
        const uint32_t* a = (const uint32_t*)(g_guard_snap + (size_t)y * pitch);
        const uint32_t* b = (const uint32_t*)(bb + (size_t)y * pitch);
        bool row_in = y >= g_gb[1] && y < g_gb[3];
        for (int x = 0; x < sw; x++) {
            if (a[x] == b[x]) continue;
            if (row_in && x >= g_gb[0] && x < g_gb[2]) continue;
            n++; if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y;
        }
    }
    if (n && g_guard_logs < 24) {
        g_guard_logs++;
        SerialLogger::Log("[guard] section "); SerialLogger::Log(what); SerialLogger::Log(" wrote "); SerialLogger::LogDec((int)n);
        SerialLogger::Log(" px outside the pass box ("); SerialLogger::LogDec(g_gb[0]); SerialLogger::Log(","); SerialLogger::LogDec(g_gb[1]);
        SerialLogger::Log(")-("); SerialLogger::LogDec(g_gb[2]); SerialLogger::Log(","); SerialLogger::LogDec(g_gb[3]);
        SerialLogger::Log("), changed bbox ("); SerialLogger::LogDec(x0); SerialLogger::Log(","); SerialLogger::LogDec(y0);
        SerialLogger::Log(")-("); SerialLogger::LogDec(x1 + 1); SerialLogger::Log(","); SerialLogger::LogDec(y1 + 1); SerialLogger::Log(")\r\n");
    }
    memcpy(g_guard_snap, bb, (size_t)pitch * (size_t)sh);   // later sections are judged on their own
}

static void de_render_full(){
    WaylandServer::ScenePass pass;   // wayland windows draw in this pass, with a damage scissor or without
    // resize self-heal FIRST, before any drawing: if the host resized the
    // qemu window the bga changed mode but a starved gui res-sync may not
    // have caught it, leaving the compositor blitting at the old pitch (the
    // diagonal-tear garbage). resync here on whatever process is rendering,
    // and relayout the desktop to the new size so this frame is correct.
    if (Graphics::SyncToHardwareGeometry()) {
        // the legacy GUI buffers (lockscreen/software cursor) rebuild on first
        // use; the desktop itself draws through Graphics' own back buffer.
        DesktopEnvironment::Init(Graphics::GetWidth(), Graphics::GetHeight());
        Graphics::MarkUIDirty();
    }
    WindowManager::FrameTick();   // kurono.wm.tickearly
    KCastPicker::TestTick();
    const int cast = KCastPicker::Stage();
    if (cast == 3) {              // the picker is the whole picture, programs keep drawing behind it
        WaylandServer::DispatchPendingFrames();
        KCastPicker::Render();
        NotificationManager::Render();
        CameraPrompt::Render();
        OsdView::Render();
        return;
    }
    // kurono.wm.tabopenkeep: the opening frame reuses the scene the previous
    // frame left in the buffer. copy it aside for the fade frames, grab the
    // thumbnails from it, and draw the dim/panel; no wallpaper/window pass.
    if (WindowManager::KeepSceneFrame()) {
        WaylandServer::DispatchPendingFrames();
        // (RenderTabSwitcher grabs the opening frame's thumbnails itself, before
        // it dims the copy, so the fallback full pass gets them too.)
        { FrameCost::Prof _o(FrameCost::S_OVL); WindowManager::RenderTabSwitcher(); }
        ControlCenter::Render();
        NotificationManager::Render();
        CameraPrompt::Render();
        OsdView::Render();   // osd pill
        return;
    }
    // kurono.wm.tabbackdrop: a fade-in frame of the alt-tab switcher over a
    // still scene starts from the scene the switcher kept, not from the
    // wallpaper up.
    if (FrameCost::g_tab_backdrop && !Taskbar::IsAnimating() && !Desktop::IsAnimating() &&
        !ControlCenter::IsOpen() && !ControlCenter::IsAnimating() && WindowManager::TabBackdropFrame()) {
        WaylandServer::DispatchPendingFrames();
        { FrameCost::Prof _o(FrameCost::S_OVL); WindowManager::RenderTabSwitcher(); }
        ControlCenter::Render();
        NotificationManager::Render();
        CameraPrompt::Render();
        OsdView::Render();   // osd pill
        return;
    }
    if (GfxTrace::On()) GfxTrace::Mark(GfxTrace::PH_BG);   // wallpaper/background
    { FrameCost::Prof _p(FrameCost::S_DESK); Desktop::Render(); }
    guard_section("desktop");
    if (GfxTrace::On()) GfxTrace::Mark(GfxTrace::PH_WIN);  // window composite
    if (cast != 2) { FrameCost::Prof _p(FrameCost::S_WINS); WindowManager::RenderAll(); }
    guard_section("windows");
    FrameCost::Prof _ovl(FrameCost::S_OVL);   // everything over the windows but the taskbar
    SnapAssist::PaintOver();   // the strip of layouts and the offer, over every window
    // pump queued wayland frame callbacks once per composited frame so clients
    // are released to submit their next buffer.
    WaylandServer::DispatchPendingFrames();
    WsOverview::Render();   // workspace overview: over the windows, under the bars
    if (!de_fullscreen_front()) {
        uint64_t b0 = FrameCost::g_meas ? FrameCost::Tsc() : 0;
        Taskbar::Render();
        // the bar is reported apart: take it out of the overlay span.
        if (FrameCost::g_meas) { uint64_t c = FrameCost::Tsc() - b0; FrameCost::Add(FrameCost::S_BAR, c); _ovl.t += c; }
    }
    guard_section("taskbar");
    // minimize/restore pour into and out of the taskbar tile, so it draws
    // over the taskbar rather than sliding under it.
    WindowManager::RenderMotionOverlay();
    // the alt-tab card deck floats above the dock and the motion overlay.
    WindowManager::RenderTabSwitcher();
    ControlCenter::Render();
    BatteryMenu::Render();       // batt pair
    BatteryCritical::Render();   // modal countdown, above the menu
    HotPanel::Render();          // a kernel swap says what it does
    // toasts render topmost so they sit above every panel.
    NotificationManager::Render();
    CameraPrompt::Render();   // camera question and in-use pill
    OsdView::Render();   // on-screen indicators sit above the toasts
    if (cast) KCastPicker::SceneDone();
    KCast::RenderOverlay();   // the red frame and the mark while something is shared: part of the scene, so every pass is clean
}

void DesktopEnvironment::Render(){
    WindowManager::BeginFrame();   // kurono.wm.tickonce
    LiveWP::FrameBegin();          // live wallpaper: pick the due picture, damage it
    // a fast path for dragging a window over a static scene, disabled because it blacked out
    // the desktop on virtio-gpu; dragging recomposes everything.
    if (false && WindowManager::IsWindowDragActive() && de_drag_backdrop_safe()){
        if (WindowManager::DragBackdropReady()){
            // common case: blit backdrop + redraw just the dragged window.
            WindowManager::RenderDragFast();
            return;
        }
        // first clean drag frame (or after an invalidation): compose one full
        // frame WITHOUT the dragged window, snapshot it as the backdrop, then
        // draw the dragged window on top so this frame is itself complete. the
        // cost equals a normal frame - no regression on the transition.
        WindowManager::BeginDragCapture();
        de_render_full();                       // dragged window omitted by the wm
        WindowManager::CaptureDragBackdrop();   // snapshot back buffer -> backdrop
        WindowManager::RenderDraggedWindowOnly();
        return;
    }

    SnapAssist::Frame();
    de_render_full();
    WindowManager::EndFrame();     // kurono.wm.tabtrack
    // a whole-scene render (boot film, a modal, the shell pump without the
    // scissor) leaves translucent layers blended over themselves outside the
    // damage: the next scissored frame starts from a full repaint.
    if (Graphics::ScissorEnabled()) g_scis_need_full = true;
}

// damage scissor rendering, enabled by kurono.gfx.scissor=1: a frame is drawn in a few
// damage boxes from the wallpaper up. drawing the whole scene and presenting only damage
// would blend translucent layers over themselves (that mode is kurono.wpdamage=1).
namespace {
struct DeBox { int x0, y0, x1, y1; };
inline bool de_box_has(const DeBox& b, const Graphics::Rect& r) {
    return r.x >= b.x0 && r.y >= b.y0 && r.x + r.w <= b.x1 && r.y + r.h <= b.y1;
}
inline uint64_t de_area(const DeBox& b) { return (uint64_t)(b.x1 - b.x0) * (uint64_t)(b.y1 - b.y0); }

// the exact area covered by a damage list, with overlaps counted once. summing the
// rect areas or the clustered bounding boxes overstates it. during a minimise both
// are far larger than what really changed.
static uint64_t de_union_area(const Graphics::Rect* rs, int n) {
    if (n <= 0) return 0;
    int xs[128];
    int nx = 0;
    for (int i = 0; i < n && nx + 2 <= 128; i++) { xs[nx++] = rs[i].x; xs[nx++] = rs[i].x + rs[i].w; }
    for (int i = 1; i < nx; i++) { int v = xs[i], j = i - 1; while (j >= 0 && xs[j] > v) { xs[j+1] = xs[j]; j--; } xs[j+1] = v; }
    uint64_t area = 0;
    for (int k = 0; k + 1 < nx; k++) {
        int x0 = xs[k], x1 = xs[k+1];
        if (x1 <= x0) continue;
        int ya[64], yb[64], m = 0;
        for (int i = 0; i < n && m < 64; i++)
            if (rs[i].x <= x0 && rs[i].x + rs[i].w >= x1) { ya[m] = rs[i].y; yb[m] = rs[i].y + rs[i].h; m++; }
        for (int i = 1; i < m; i++) {
            int a = ya[i], b = yb[i], j = i - 1;
            while (j >= 0 && ya[j] > a) { ya[j+1] = ya[j]; yb[j+1] = yb[j]; j--; }
            ya[j+1] = a; yb[j+1] = b;
        }
        int cov = 0, ca = 0, cb = 0;
        for (int i = 0; i < m; i++) {
            if (i == 0) { ca = ya[i]; cb = yb[i]; continue; }
            if (ya[i] > cb) { cov += cb - ca; ca = ya[i]; cb = yb[i]; }
            else if (yb[i] > cb) cb = yb[i];
        }
        if (m) cov += cb - ca;
        area += (uint64_t)(x1 - x0) * (uint64_t)cov;
    }
    return area;
}
inline DeBox de_union(const DeBox& a, const DeBox& b) {
    return DeBox{ a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0,
                  a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1 };
}
constexpr int DE_MAX_BOXES = 4;     // passes per round: each one walks the whole scene
constexpr int DE_MAX_DONE = 64;
// kurono.gfx.exact (default): a pass costs about as much as this many pixels. two boxes are
// joined when that is cheaper than two passes, and a part painted twice is cut out when it is
// larger than the passes the cut adds. so a ring around a still window stays a ring and the
// window inside is not drawn.
constexpr int DE_EXACT_BOXES = 10;
constexpr uint64_t DE_PASS_PX = 120000;
// against one whole pass, which asks nothing twice and has the largest copies: over a live
// wallpaper five passes more were half a millisecond slower with 0.87 million pixels less,
// so there a pass is worth about 300000.
constexpr uint64_t DE_PASS_PX_FULL = 350000;

int de_cut(DeBox* b, int n, int cap, const DeBox& k) {
    for (int p = n - 1; p >= 0; p--) {
        const DeBox a = b[p];
        if (a.x0 >= k.x1 || k.x0 >= a.x1 || a.y0 >= k.y1 || k.y0 >= a.y1) continue;
        DeBox q[4]; int m = 0;
        if (a.y0 < k.y0) q[m++] = DeBox{ a.x0, a.y0, a.x1, k.y0 };
        if (a.y1 > k.y1) q[m++] = DeBox{ a.x0, k.y1, a.x1, a.y1 };
        const int y0 = a.y0 > k.y0 ? a.y0 : k.y0, y1 = a.y1 < k.y1 ? a.y1 : k.y1;
        if (a.x0 < k.x0) q[m++] = DeBox{ a.x0, y0, k.x0, y1 };
        if (a.x1 > k.x1) q[m++] = DeBox{ k.x1, y0, a.x1, y1 };
        const int ox0 = a.x0 > k.x0 ? a.x0 : k.x0, ox1 = a.x1 < k.x1 ? a.x1 : k.x1;
        if (n - 1 + m > cap || (m > 1 && (uint64_t)(ox1 - ox0) * (uint64_t)(y1 - y0) < DE_PASS_PX * (uint64_t)(m - 1))) continue;
        b[p] = b[--n];
        for (int i = 0; i < m; i++) b[n++] = q[i];
    }
    return n;
}

// group rects into at most DE_MAX_BOXES boxes: merge the pair whose common
// box adds the least area, while that is small or there are too many.
int de_cluster_exact(DeBox* bx, int n) {
    for (;;) {
        int bi = 0, bj = 1;
        int64_t best = INT64_MAX;
        for (int i = 0; i < n; i++)
            for (int j = i + 1; j < n; j++) {
                const int64_t add = (int64_t)de_area(de_union(bx[i], bx[j])) - (int64_t)de_area(bx[i]) - (int64_t)de_area(bx[j]);
                if (add < best) { best = add; bi = i; bj = j; }
            }
        if (n <= 1 || (n <= DE_EXACT_BOXES && best > (int64_t)DE_PASS_PX)) break;
        bx[bi] = de_union(bx[bi], bx[bj]);
        bx[bj] = bx[--n];
    }
    // the smaller of two that overlap gives the part away
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++) {
            if (i == j || de_area(bx[j]) > de_area(bx[i]) || (de_area(bx[j]) == de_area(bx[i]) && j < i)) continue;
            DeBox one[4] = { bx[j] };
            const int m = de_cut(one, 1, 4, bx[i]);
            if (m == 1 && one[0].x0 == bx[j].x0 && one[0].x1 == bx[j].x1 && one[0].y0 == bx[j].y0 && one[0].y1 == bx[j].y1) continue;
            if (n - 1 + m > DE_EXACT_BOXES + 6) continue;
            if (!m) { bx[j] = bx[--n]; i = -1; break; }
            bx[j] = one[0];
            for (int k = 1; k < m; k++) bx[n++] = one[k];
            i = -1; break;                       // look at all of them again
        }
    return n;
}
int de_cluster(DeBox* bx, int n) {
    for (;;) {
        if (n <= 1) return n;
        int bi = 0, bj = 1;
        uint64_t best = ~0ull;
        for (int i = 0; i < n; i++)
            for (int j = i + 1; j < n; j++) {
                uint64_t u = de_area(de_union(bx[i], bx[j]));
                uint64_t s = de_area(bx[i]) + de_area(bx[j]);
                uint64_t waste = u > s ? u - s : 0;
                if (waste < best) { best = waste; bi = i; bj = j; }
            }
        if (n <= DE_MAX_BOXES && best > 16384) return n;
        bx[bi] = de_union(bx[bi], bx[bj]);
        bx[bj] = bx[n - 1];
        n--;
    }
}
}

static uint64_t g_scis_area = 0;     // pixels the last frame's passes repainted
static bool g_scis_full = false;
static bool g_scis_copied = false;
void DesktopEnvironment::LastScissorStats(uint64_t* area_px, bool* full) {
    if (area_px) *area_px = g_scis_area;
    if (full) *full = g_scis_full;
}

// the gfx oracle's reference frame: the whole scene drawn by the default
// renderer (the scissor flag is off while it runs), nothing presented.
void DesktopEnvironment::RenderReference() {
    bool was = Graphics::ScissorEnabled();
    Graphics::SetScissorEnabled(false);
    // the reference frame must start from a clean full repaint, or translucent layers
    // blend over the partial frame and the check sees a false mismatch. force the
    // wallpaper blit instead of a full dirty mark.
    g_wp_force_full = true;
    bool gg = g_guard_on; g_guard_on = false;
    de_render_full();
    g_guard_on = gg;
    g_wp_force_full = false;
    Graphics::SetScissorEnabled(was);
}

void DesktopEnvironment::SetScissorGuard(bool on) { g_guard_on = on; }

// kurono.gfx.onepass: a drag moved by copy on a live wallpaper frame. the wallpaper and the
// desktop are drawn once (wallpaper only where no opaque window covers it), the windows
// are drawn only inside the damage boxes, and the overlays are drawn once over the new
// wallpaper. only when nothing is animating or floating over a window.
enum OnepassWhy {
    OP_OK = 0, OP_ANIM, OP_MENU, OP_CC, OP_BAR, OP_WS, OP_BATT, OP_CAM, OP_PICK,
    OP_SWITCH, OP_CTX, OP_SHARE, OP_FULL, OP_ALPHA, OP_PROGRAM, OP_OTHER
};
static const char* const kOpName[OP_OTHER + 1] = {
    "ran", "anim", "menu", "cc", "bar", "ws", "battery", "camera", "picker",
    "switching", "ctxmenu", "sharing", "fullscreen", "alpha", "program-window", "notdrag/copy/wp"
};
static int de_onepass_reason(const Graphics::Rect* oc, int no) {
    if (!FrameCost::g_onepass || !WindowManager::IsWindowDragActive()) return OP_OTHER;
    if (WindowManager::HasActiveAnimations(false) || WindowManager::IsTabSwitcherOpen() ||
        WindowManager::IsContextMenuOpen()) return OP_ANIM;
    if (ControlCenter::IsOpen() || ControlCenter::IsAnimating()) return OP_CC;
    if (Taskbar::IsAnimating() || Taskbar::volume_popup_open || Taskbar::StartMenuOpen()) return OP_BAR;
    if (WsOverview::IsOpen() || Desktop::IsAnimating()) return OP_WS;
    if (BatteryMenu::IsOpen() || BatteryMenu::IsAnimating() || BatteryCritical::IsActive() || HotPanel::IsActive()) return OP_BATT;
    if (CameraPrompt::IsActive() || OsdView::Visible()) return OP_CAM;
    if (KCast::PickerActive() || KCastPicker::IsOpen()) return OP_PICK;
    if (Workspaces::Switching()) return OP_SWITCH;
    if (Desktop::ContextMenuOpen()) return OP_CTX;
    if (KCast::SharingActive()) return OP_SHARE;
    const Window* ws = WindowManager::GetWindows();
    for (int i = 0; i < WM_MAX_WINDOWS; i++) {
        const Window* w = &ws[i];
        if (w->state == WIN_CLOSED || !w->visible || w->state == WIN_MINIMIZED) continue;
        if (!Workspaces::WindowShown(w->id)) continue;
        if (w->state == WIN_FULLSCREEN) return OP_FULL;
        if (w->alpha < 255) return OP_ALPHA;
    }
    return OP_OK;
}
static bool de_onepass_ok(const Graphics::Rect* oc, int no) { return de_onepass_reason(oc, no) == OP_OK; }

static uint32_t s_op_count[OP_OTHER + 1];
static uint32_t s_op_ms = 0;
static void de_onepass_count(int why) {
    s_op_count[why]++;
    DragLog::Why(why, kOpName[why]);
    if (!FrameCost::g_prof) return;
    uint32_t now = Timer::GetRealMs();
    if (!s_op_ms) s_op_ms = now;
    if (now - s_op_ms < 10000u) return;
    s_op_ms = now;
    SerialLogger::Log("[onepass]");
    for (int i = 0; i <= OP_OTHER; i++) {
        if (!s_op_count[i]) continue;
        SerialLogger::Log(" "); SerialLogger::Log(kOpName[i]); SerialLogger::Log("="); SerialLogger::LogDec((int)s_op_count[i]);
        s_op_count[i] = 0;
    }
    SerialLogger::Log("\r\n");
}

// a single pass with a program's window on screen measured slower, so those drags keep the
// two-pass path unless kurono.gfx.onepass.wl=1.
static bool de_program_window_shown() {
    if (FrameCost::g_onepass_wl) return false;
    const Window* ws = WindowManager::GetWindows();
    for (int i = 0; i < WM_MAX_WINDOWS; i++) {
        const Window* w = &ws[i];
        if (w->state == WIN_CLOSED || !w->visible || w->state == WIN_MINIMIZED) continue;
        if (Workspaces::WindowShown(w->id) && WaylandServer::IsWaylandWindow(w->id)) return true;
    }
    return false;
}

static void de_render_onepass(const DeBox* bx, int nb) {
    const int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    Graphics::Rect rb[64];
    int rn = nb < 64 ? nb : 64;
    for (int i = 0; i < rn; i++) rb[i] = Graphics::Rect{ bx[i].x0, bx[i].y0, bx[i].x1 - bx[i].x0, bx[i].y1 - bx[i].y0 };
    Graphics::SetClipRegion(rb, rn);
    static Graphics::Rect canon[Graphics::CLIP_MAX];
    int cn = Graphics::ClipRegionCount();
    if (cn > (int)Graphics::CLIP_MAX) cn = (int)Graphics::CLIP_MAX;
    for (int i = 0; i < cn; i++) canon[i] = Graphics::ClipRegionBox(i);
    Graphics::SetScissor(0, 0, sw, sh);
    if (GfxTrace::On()) GfxTrace::Mark(GfxTrace::PH_BG);
    { FrameCost::Prof _p(FrameCost::S_DESK); Desktop::Render(); }
    guard_section("desktop");
    if (GfxTrace::On()) GfxTrace::Mark(GfxTrace::PH_WIN);
    {
        FrameCost::Prof _p(FrameCost::S_WINS);
        WindowManager::RenderOnepass(canon, cn);
    }
    guard_section("windows");
    Graphics::SetScissor(0, 0, sw, sh);
    FrameCost::Prof _ovl(FrameCost::S_OVL);
    SnapAssist::PaintOver();
    WaylandServer::DispatchPendingFrames();
    WsOverview::Render();
    {
        uint64_t b0 = FrameCost::g_meas ? FrameCost::Tsc() : 0;
        Taskbar::Render();
        if (FrameCost::g_meas) { uint64_t c = FrameCost::Tsc() - b0; FrameCost::Add(FrameCost::S_BAR, c); _ovl.t += c; }
    }
    WindowManager::RenderMotionOverlay();
    WindowManager::RenderTabSwitcher();
    ControlCenter::Render();
    BatteryMenu::Render();
    BatteryCritical::Render();
    HotPanel::Render();
    NotificationManager::Render();
    CameraPrompt::Render();
    OsdView::Render();
    KCast::RenderOverlay();
    Graphics::ClearClipRegion();
    Graphics::ClearScissor();
}

int DesktopEnvironment::RenderScissored() {
    const int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    WindowManager::BeginFrame();   // kurono.wm.tickonce
    FrameCost::FrameBeginYield();
    { Graphics::Rect tmpd[8]; FrameCost::FrameMoved(Graphics::GetFrameDamage(tmpd, 8) > 0); }
    LiveWP::FrameBegin();          // live wallpaper: before the damage is collected
    g_scis_area = 0;
    g_scis_full = false;
    if (GfxTrace::On()) GfxTrace::Mark(GfxTrace::PH_DMG);   // damage collection
    // damage the scene would only add while drawing: the vacated software
    // cursor and the old footprint of a moved window.
    Mouse::DamageLastSoftware();
    WindowManager::CollectLastPaintedDamage();
    // what overlays drew over the scene last frame (a menu, the control center,
    // a toast, a dock tooltip) is repainted from below this frame: when one closes
    // or moves nothing else marks the place it vacated, and it stayed on screen.
    static Graphics::Rect s_self_prev[32];
    static int s_self_prev_n = 0;
    (void)Graphics::TakeScissorSelfDamage(nullptr, 0);
    if (Graphics::ScissorSelfCarry())
    for (int i = 0; i < s_self_prev_n; i++)
        Graphics::MarkDirty(s_self_prev[i].x, s_self_prev[i].y, s_self_prev[i].w, s_self_prev[i].h);
    // kurono.gfx.scissordebug=1: what last frame's pass drew over the scene.
    if (Graphics::ScissorDebug() && WindowManager::IsWindowDragActive() && s_self_prev_n) {
        static int s_dbg_self = 0;
        if (s_dbg_self < 96) {
            SerialLogger::Log("[scissor] selfcarry n=");
            SerialLogger::LogDec(s_self_prev_n);
            for (int i = 0; i < s_self_prev_n && i < 8; i++) {
                SerialLogger::Log(" (");
                SerialLogger::LogDec(s_self_prev[i].x); SerialLogger::Log(",");
                SerialLogger::LogDec(s_self_prev[i].y); SerialLogger::Log(",");
                SerialLogger::LogDec(s_self_prev[i].w); SerialLogger::Log(",");
                SerialLogger::LogDec(s_self_prev[i].h); SerialLogger::Log(")");
            }
            SerialLogger::Log("\r\n");
            s_dbg_self++;
        }
    }
    if (g_scis_need_full) { g_scis_need_full = false; Graphics::MarkFullScreenDirty(); }
    // kurono.wm.tabopenfull makes an opening alt-tab frame start as one full pass,
    // because the switcher marks the whole screen. kurono.wm.tabopenkeep keeps the
    // previous scene, repairs damage, then draws the switcher over a copied buffer.
    bool tab_keep_ok = !Taskbar::IsAnimating() && !Desktop::IsAnimating() &&
                       !ControlCenter::IsOpen() && !ControlCenter::IsAnimating();
    bool tab_keep = tab_keep_ok && WindowManager::TabOpenKeepFrame();
    WindowManager::KeepSceneFrame();   // drop any stale arming
    // the software cursor was drawn into the buffer after last frame's render.
    // the keep pass copies and samples that buffer, so repaint the cursor's spot
    // (and its last spot, marked above) first: DrawAt puts it back on top after
    // the render, but a stale arrow must not land in a thumbnail.
    if (tab_keep) Mouse::DamageCursor(Mouse::mx, Mouse::my);
    if (!tab_keep && WindowManager::TabOpeningFullFrame()) Graphics::MarkFullScreenDirty();
    // kurono.wm.morphdmg (default):
    WindowManager::MorphFrameBegin();
    // kurono.wm.morphkeep: a morph's old picture is what the previous frame
    // composited; take it before the passes repaint it.
    WindowManager::MorphKeepBegin();
    SnapAssist::Frame();   // its springs step once a frame and mark what they changed
    int cx = 0, cy = 0, cw = 0, ch = 0;
    g_scis_copied = WindowManager::DragMoveByCopy(&cx, &cy, &cw, &ch);
    FrameCost::FrameMoved(g_scis_copied || WindowManager::IsWindowDragActive());
    DeBox done[DE_MAX_DONE];
    int ndone = 0, passes = 0, rounds = 0;
    bool probed = false, full = false;
    while (!full) {
        if (GfxTrace::On()) GfxTrace::Mark(GfxTrace::PH_DMG);   // damage compute per round
        Graphics::Rect rr[64];
        int n = Graphics::GetFrameDamage(rr, 64);
        // kurono.gfx.scissordebug=1: the raw damage of every round, so an
        // oversized repaint can be traced to the rect that caused it.
        if (Graphics::ScissorDebug() && n > 0 && WindowManager::IsWindowDragActive()) {
            static int s_dbg_rects = 0;
            if (s_dbg_rects < 1024) {
                SerialLogger::Log("[scissor] dmg round ");
                SerialLogger::LogDec(rounds);
                SerialLogger::Log(" n=");
                SerialLogger::LogDec(n);
                SerialLogger::Log(g_scis_copied ? " copy" : " nocopy");
                for (int i = 0; i < n && i < 8; i++) {
                    SerialLogger::Log(" (");
                    SerialLogger::LogDec(rr[i].x); SerialLogger::Log(",");
                    SerialLogger::LogDec(rr[i].y); SerialLogger::Log(",");
                    SerialLogger::LogDec(rr[i].w); SerialLogger::Log(",");
                    SerialLogger::LogDec(rr[i].h); SerialLogger::Log(")");
                }
                SerialLogger::Log("\r\n");
                s_dbg_rects++;
            }
        }
        const bool exact = FrameCost::g_exact;
        DeBox bx[64];
        int nb = 0;
        int nclip = 0;
        for (int i = 0; i < n; i++) {
            Graphics::Rect r = rr[i];
            if (r.x < 0) { r.w += r.x; r.x = 0; }
            if (r.y < 0) { r.h += r.y; r.y = 0; }
            if (r.x + r.w > sw) r.w = sw - r.x;
            if (r.y + r.h > sh) r.h = sh - r.y;
            if (r.w <= 0 || r.h <= 0) continue;
            rr[nclip++] = r;
            if (exact) {
                // what this frame has not painted yet
                DeBox pc[4]; int np = 1;
                pc[0] = DeBox{ r.x, r.y, r.x + r.w, r.y + r.h };
                for (int k = 0; k < ndone && np; k++) np = de_cut(pc, np, 4, done[k]);
                for (int k = 0; k < np && nb < 60; k++) bx[nb++] = pc[k];
                if (nb >= 60) bx[59] = DeBox{ 0, 0, sw, sh };
                continue;
            }
            bool covered = false;
            for (int k = 0; k < ndone && !covered; k++) covered = de_box_has(done[k], r);
            if (!covered) bx[nb++] = DeBox{ r.x, r.y, r.x + r.w, r.y + r.h };
        }
        uint64_t src_tot = de_union_area(rr, nclip);   // what really changed this round
        if (nb == 0) {
            if (passes > 0 || probed) break;
            probed = true;
            passes++;
            Graphics::SetScissor(0, 0, 0, 0);
            de_render_full();
            Graphics::ClearScissor();
            continue;
        }
        if (Graphics::ScissorDebug() && GfxBench::Running()) {
            static int s_raw = 0;
            if (rounds > 0 && s_raw < 48) {
                for (int i = 0; i < nb && i < 6; i++, s_raw++) {
                    SerialLogger::Log("[scissor] round ");
                    SerialLogger::LogDec(rounds);
                    SerialLogger::Log(" new damage (");
                    SerialLogger::LogDec(bx[i].x0); SerialLogger::Log(","); SerialLogger::LogDec(bx[i].y0);
                    SerialLogger::Log(")-(");
                    SerialLogger::LogDec(bx[i].x1); SerialLogger::Log(","); SerialLogger::LogDec(bx[i].y1);
                    SerialLogger::Log(rounds == 1 && g_scis_copied ? ") after a copy\r\n" : ")\r\n");
                }
            }
        }
        nb = exact ? de_cluster_exact(bx, nb) : de_cluster(bx, nb);
        uint64_t tot = 0;
        for (int i = 0; i < nb; i++) tot += de_area(bx[i]);
        // decide a full repaint from the damage that really changed, not from clustered
        // boxes: a window and its dock tile have a huge common box. `over` means the cheap
        // passes did not converge.
        bool over = rounds >= 3 || ndone + nb > (exact ? DE_MAX_DONE : 16);
        uint64_t area = g_anim_full_legacy ? tot : src_tot;
        full = over || area * 5 >= (uint64_t)sw * (uint64_t)sh * 3;
        // the boxes hold only what changed: one whole pass is cheaper only when they and
        // their passes cost as much.
        // a drag moved by copy over a live wallpaper changes only the visible wallpaper and
        // what the move uncovered: keep those boxes, a full pass would draw the opaque windows
        // under them again.
        const bool program_shown = FrameCost::g_onepass && rounds == 0 && de_program_window_shown();
        const bool onepass_drag = FrameCost::g_onepass && !program_shown && (g_scis_copied || WindowManager::IsWindowDragActive()) && rounds == 0;
        if (FrameCost::g_onepass && rounds == 0 && !onepass_drag && WindowManager::IsWindowDragActive())
            de_onepass_count(program_shown ? OP_PROGRAM : OP_OTHER);
        const bool wp_drag = ((FrameCost::g_vis_drag && LiveWP::TookPicture() && g_scis_copied) ||
                              onepass_drag) && rounds == 0;
        if (exact) full = over || (!wp_drag && tot + (uint64_t)nb * DE_PASS_PX_FULL >= (uint64_t)sw * (uint64_t)sh);
        // kurono.fcprof=2: why a frame became one full repaint.
        if (full && FrameCost::g_prof_why && rounds > 0) {
            static uint32_t s_why_n = 0;
            if (s_why_n < 400) {
                s_why_n++;
                SerialLogger::Log("[fcwhy] round="); SerialLogger::LogDec(rounds);
                SerialLogger::Log(over ? " over" : " area");
                SerialLogger::Log(" ndone="); SerialLogger::LogDec(ndone);
                SerialLogger::Log(" nb="); SerialLogger::LogDec(nb);
                SerialLogger::Log(" src_kpx="); SerialLogger::LogDec((int)(src_tot / 1000u));
                SerialLogger::Log(" n="); SerialLogger::LogDec(nclip);
                for (int i = 0; i < nclip && i < (over ? 6 : 32); i++) {
                    SerialLogger::Log(" ("); SerialLogger::LogDec(rr[i].x); SerialLogger::Log(",");
                    SerialLogger::LogDec(rr[i].y); SerialLogger::Log(" "); SerialLogger::LogDec(rr[i].w);
                    SerialLogger::Log("x"); SerialLogger::LogDec(rr[i].h); SerialLogger::Log(")");
                }
                SerialLogger::Log(" new:");
                for (int i = 0; i < nb && i < 4; i++) {
                    SerialLogger::Log(" ["); SerialLogger::LogDec(bx[i].x0); SerialLogger::Log(",");
                    SerialLogger::LogDec(bx[i].y0); SerialLogger::Log("-"); SerialLogger::LogDec(bx[i].x1);
                    SerialLogger::Log(","); SerialLogger::LogDec(bx[i].y1); SerialLogger::Log("]");
                }
                SerialLogger::Log("\r\n");
            }
        }
        if (full) { nb = 1; bx[0] = DeBox{ 0, 0, sw, sh }; Graphics::MarkFullScreenDirty(); }
        if (rounds > 0 && Graphics::ScissorDebug() && GfxBench::Running()) {
            static int s_dbg = 0;
            for (int i = 0; i < nb && s_dbg < 64; i++, s_dbg++) {
                SerialLogger::Log("[scissor] round ");
                SerialLogger::LogDec(rounds);
                SerialLogger::Log(" box (");
                SerialLogger::LogDec(bx[i].x0); SerialLogger::Log(","); SerialLogger::LogDec(bx[i].y0);
                SerialLogger::Log(")-(");
                SerialLogger::LogDec(bx[i].x1); SerialLogger::Log(","); SerialLogger::LogDec(bx[i].y1);
                SerialLogger::Log(full ? ") full\r\n" : ")\r\n");
            }
        }
        // mark every box of the round first: the boxes of this round count as
        // repainted for the marks the scene makes while drawing them.
        if (!full) for (int i = 0; i < nb; i++) Graphics::MarkDirty(bx[i].x0, bx[i].y0, bx[i].x1 - bx[i].x0, bx[i].y1 - bx[i].y0);
        // the direct flip's buffer may be a picture or two old: bring it up to date, except
        // inside these boxes, which are painted from the wallpaper up now.
        static_assert(sizeof(DeBox) == 4 * sizeof(int), "a box is four ints");
        Graphics::PaintsFromBelow(&bx[0].x0, nb);
        if (!full && onepass_drag) {
            Graphics::Rect oc1[64];
            int no1 = WindowManager::OpaqueRects(oc1, 64);
            const int why = de_onepass_reason(oc1, no1);
            if (FrameCost::g_onepass) de_onepass_count(why);
            if (why == OP_OK) {
                de_render_onepass(bx, nb);
                passes++;
                for (int i = 0; i < nb; i++) {
                    g_scis_area += de_area(bx[i]);
                    if (ndone < DE_MAX_DONE) done[ndone++] = bx[i];
                }
                rounds++;
                continue;
            }
        }
        for (int i = 0; i < nb; i++) {
            Graphics::SetScissor(bx[i].x0, bx[i].y0, bx[i].x1 - bx[i].x0, bx[i].y1 - bx[i].y0);
            if (g_guard_on) {
                size_t need = (size_t)Graphics::GetPitch() * (size_t)sh;
                if (g_guard_cap < need) { g_guard_snap = (uint8_t*)PMM::AllocBytes(need); g_guard_cap = g_guard_snap ? need : 0; }
                if (g_guard_snap && Graphics::GetBackBuffer()) memcpy(g_guard_snap, Graphics::GetBackBuffer(), need);
                g_gb[0] = bx[i].x0; g_gb[1] = bx[i].y0; g_gb[2] = bx[i].x1; g_gb[3] = bx[i].y1;
            }
            de_render_full();
            Graphics::ClearScissor();
            passes++;
            g_scis_area += de_area(bx[i]);
            if (ndone < DE_MAX_DONE) done[ndone++] = bx[i];
        }
        rounds++;
    }
    // kurono.wm.tabopenkeep: the repair passes above (if any) left the whole
    // scene correct in the buffer. one whole-output pass now copies it aside for
    // the fade frames and draws the switcher, without compositing the scene
    // again. a frame that already fell back to a full pass did its own composite
    // and capture, so this is skipped.
    if (tab_keep && !full) {
        Graphics::SetScissor(0, 0, sw, sh);
        WindowManager::ArmKeepScene();
        de_render_full();
        Graphics::ClearScissor();
        Graphics::MarkFullScreenDirty();
        passes++;
        full = true;
    }
    g_scis_full = full;
    s_self_prev_n = Graphics::TakeScissorSelfDamage(s_self_prev, 32);
    // the moved window's new place goes to the present; it was not repainted.
    if (g_scis_copied && !full) Graphics::MarkDirty(cx, cy, cw, ch);
    // kurono.gfx.scissorverify=N: every Nth frame, keep what the passes (and a
    // move by copy) produced, repaint the whole frame from scratch and compare.
    // a difference means the partial frame was wrong, not just unpresented;
    // the box is logged. the full frame is what gets presented.
    int every = Graphics::ScissorVerifyEvery();
    if (every > 0 && !full) {
        static uint32_t s_n = 0, s_ok = 0, s_bad = 0;
        static uint8_t* s_ref = nullptr;
        static size_t s_ref_bytes = 0;
        uint8_t* bb = Graphics::GetBackBuffer();
        size_t need = (size_t)Graphics::GetPitch() * (size_t)sh;
        // time driven animations would differ between the two renders, and a
        // resting software arrow stays in the back buffer on purpose (it is
        // drawn over every frame): those are not checked. the snap glass and strip step
        // once a frame, so both renders show them alike.
        bool moving = WindowManager::HasActiveAnimations(false) || Taskbar::IsAnimating() || Desktop::IsAnimating() ||
                      ControlCenter::IsAnimating() || NotificationManager::ActiveCount() > 0 || KSS::Anim::Active();
        if (bb && !moving && (++s_n % (uint32_t)every) == 0 && Graphics::GetBpp() == 32) {
            if (s_ref_bytes < need) {
                if (s_ref) PMM::FreeBytes(s_ref, s_ref_bytes);
                s_ref = (uint8_t*)PMM::AllocBytes(need);
                s_ref_bytes = s_ref ? need : 0;
            }
            if (s_ref) {
                memcpy(s_ref, bb, need);
                Graphics::MarkFullScreenDirty();
                Graphics::SetScissor(0, 0, sw, sh);
                de_render_full();
                Graphics::ClearScissor();
                uint32_t pitch = Graphics::GetPitch();
                uint32_t nd = 0;
                int md = 0;
                int x0 = sw, y0 = sh, x1 = -1, y1 = -1;
                int ax = -100, ay = -100;
                if (!Mouse::LastSoftwarePos(ax, ay)) { ax = -100; ay = -100; }
                for (int y = 0; y < sh; y++) {
                    const uint32_t* a = (const uint32_t*)(s_ref + (size_t)y * pitch);
                    const uint32_t* b = (const uint32_t*)(bb + (size_t)y * pitch);
                    for (int x = 0; x < sw; x++) {
                        if (a[x] == b[x]) continue;
                        if (x >= ax - 1 && x < ax + 13 && y >= ay - 1 && y < ay + 17) continue;
                        nd++;
                        for (int c = 0; c < 24; c += 8) {   // how far off at most, 1 or 2 is not visible
                            const int e = (int)((a[x] >> c) & 255) - (int)((b[x] >> c) & 255);
                            if ((e < 0 ? -e : e) > md) md = e < 0 ? -e : e;
                        }
                        if (x < x0) x0 = x;
                        if (x > x1) x1 = x;
                        if (y < y0) y0 = y;
                        if (y > y1) y1 = y;
                    }
                }
                if (nd) s_bad++; else s_ok++;
                if (nd && s_bad <= 24) {
                    SerialLogger::Log("[scissor] verify MISMATCH ");
                    SerialLogger::LogDec((int)nd);
                    SerialLogger::Log(" px, off by up to ");
                    SerialLogger::LogDec(md);
                    SerialLogger::Log(", in (");
                    SerialLogger::LogDec(x0); SerialLogger::Log(","); SerialLogger::LogDec(y0);
                    SerialLogger::Log(")-(");
                    SerialLogger::LogDec(x1 + 1); SerialLogger::Log(","); SerialLogger::LogDec(y1 + 1);
                    SerialLogger::Log(g_scis_copied ? ") on a move-by-copy frame\r\n" : ")\r\n");
                }
                if (((s_ok + s_bad) % 50) == 0) {
                    SerialLogger::Log("[scissor] verify: ");
                    SerialLogger::LogDec((int)s_ok);
                    SerialLogger::Log(" frames equal to a full repaint, ");
                    SerialLogger::LogDec((int)s_bad);
                    SerialLogger::Log(" differ\r\n");
                }
            }
        }
    }
    WindowManager::EndFrame();   // kurono.wm.tabtrack
    return passes;
}

#include "../drivers/click_rules.h"
// double-click tracking state
static uint32_t last_click_time_ms = 0;
static int last_click_x = -1, last_click_y = -1;

void DesktopEnvironment::HandleInput(int mx,int my,bool mouse_down,bool clicked,char key){
    // the screen sharing picker is modal; the stop mark is topmost.
    if (KCast::PickerActive()) {
        KCast::HandlePointer(mx, my, mouse_down, clicked);
        return;
    }
    if (clicked && KCast::HandlePointer(mx, my, mouse_down, clicked)) return;
    // the workspace overview owns the pointer and the keyboard while it is up
    if (KCastPicker::HandleInput(mx, my, mouse_down, clicked)) return;
    if (WsOverview::HandleInput(mx, my, mouse_down, clicked, key)) return;
    // the offer after a snap owns the pointer over its panel
    {
        int ox = mx, oy = my;
        if (clicked) Mouse::ClickAt(ox, oy);
        if (SnapAssist::HandleInput(ox, oy, mouse_down, clicked, key)) return;
    }
    // the control center owns the keyboard and printable text while it is open.
    if (ControlCenter::HandleChar(key)) key = 0;
    ControlCenter::HandleMouse(mx, my, mouse_down);
    // Delta-time bookkeeping for all UI animations.
    uint32_t now_ms  = Timer::GetRealMs();
    uint32_t delta_ms = (de_last_frame_ms == 0) ? 16 : (now_ms - de_last_frame_ms);
    if (delta_ms > 100) delta_ms = 100;
    de_last_frame_ms = now_ms;

    Desktop::Tick(delta_ms, mx, my);
    Taskbar::Tick(delta_ms, mx, my);

    WindowManager::HandlePointerMove(mx, my);
    // forward pointer motion + left-button transitions to wayland clients;
    // mouse_down is the held-state, so edge-detecting it yields press/release.
    WaylandServer::ForwardPointerMotion(mx, my);
    // where this frame's click happened (the pointer may have moved on since)
    int click_x = mx, click_y = my;
    if (clicked) Mouse::ClickAt(click_x, click_y);
    {
        static bool wl_prev_left = false;
        // a press whose release (or the release before it) fell into the same frame never showed in the held
        // state, so a wayland window lost the click: send the edges the queue knows of.
        if (clicked) {
            if (wl_prev_left) WaylandServer::ForwardPointerButton(click_x, click_y, WaylandServer::WL_BTN_LEFT, false);
            WaylandServer::ForwardPointerButton(click_x, click_y, WaylandServer::WL_BTN_LEFT, true);
            wl_prev_left = true;
        }
        if (mouse_down != wl_prev_left) {
            WaylandServer::ForwardPointerButton(mx, my, WaylandServer::WL_BTN_LEFT, mouse_down);
            wl_prev_left = mouse_down;
        }
    }

    // alt-tab cycles focus through visible windows by id, which gives a stable round trip
    // even though the z-order field changes only on focus. closed slots can sit between
    // live windows, so gather from the whole array.

    NightLight::Tick();   // the night light schedule
    Magnifier::Tick();    // the zoom spring and pan

    ClipboardUI::Tick();   // a clipboard history pick pastes itself
    EmojiPicker::Pump();   // super+.
    EmojiKernel::Tick();

    // print screen: a png of the screen (shift: the focused window) in
    // ~/Pictures and on the clipboard. the key press is recorded by InputManager::Poll.
    {
        int shot = Screenshot::TakeRequest();
        if (shot) {
            char path[96];
            path[0] = 0;
            bool ok = Screenshot::CaptureToPictures(shot == 2, path, (int)sizeof(path));
            SerialLogger::Log(ok ? "[screenshot] saved " : "[screenshot] FAILED ");
            SerialLogger::Log(path);
            SerialLogger::Log("\r\n");
            if (ok) {   // ready to paste into a page or a guest app
                const int sz = KVFS::GetFileSize(path);
                uint8_t* png = sz > 0 && (uint32_t)sz <= ClipboardManager::MAX_BLOB ? (uint8_t*)KernelHeap::Alloc((size_t)sz) : nullptr;
                if (png && KVFS::ReadFile(path, png, (uint32_t)sz) == sz) ClipboardManager::SetPng(png, (uint32_t)sz);
                if (png) KernelHeap::Free(png);
            }
            const char* name = path;
            for (const char* q = path; *q; q++) if (*q == '/') name = q + 1;
            if (ok) NotificationManager::Post(shot == 2 ? "Window screenshot saved" : "Screenshot saved",
                                              name, NotificationManager::ICON_SUCCESS, 3000);
            else    NotificationManager::Post("Screenshot", shot == 2 ? "No window to capture" : "Could not save the screenshot",
                                              NotificationManager::ICON_WARNING, 3000);
        }
    }

    // kos window ops and screenshots from a shell (kcmd kos ...)
    Kos::ApplyPendingUi();

    // perf hud toggle (f12) + window snapping (super+arrows), press-edge only.
    {
        const KeyboardState& kss = Keyboard::GetState();
        static bool f12_was = false;
        bool f12_now = Keyboard::IsKeyPressed(KEY_F12);
        if (f12_now && !f12_was) PerfHUD::Toggle();
        f12_was = f12_now;

        WindowManager::TakeSnaps();   // super+arrows, queued on the input path so a short press counts
        // super+f: full screen toggle for the focused window
        static bool fs_was = false;
        bool fs_now = kss.super && Keyboard::IsKeyPressed(KEY_F);
        if (fs_now && !fs_was) {
            Window* fw = WindowManager::GetFocusedWindow();
            if (fw) WindowManager::ToggleFullscreen(fw->id);
        }
        fs_was = fs_now;
        // super+/: the input manager saw the edge; open the shortcuts page here,
        // on the desktop frame, like the Settings icon does.
        if (InputManager::TakeOpenShortcutsRequest()) SystemSettings::OpenPage("shortcuts");
        // super+space / the menu bar magnifier: the search panel, served on this frame (keys it
        // queued from the input thread too)
        if (InputManager::TakeSearchRequest()) SearchPanel::Request();
        SearchPanel::Pump();
        // alt+f4, the same close as the titlebar's red button
        if (InputManager::TakeCloseWindowRequest()) {
            Window* fw = WindowManager::GetFocusedWindow();
            if (fw && fw->visible && fw->closable && fw->state != WIN_CLOSED && fw->state != WIN_MINIMIZED)
                WindowManager::UserCloseWindow(fw->id);
        }
    }

    // right-click handling - forward event 4 to focused window
    bool right_clicked = Mouse::RightClicked();
    if(right_clicked){
        // a dock tile with a menu (terminal, linux) first, then the window context menu on a titlebar.
        if (dock_menu_right_click(mx, my)) {
            // consumed by the dock menu
        } else if (WindowManager::HandleRightClick(mx, my)) {
            // consumed by the wm context menu - skip default right-click routing.
        } else {
        // check if click is on a window first
        Window* fw = WindowManager::GetFocusedWindow();
        if(fw && fw->visible && fw->state != WIN_CLOSED &&
           mx >= fw->content_x && mx < fw->content_x + fw->content_w &&
           my >= fw->content_y && my < fw->content_y + fw->content_h) {
            if(fw->input){
                { TaskMem::WindowScope _tms(fw->id); fw->input(fw, 4, mx, my); }  // event 4 = right-click
            }
        } else {
            // desktop right-click
            Desktop::HandleRightClick(mx, my);
        }
        }
    }

    if(clicked){
        const int mx = click_x, my = click_y;
        if (dock_menu_click(mx, my)) return;   // a dock menu row
        // an open window context menu eats the next left-click.
        if (WindowManager::HandleContextMenuClick(mx, my)) return;
        // double click: two presses close in time and place, the time the driver saw them (drivers/click_rules.h)
        uint32_t now = Mouse::PressMs();
        bool is_double = false;
        int dx = mx - last_click_x;
        int dy = my - last_click_y;
        if (dx < 0) dx = -dx;
        if (dy < 0) dy = -dy;
        if ((now - last_click_time_ms) < CLICK_DOUBLE_MS && dx < CLICK_DOUBLE_PX && dy < CLICK_DOUBLE_PX && last_click_x >= 0) {
            is_double = true;
        }
        last_click_time_ms = now;
        last_click_x = is_double ? -1 : mx;   // a third press starts again
        last_click_y = my;

        // the critical countdown is modal; the battery menu closes on any outside click (batt pair)
        if(BatteryCritical::HandleClick(mx, my)) return;
        if(HotPanel::HandleClick(mx, my)) return;
        if(CameraPrompt::HandleClick(mx, my)) return;
        if(BatteryMenu::HandleClick(mx, my)) return;
        // control center popup gets first priority while open
        if(ControlCenter::IsOpen()){
            if(ControlCenter::HandleClick(mx, my)) return;
            // click outside the panel was already handled (closed it)
        }

        // taskbar gets next priority
        if(!de_fullscreen_front() && Taskbar::HandleClick(mx,my)) return;
        // then window manager
        if(WindowManager::HandleMouseDown(mx,my)) return;
        // desktop: single click selects/drags, double click opens
        if(Desktop::HandleClick(mx,my)){
            if(is_double) Desktop::HandleDoubleClick(mx,my);
        }
    }
    if(mouse_down){
        // volume slider dragging
        if(Taskbar::volume_popup_open && Taskbar::volume_slider_dragging){
            // use same popup position calculation as rendervolumepopup
            int pop_h = 180;
            int pop_x_unused, pop_y;
            tb_volume_popup_xy(pop_h, 0, pop_x_unused, pop_y);
            int track_y = pop_y + 36;
            int track_h = 110;
            int rel = track_y + track_h - my;
            int vol = (rel * 100) / track_h;
            if(vol < 0) vol = 0;
            if(vol > 100) vol = 100;
            Taskbar::volume_slider_val = vol;
            tb_set_volume(vol);
        }
        WindowManager::HandleMouseMove(mx,my);
    }
    if(!mouse_down){
        if (Taskbar::volume_slider_dragging) tb_keep_volume();
        Taskbar::volume_slider_dragging = false;
        WindowManager::HandleMouseUp(mx,my);
    }
    Desktop::Update(mx,my,mouse_down,clicked);
    // forward keyboard input to focused window or search
    // super+letter and alt+tab are shell shortcuts: the raw char queue still
    // produces their character, so drop it before an app can take it.
    {
        const KeyboardState kbs = Keyboard::CharState();   // as it was when the character was typed
        if (key && kbs.super && key >= 32 && key < 127) key = 0;
        if (key && kbs.alt && (key == '\t' || key == 27)) key = 0;
    }
    if (key && BatteryCritical::HandleKey(key)) key = 0;
    CameraPrompt::HandleKeys();
    if (CameraPrompt::HandleEsc()) key = 0;
    if (key && CameraPrompt::HandleKey(key)) key = 0;     // batt pair
    else if (key && BatteryMenu::HandleKey(key)) key = 0;
    if(key){
        // if search is active, route keys there
        if(Taskbar::search_active){
            if(key == '\n' || key == '\r'){
                // execute search - launch best matching app (substring match)
                Taskbar::search_active = false;
                const char* sb = Taskbar::search_buf;
                int sblen = slen(sb);
                // app database for matching
                static const char* sr2_names[] = {
                    "Terminal","Files","Calculator","Editor",
                    "Settings","Browser","Media Player","Task Manager","Clock"
                };
                int best = -1;
                for(int i=0; i<9 && best<0; i++){
                    int alen2 = slen(sr2_names[i]);
                    for(int s=0; s<=alen2-sblen; s++){
                        bool ok=true;
                        for(int j=0;j<sblen && ok;j++){
                            char a=sr2_names[i][s+j], b=sb[j];
                            if(a>='A'&&a<='Z') a+=32;
                            if(b>='A'&&b<='Z') b+=32;
                            if(a!=b) ok=false;
                        }
                        if(ok){ best=i; break; }
                    }
                }
                if(best>=0){
                    switch(best){
                        case 0: DesktopEnvironment::LaunchTerminal(); break;
                        case 1: DesktopEnvironment::LaunchFileBrowser(); break;
                        case 2: DesktopEnvironment::LaunchCalculator(); break;
                        case 3: DesktopEnvironment::LaunchTextEditor(); break;
                        case 4: DesktopEnvironment::LaunchSettings(); break;
                        case 5: DesktopEnvironment::LaunchBrowser(); break;
                        case 6: DesktopEnvironment::LaunchMediaPlayer(); break;
                        case 7: DesktopEnvironment::LaunchTaskManager(); break;
                        case 8: DesktopEnvironment::LaunchClock(); break;
                    }
                } else {
                    DesktopEnvironment::LaunchTerminal();
                }
                Taskbar::search_buf[0] = 0;
                Taskbar::search_len = 0;
            } else if(key == 27){ // escape
                Taskbar::search_active = false;
                Taskbar::search_buf[0] = 0;
                Taskbar::search_len = 0;
            } else if(key == 8 || key == 127){ // backspace
                if(Taskbar::search_len > 0){
                    Taskbar::search_len--;
                    Taskbar::search_buf[Taskbar::search_len] = 0;
                }
            } else if(key >= 32 && key < 127 && Taskbar::search_len < 60){
                Taskbar::search_buf[Taskbar::search_len++] = key;
                Taskbar::search_buf[Taskbar::search_len] = 0;
            }
        } else {
            Window* fw = WindowManager::GetFocusedWindow();
            if(fw && fw->input){
                { TaskMem::WindowScope _tms(fw->id); fw->input(fw, 2, (int)key, 0); } // event 2 = keypress
            }
        }
    }
}

void DesktopEnvironment::Update(){
    KCast::Tick();   // screen sharing timeouts, closed windows and masks
    WMMotion::SnapCacheTick(Timer::GetRealMs());   // kurono.wm.snapcache
    Taskbar::Update();
    KuiKernel::Pump();   // kui apps: timers, frame requests, focus edges, closed windows
    TerminalApp::FrameTick();     // scroll/caret damage for the damage-only compositor
    SystemSettings::Tick();       // page/theme spring damage
    TaskManagerApp::DebugKillTick();   // no-op unless kurono.tmkill=1
    // Shell commands are drained by ShellProcess when the preemptive
    // scheduler is running; calling Tick here would still run Execute on
    // the GUI thread and freeze the desktop + mouse.
    if (!Scheduler::IsPreemptiveKernelSchedulerActive()) {
        TerminalApp::Tick();
    }
}

void DesktopEnvironment::ReloadFromConfig(){
    UIConfig::Reload();
    UIStyle::Apply();
    Taskbar::ReloadFromConfig();
    Taskbar::ApplyDesktopArea();
    Desktop::ReloadFromConfig();
    WindowManager::ReloadFromConfig();
    Graphics::MarkUIDirty();          // colors/layout/wallpaper may have changed
}

void DesktopEnvironment::LaunchTerminal(){
    TerminalApp::Open();
}
void DesktopEnvironment::LaunchAlpine(){
    // linux turned off in settings: show the linux page instead
    if (!VMHost::Enabled()) { LinuxSettings::OpenPage(); return; }
    AlpineTerminal::Open();   // starts the vm too when it is off
}
void DesktopEnvironment::LaunchFileBrowser(){
    // a kui app now: ring 3 (/system/apps/files) when kurono.r3apps asks for it and the ELF is there,
    // else the same source built into the kernel.
    KuiKernel::Open("files");
}
void DesktopEnvironment::LaunchCalculator(){
    // a kui app: ring 3 (/system/apps/calculator) when kurono.r3apps / ui.conf apps.ring3 asks for
    // it and a launcher is free, else the same source built into the kernel.
    if (KuiKernel::LaunchRing3("calculator")) return;
    TaskMem::AppScope _tms(TaskMem::APP_CALC);   // kurono.taskmem=1: charge to the app
    kui_launch_calculator();
}
void DesktopEnvironment::LaunchTextEditor(){
    // ring 3 (/system/apps/texteditor) when wanted, else the in-kernel kui build
    KuiKernel::Open("texteditor");
}
void DesktopEnvironment::LaunchSettings(){
    SystemSettings::Open();   // route to the new modular settings ui
}
void DesktopEnvironment::LaunchTaskManager(){
    // ring 3 (/system/apps/taskmgr) when wanted, else the in-kernel kui build
    KuiKernel::Open("taskmgr");
}
void DesktopEnvironment::LaunchStore(){
    // the Store (apps/store.cpp), in-kernel kui build
    KuiKernel::Open("store");
}
void DesktopEnvironment::LaunchDebugMode(){
    KuiKernel::Open("debugmode");   // the tests of apps/debug_mode.cpp
}
void DesktopEnvironment::LaunchClock(){
    // a kui app: ring 3 (/system/apps/clock) when wanted, else the in-kernel kui build (clock-sn)
    KuiKernel::Open("clock");
}
void DesktopEnvironment::LaunchCamera(){
    // ring 3 only (/system/apps/camera)
    KuiKernel::Open("camera");
}
void DesktopEnvironment::LaunchBrowser(){
    // the browser is firefox on the linux runtime.
    LaunchFirefox();
}
bool g_media_music_first = true;   // kurono.media.library=0
void DesktopEnvironment::LaunchMediaPlayer(){
    // the music library (/system/apps/mediaplayer, with a Videos button); =0 the video library.
    KuiKernel::Open(g_media_music_first ? "mediaplayer" : "denji");
}
void DesktopEnvironment::LaunchInstaller(){
    // the full screen setup; kurono.setup.classic=1 (or a screen it cannot draw
    // on) keeps the kui installer: ring 3 (/system/apps/installer) when wanted,
    // else the in-kernel build.
    if (SetupScreen::Open()) return;
    KuiKernel::Open("installer");
}
void DesktopEnvironment::LaunchFirefox(){
    // run the firefox launch flow detached in a kernel process, so the gui only queues
    // it and shows a toast. while firefox is open, the dock or menu brings its window
    // forward instead of starting another instance.
    {
        Window* ws = WindowManager::GetWindows();
        for (int i = 0; ws && i < WM_MAX_WINDOWS; i++) {
            Window* w = &ws[i];
            if (w->state == WIN_CLOSED || w->app_icon != (int)AppIcons::FIREFOX) continue;
            if (!WaylandServer::IsWaylandWindow(w->id)) continue;
            if (w->state == WIN_MINIMIZED) WindowManager::Unminimize(w->id);
            WindowManager::Focus(w->id);
            return;
        }
    }
    bool installed = FirefoxLauncher::IsInstalled();
    if(!KernelProcesses::RunShellCommandDetached("firefox")){
        NotificationManager::Post("Firefox",
            "Already starting - give it a moment.",
            NotificationManager::ICON_INFO, 4000);
        return;
    }
    NotificationManager::Post("Firefox",
        installed ? "Starting Firefox..."
                  : "Setting up Firefox - first launch takes a minute...",
        NotificationManager::ICON_INFO, 6000);
}

// session control
static bool de_logout_requested = false;
void DesktopEnvironment::RequestLogout(){
    de_logout_requested = true;
}
bool DesktopEnvironment::ConsumeLogoutRequest(){
    if(de_logout_requested){ de_logout_requested = false; return true; }
    return false;
}

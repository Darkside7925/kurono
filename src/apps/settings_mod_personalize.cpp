// appearance settings: light or dark mode, styles, size, accent, wallpaper, icon size,
// animations, lock screen and taskbar. every control persists through UIConfig and applies live.
#include "system_settings.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"
#if defined(KUI_BACKEND_WAYLAND)
#include <pthread.h>
#endif
#include "../system/ui_config.h"
#include "../ui/desktop.h"
#include "../ui/window_manager.h"
#include "../ui/style.h"
#include "../ui/live_wallpaper.h"
#include "../ui/livewp_proto.h"
#include "../drivers/outputs.h"
#include "../kui/kui.h"

using namespace SettingsUI;

static const uint32_t kAccent[] = {
    0xFF0A84FF, 0xFF5E5CE6, 0xFFBF5AF2, 0xFFFF375F, 0xFFFF453A,
    0xFFFF9F0A, 0xFFFFCC00, 0xFF30D158, 0xFF8E8E93,
};
static const int kAccentCount = 9;

static const uint32_t kBars[] = { 0xFF0C0C14, 0xFF14141E, 0xFF1A1A28, 0xFF0A0E18, 0xFF181020 };
static const int kBarsCount = 5;

// wallpaper choices: 0, 1 = embedded pictures, 2.. = solid colours
static const uint32_t kWallColors[] = { 0xFF0B0F1A, 0xFF1B2A4A, 0xFF2D3142, 0xFF3B1F4A, 0xFF16372B, 0xFF1C1C1E };
static const char* kWallNames[] = { "Mist", "Peaks", "Midnight", "Ocean", "Slate", "Plum", "Pine", "Graphite" };
static const int kWallCount = 8;

static const char* kThemeNames[] = { "Light", "Dark" };
// the looks on offer: data copies of src/assets/themes, ring-3 settings cannot
// call the kernel loader. bar: 0 strip, 1 islands, 2 words, 3 bottom. dock: 0 along
// the bottom, 1 left rail, 2 right.
struct LookCard { const char* id; const char* name; bool dark; uint32_t bg, panel, accent, ink; uint8_t r, bar, dock; };
static const LookCard kLooks[] = {
    { "kurono",      "Kurono",      true,  0xFF18181B, 0xFF2A2A30, 0xFF0A84FF, 0xFFE8EAF2, 6, 0, 0 },
    { "ink",         "Ink & Mist",  true,  0xFF0B0F10, 0xFF161C1F, 0xFF4C8DFF, 0xFFE6E9E8, 7, 0, 0 },
    { "press",       "Press",       false, 0xFFF1E8D3, 0xFFFBF5E6, 0xFFBE3319, 0xFF23201C, 2, 0, 0 },
    { "still",       "Still",       false, 0xFFE3DED3, 0xFFFAF8F3, 0xFF23211C, 0xFF23211C, 9, 2, 0 },
    { "signal",      "Signal",      false, 0xFFF2EFE6, 0xFFFFFDF7, 0xFF0957C3, 0xFF15151A, 1, 0, 1 },
    { "sorbet",      "Sorbet",      false, 0xFFFFEDB2, 0xFFFFF9E9, 0xFFAD1C49, 0xFF3A2A33, 11, 1, 0 },
    { "observatory", "Observatory", true,  0xFF07172C, 0xFF0D2237, 0xFF72DFE3, 0xFFE8EEF2, 4, 3, 2 },
};
static const int kLookCount = 7;
static const char* kLookNames[] = { "Kurono", "Ink & Mist", "Press", "Still", "Signal", "Sorbet", "Observatory" };
static int s_look = 0;
static bool s_auto = false;
static const char* kStyles[] = { "Modern", "Classic" };
static const char* kIconSets[] = { "Colorful", "Minimal" };
static const char* kBarPos[] = { "Bottom", "Top" };

static int  s_theme = 1, s_style = 0, s_icons = 0, s_accent = 0, s_wall = 0;
static int  s_bar_h = 44, s_bar_pos = 0, s_bar_bg = -1;

// lock screen: kept as "lock.*" in ui.conf, which the lock screen applies over
// /etc/kurono/lockscreen.conf (the file has the rest: a picture, blur, dim).
static const char* kLockBg[] = { "Smoke", "Plain colour" };
static const char* kLockPos[] = { "Left", "Center", "Right" };
static const char* kLockClock[] = { "24-hour", "12-hour" };
static int  s_lock_bg = 0, s_lock_pos = 1, s_lock_clock = 0, s_lock_smoke = 100;
static bool s_lock_secs = false, s_lock_anim = true, s_lock_sig = true;
static bool lock_is(const char* key, const char* v){
    const char* x = UIConfig::Str(key, nullptr);
    if(!x || !v) return false;
    while(*x && *v){ char a = *x, b = *v; if(a >= 'A' && a <= 'Z') a += 32; if(a != b) return false; x++; v++; }
    return *x == *v;
}

// thumbnails of the embedded wallpapers. averaging a whole wallpaper takes 10 ms and more, so a few rows are made in
// each frame and the picture comes up when it is done
static int TH_W = 0, TH_H = 0;                       // the tile it is made for
static const int TH_MAX = 240 * 150;
static uint32_t s_thumb[2][TH_MAX];
static bool     s_thumb_ok[2];
static bool     s_thumb_bad[2];                      // no picture to make it from
static int      s_thumb_row[2];
static uint32_t s_thumb_ms[2];

static void build_thumb(int idx){
    int sw = 0, sh = 0;
    const uint8_t* src = Desktop::BuiltinWallpaperRGBA(idx, &sw, &sh);
    if(!src || sw <= 0 || sh <= 0){ s_thumb_bad[idx] = true; return; }
    // crop to the tile's aspect, then average each destination cell.
    int cw = sw, ch = sw * TH_H / TH_W;
    if(ch > sh){ ch = sh; cw = sh * TH_W / TH_H; }
    int ox = (sw - cw) / 2, oy = (sh - ch) / 2;
    const int upto = s_thumb_row[idx] + 6 < TH_H ? s_thumb_row[idx] + 6 : TH_H;
    for(int y = s_thumb_row[idx]; y < upto; y++){
        int y0 = oy + y * ch / TH_H, y1 = oy + (y + 1) * ch / TH_H; if(y1 <= y0) y1 = y0 + 1;
        for(int x = 0; x < TH_W; x++){
            int x0 = ox + x * cw / TH_W, x1 = ox + (x + 1) * cw / TH_W; if(x1 <= x0) x1 = x0 + 1;
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for(int yy = y0; yy < y1; yy += 2)
                for(int xx = x0; xx < x1; xx += 2){
                    const uint8_t* p = src + ((size_t)yy * sw + xx) * 4;
                    r += p[0]; g += p[1]; b += p[2]; n++;
                }
            if(!n) n = 1;
            s_thumb[idx][y * TH_W + x] = 0xFF000000u | ((r / n) << 16) | ((g / n) << 8) | (b / n);
        }
    }
    s_thumb_row[idx] = upto;
    if(upto >= TH_H){ s_thumb_ok[idx] = true; s_thumb_ms[idx] = Timer::GetRealMs(); }
}

#if defined(KUI_BACKEND_WAYLAND)
// in the program the wallpaper is a file of 2 MB: reading and averaging it is not work for the drawing thread
static int s_thumb_job = 0;
static void* thumb_thread(void*){
    for(int i = 0; i < 2; i++) while(!s_thumb_ok[i] && !s_thumb_bad[i]) build_thumb(i);
    __atomic_store_n(&s_thumb_job, 0, __ATOMIC_RELEASE);
    return nullptr;
}
static void thumbs_later(){
    if(__atomic_exchange_n(&s_thumb_job, 1, __ATOMIC_ACQ_REL)) return;
    pthread_t th;
    if(pthread_create(&th, nullptr, thumb_thread, nullptr) == 0) pthread_detach(th);
    else { thumb_thread(nullptr); }
}
#endif
static void paint_wall(int i, int x, int y, int w, int h){
    if(i < 2){
        if(s_thumb_bad[i]){ FillRound(x, y, w, h, 0, T().field); return; }
#if defined(KUI_BACKEND_WAYLAND)
        if(__atomic_load_n(&s_thumb_job, __ATOMIC_ACQUIRE)){   // being made
            FillRound(x, y, w, h, 0, T().field); Graphics::RequestFrameAt(Timer::GetRealMs() + 30u); return;
        }
#endif
        if((w != TH_W || h != TH_H) && w * h <= TH_MAX){ TH_W = w; TH_H = h; s_thumb_ok[0] = s_thumb_ok[1] = false; s_thumb_row[0] = s_thumb_row[1] = 0; }
#if defined(KUI_BACKEND_WAYLAND)
        if(!s_thumb_ok[i]) thumbs_later();
#else
        if(!s_thumb_ok[i]) build_thumb(i);
#endif
        if(!s_thumb_ok[i]) Graphics::MarkUIDirty();
        const uint32_t el = s_thumb_ok[i] ? Timer::GetRealMs() - s_thumb_ms[i] : 0;
        if(s_thumb_ok[i]) Image(s_thumb[i], TH_W, TH_H, x, y);
        if(el < 200){ FillRound(x, y, w, h, 0, T().field, 255 - (int)(el * 255 / 200)); Graphics::MarkUIDirty(); }
        return;
    }
    uint32_t c = kWallColors[(i - 2) % 6];
    FillRound(x, y, w, h, 0, c);
    FillRound(x, y, w, h / 2, 0, 0xFFFFFFFFu, 14);
}

static void paint_look(int i, int x, int y, int w, int h){
    const LookCard& k = kLooks[i];
    FillRound(x, y, w, h, 0, k.bg);
    if(k.bar == 0) FillRound(x, y, w, 8, 0, k.panel);
    else if(k.bar == 1){ FillRound(x + 4, y + 3, w / 4, 9, 4, k.panel); FillRound(x + w - 4 - w / 3, y + 3, w / 3, 9, 4, k.panel); }
    else if(k.bar == 3) FillRound(x, y + h - 8, w, 8, 0, k.panel);
    if(k.bar == 2) FillRound(x + 6, y + 4, w / 5, 4, 2, k.ink);
    int wx = x + (k.dock == 1 ? 26 : 16), ww = w - 42;
    FillRound(wx, y + 18, ww, h - 40, k.r, k.panel);
    FillRound(wx + 7, y + 24, ww / 3, 5, 2, k.ink);
    FillRound(wx + ww - 13, y + 23, 7, 7, 3, k.accent);
    FillRound(wx + 7, y + 36, ww / 2, 4, 2, k.accent);
    if(k.dock == 0) FillRound(x + w / 4, y + h - 16, w / 2, 11, k.r > 6 ? 5 : k.r, k.panel);
    else if(k.dock == 1) FillRound(x, y + 8, 14, h - 8, 0, k.panel);
    else FillRound(x + w - 15, y + h / 4, 11, h / 2, k.r > 6 ? 5 : k.r, k.panel);
}

static void paint_theme(int i, int x, int y, int w, int h){
    bool light = i == 0;
    uint32_t bg = light ? 0xFFF6F6F8 : 0xFF18181B, side = light ? 0xFFE6E6EB : 0xFF222227;
    uint32_t card = light ? 0xFFFFFFFF : 0xFF2A2A30, line = light ? 0xFFCFCFD6 : 0xFF45454E;
    FillRound(x, y, w, h, 0, bg);
    FillRound(x, y, w * 30 / 100, h, 0, side);
    FillRound(x + 8, y + 12, w * 30 / 100 - 16, 8, 4, Accent(), 210);
    for(int k = 0; k < 3; k++) FillRound(x + 8, y + 26 + k * 12, w * 30 / 100 - 22, 5, 2, line);
    int cx = x + w * 30 / 100 + 10, cw = w - (cx - x) - 10;
    FillRound(cx, y + 12, cw, 26, 5, card);
    FillRound(cx, y + 44, cw, 26, 5, card);
    FillRound(cx + 6, y + 21, cw / 2, 6, 3, line);
    FillRound(cx + 6, y + 53, cw / 3, 6, 3, line);
    FillRound(cx + cw - 22, y + 19, 16, 10, 5, Accent());
    FillRound(cx + cw - 22, y + 51, 16, 10, 5, line);
}

// live wallpaper
// the daemon writes the catalog (KWP_CATALOG, with first-frame thumbnails) when
// asked; the page asks on show and re-reads the file until it changes. tile 0
// is "Static". picking a tile sets the source of the chosen screen ("all
// screens" = output 0, the others mirror it).
struct LiveEnt { char src[KWP_PATH_MAX]; char title[48]; char info[72]; uint32_t* th; };
static const int kLiveMax = 512;
static LiveEnt* s_live = nullptr;
static int s_live_n = 0;
static const char* s_live_names[kLiveMax + 1] = { "Static" };
static int s_live_sel = 0, s_live_out = 0;
static uint32_t s_live_hash = 0;
static uint32_t s_live_until = 0, s_live_poll = 0;   // poll the catalog until this time (NowMs)
static int s_lw_fit = 0, s_lw_fps = 0, s_lw_bat = 1, s_lw_pow = 1, s_lw_cov = 2;
static bool s_lw_xfade = true;
static const char* kFit[] = { "Fill", "Fit", "Stretch", "Center" };
static const char* kFps[] = { "Its own", "60", "30", "24", "15" };
static const int   kFpsVal[] = { 0, 60, 30, 24, 15 };
static const char* kPol[] = { "Play", "Slow", "Stop" };
static const char* kOuts[] = { "All screens", "Screen 2", "Screen 3", "Screen 4" };

static void live_free(){
    if(!s_live) return;
    for(int i = 0; i < s_live_n; i++) if(s_live[i].th) kui::Free(s_live[i].th);
    kui::Free(s_live); s_live = nullptr; s_live_n = 0;
}
static int tsv_field(const char* line, int idx, char* out, int cap){
    int f = 0, n = 0;
    for(const char* p = line; *p && *p != '\n'; p++){
        if(*p == '\t'){ f++; continue; }
        if(f == idx && n < cap - 1) out[n++] = *p;
    }
    out[n] = 0;
    return n;
}
static int s_atoi(const char* s){ int v = 0; while(*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0'); return v; }
static bool s_same(const char* a, const char* b){ while(*a && *a == *b){ a++; b++; } return *a == *b; }

// re-read the catalog; true when it changed
static bool live_load(){
    static char buf[262144];
    int n = LiveWP::ReadFile(KWP_CATALOG, buf, (int)sizeof(buf) - 1);
    if(n < 0) n = 0;
    buf[n] = 0;
    uint32_t h = Hash(buf) ^ (uint32_t)n;
    if(h == s_live_hash && s_live) return false;
    s_live_hash = h;
    live_free();
    s_live = (LiveEnt*)kui::Alloc(sizeof(LiveEnt) * kLiveMax);
    if(!s_live) return false;
    for(const char* line = buf; *line && s_live_n < kLiveMax; ){
        LiveEnt& e = s_live[s_live_n];
        e.th = nullptr;
        char tp[96], tw[8], thh[8];
        if(tsv_field(line, 0, e.src, KWP_PATH_MAX) > 0){
            tsv_field(line, 2, e.title, sizeof(e.title));
            tsv_field(line, 6, e.info, sizeof(e.info));
            tsv_field(line, 3, tp, sizeof(tp));
            tsv_field(line, 4, tw, sizeof(tw));
            tsv_field(line, 5, thh, sizeof(thh));
            if(tp[0] && s_atoi(tw) == KWP_THUMB_W && s_atoi(thh) == KWP_THUMB_H){
                e.th = (uint32_t*)kui::Alloc(KWP_THUMB_W * KWP_THUMB_H * 4);
                if(e.th && LiveWP::ReadFile(tp, e.th, KWP_THUMB_W * KWP_THUMB_H * 4) != KWP_THUMB_W * KWP_THUMB_H * 4){
                    kui::Free(e.th); e.th = nullptr;
                }
            }
            s_live_n++;
        }
        while(*line && *line != '\n') line++;
        if(*line) line++;
    }
    return true;
}
static void live_sync_sel(){
    const char* cur = LiveWP::Source(s_live_out);
    s_live_sel = 0;
    for(int i = 0; i < s_live_n; i++) if(cur[0] && s_same(s_live[i].src, cur)) s_live_sel = i + 1;
    s_live_names[0] = "Static";
    for(int i = 0; i < s_live_n; i++) s_live_names[i + 1] = s_live[i].title;
}
static void paint_live(int i, int x, int y, int w, int h){
    if(i == 0 || !s_live || i > s_live_n || !s_live[i - 1].th){
        FillRound(x, y, w, h, 0, 0xFF1C1C22);
        const char* t = i == 0 ? "Static" : "No preview";
        Text(x + w / 2 - TextWidth(13.0f, t) / 2, y + h / 2 - 8, 13.0f, t, 0xFF9A9AA4);
        return;
    }
    Image(s_live[i - 1].th, KWP_THUMB_W, KWP_THUMB_H, x + (w - KWP_THUMB_W) / 2, y + (h - KWP_THUMB_H) / 2);
}
// the catalog scan starts kwallpaperd and reads every clip (120 on the laptop,
// 3 s). it runs when the live wallpaper section comes on screen and no scan ran
// this boot; Refresh scans again. kurono.livewp.lazyscan=0 scans on page open.
static bool s_live_asked = false;
static void live_on_show(){
    s_live_asked = false;
    if(!LiveWP::LazyScan()){ LiveWP::RequestScan(); s_live_until = kui::NowMs() + 8000u; }
    live_load();
    s_lw_fit = LiveWP::Option(LiveWP::OPT_FIT);
    int f = LiveWP::Option(LiveWP::OPT_FPS);
    s_lw_fps = 0;
    for(int i = 0; i < 5; i++) if(kFpsVal[i] == f) s_lw_fps = i;
    s_lw_bat = LiveWP::Option(LiveWP::OPT_BATTERY);
    s_lw_pow = LiveWP::Option(LiveWP::OPT_POWER);
    s_lw_cov = LiveWP::Option(LiveWP::OPT_COVERED);
    s_lw_xfade = LiveWP::Option(LiveWP::OPT_XFADE_MS) > 0;
    if(s_live_out < 0 || s_live_out > 3) s_live_out = 0;
    live_sync_sel();
}

static void live_build(){
    Group("Moving wallpaper", "Clips from Videos/Wallpapers. They rest behind full screen windows.");
    if(!LiveWP::Enabled()){
        Info("State", "Off, by the boot option kurono.wallpaper.anim=0");
        EndGroup();
        return;
    }
    uint32_t now = kui::NowMs();
    if(!s_live_asked && LiveWP::LazyScan() && OnScreen()){
        s_live_asked = true;
        if(!LiveWP::ScanDone()){ LiveWP::RequestScan(); s_live_until = now + 8000u; }
    }
    // keep redrawing (and polling) until the daemon has written the catalog
    bool waiting = (int32_t)(s_live_until - now) > 0;
    if(waiting){
        if(now - s_live_poll >= 250u){ s_live_poll = now; if(live_load()) live_sync_sel(); }
        Spring(0x4C495645u, (float)(now & 1), 0);
    }
    int nout = Outputs::Multi() ? Outputs::Total() : 1;
    if(nout > 1){
        int no = nout > 4 ? 4 : nout;
        if(Segmented("Screen", kOuts, no, &s_live_out)) live_sync_sel();
    }
    if(Tiles(s_live_names, s_live_n + 1, &s_live_sel, KWP_THUMB_W, KWP_THUMB_H, paint_live) && s_live_sel >= 0){
        const char* src = (s_live_sel == 0 || !s_live) ? "" : s_live[s_live_sel - 1].src;
        LiveWP::SetSource(s_live_out, src);
        if(s_live_out == 0) for(int o = 1; o < 4; o++) if(LiveWP::Source(o)[0]) LiveWP::SetSource(o, "");
    }
    if(s_live && s_live_sel > 0 && s_live_sel <= s_live_n){
        Info(s_live[s_live_sel - 1].title, s_live[s_live_sel - 1].info,
             LiveWP::Failed(s_live_out) ? "Cannot be played (see the kernel log)" : nullptr);
    }
    if(!s_live_n) Info("Clips", waiting ? "Looking" : "None yet");
    if(s_live_sel > 0){
    if(Segmented("Picture", kFit, 4, &s_lw_fit)) LiveWP::SetOption(LiveWP::OPT_FIT, s_lw_fit);
    if(Segmented("Pictures per second", kFps, 5, &s_lw_fps)) LiveWP::SetOption(LiveWP::OPT_FPS, kFpsVal[s_lw_fps]);
    if(Segmented("On battery", kPol, 3, &s_lw_bat)) LiveWP::SetOption(LiveWP::OPT_BATTERY, s_lw_bat);
    if(Segmented("While saving power", kPol, 3, &s_lw_pow)) LiveWP::SetOption(LiveWP::OPT_POWER, s_lw_pow);
    if(Segmented("Behind a full-screen window", kPol, 3, &s_lw_cov)) LiveWP::SetOption(LiveWP::OPT_COVERED, s_lw_cov);
    if(Toggle("Blend into the next one", &s_lw_xfade)) LiveWP::SetOption(LiveWP::OPT_XFADE_MS, s_lw_xfade ? 450 : 0);
    }
    if(Button("New clips", "Look again")){ LiveWP::RequestScan(); s_live_until = kui::NowMs() + 8000u; }
    EndGroup();
}

static void apply_live(){
    Taskbar::ReloadFromConfig();
    Desktop::ReloadFromConfig();
    WindowManager::ReloadFromConfig();
    Graphics::MarkUIDirty();
}

#if defined(KUI_BACKEND_WAYLAND)
namespace SettingsBridge { const char* InfoStr(const char* key, const char* fb); }   // kui_r3_settings.cpp
#endif
static void personalize_on_show(){
    const char* ap = UIConfig::Str("ui.appearance", "dark");
    s_theme = (ap && (ap[0] == 'l' || ap[0] == 'L')) ? 0 : 1;
    s_auto = ap && (ap[0] == 'a' || ap[0] == 'A');
    const char* look = UIConfig::Str("ui.theme", "kurono");
#if defined(KUI_BACKEND_WAYLAND)
    look = SettingsBridge::InfoStr("theme.id", look);   // the one that is on, a boot option may have picked it
#endif
    s_look = 0;
    for(int i = 1; i < kLookCount; i++) if(s_same(look, kLooks[i].id)) s_look = i;
    s_style = UIStyle::Modern() ? 0 : 1;
    s_icons = UIStyle::MinimalIcons() ? 1 : 0;
    uint32_t acc = UIConfig::Color("theme.accent", 0xFF0A84FF) | 0xFF000000u;
    s_accent = -1;
    for(int i = 0; i < kAccentCount; i++) if(kAccent[i] == acc) s_accent = i;
    int wi = UIConfig::Int("desktop.wallpaper_index", 0);
    if(wi == 2){
        uint32_t c = UIConfig::Color("desktop.bg", 0) | 0xFF000000u;
        s_wall = -1;
        for(int i = 0; i < 6; i++) if(kWallColors[i] == c) s_wall = 2 + i;
    } else s_wall = wi == 1 ? 1 : 0;
    const char* pos = UIConfig::Str("taskbar.position", "bottom");
    s_bar_pos = (pos && (pos[0] == 't' || pos[0] == 'T')) ? 1 : 0;
    s_bar_h = UIConfig::Int("taskbar.height", 44);
    if(s_bar_h < 32) s_bar_h = 32;
    if(s_bar_h > 72) s_bar_h = 72;
    uint32_t bb = UIConfig::Color("taskbar.bg", 0xFF0C0C14) | 0xFF000000u;
    s_bar_bg = -1;
    for(int i = 0; i < kBarsCount; i++) if(kBars[i] == bb) s_bar_bg = i;
    s_lock_bg = lock_is("lock.background", "color") ? 1 : 0;
    s_lock_pos = lock_is("lock.login.position", "left") ? 0 : (lock_is("lock.login.position", "right") ? 2 : 1);
    s_lock_clock = lock_is("lock.clock.format", "12h") ? 1 : 0;
    s_lock_secs = lock_is("lock.clock.seconds", "1");
    s_lock_anim = !lock_is("lock.animations", "0");
    s_lock_sig = !lock_is("lock.signature", "0");
    s_lock_smoke = UIConfig::Int("lock.smoke.speed", 100);
    if(s_lock_smoke < 0) s_lock_smoke = 0;
    if(s_lock_smoke > 400) s_lock_smoke = 400;
    live_on_show();
}

static void personalize_build(){
    char buf[32];

    if(s_style == 0){
        Group(nullptr);
        if(Tiles(kLookNames, kLookCount, &s_look, 164, 104, paint_look) && s_look >= 0){
            const LookCard& k = kLooks[s_look];
            // a theme is first shown in the mode it was drawn for
            if(s_look > 0 && !s_auto){
                s_theme = k.dark ? 1 : 0;
                UIConfig::Set("ui.appearance", k.dark ? "dark" : "light", true);
            }
            UIConfig::SetInt("theme.accent_custom", 0, true);
            UIConfig::Set("ui.theme", k.id, true);
            UIConfig::Save();
            Graphics::MarkUIDirty();
        }
        EndGroup();
    }

    Group("Light or dark");
    if(Tiles(kThemeNames, 2, &s_theme, 150, 92, paint_theme)){
        s_auto = false;
        UIConfig::Set("ui.appearance", s_theme == 0 ? "light" : "dark", true);
        UIConfig::Save();
        Graphics::MarkUIDirty();
    }
    if(s_look > 0 && Toggle("Light by day, dark by night", &s_auto, "From 07:00 and 19:00")){
        UIConfig::Set("ui.appearance", s_auto ? "auto" : (s_theme == 0 ? "light" : "dark"), true);
        UIConfig::Save();
        Graphics::MarkUIDirty();
    }
    if(Segmented("Windows and dock", kStyles, 2, &s_style)){
        UIStyle::Set(s_style == 0);
        DesktopEnvironment::ReloadFromConfig();
    }
    if(s_style == 0 && Segmented("Icons", kIconSets, 2, &s_icons)){
        UIStyle::SetMinimalIcons(s_icons == 1);
        DesktopEnvironment::ReloadFromConfig();
    }
    EndGroup();

    Group("Colour", "For what is chosen or switched on.");
    if(Swatches("Colour", kAccent, kAccentCount, &s_accent) && s_accent >= 0){
        uint32_t a = kAccent[s_accent];
        uint32_t dim = 0xFF000000u | ((((a >> 16) & 0xFF) * 7 / 8) << 16) | ((((a >> 8) & 0xFF) * 7 / 8) << 8) | ((a & 0xFF) * 7 / 8);
        UIConfig::SetColor("theme.accent", a, true);
        UIConfig::SetInt("theme.accent_custom", 1, false);
        UIConfig::SetColor("taskbar.start_btn_bg", a, false);
        UIConfig::SetColor("taskbar.start_btn_hover", dim, false);
        UIConfig::Save();
        apply_live();
    }
    EndGroup();

    Group("Wallpaper");
    if(Tiles(kWallNames, kWallCount, &s_wall, 118, 74, paint_wall) && s_wall >= 0){
        if(s_wall < 2){
            UIConfig::SetInt("desktop.wallpaper_index", s_wall, true);
            UIConfig::Save();
            Desktop::ApplyBuiltinWallpaper(s_wall);
        } else {
            uint32_t c = kWallColors[s_wall - 2];
            UIConfig::SetInt("desktop.wallpaper_index", 2, true);
            UIConfig::SetColor("desktop.bg", c, true);
            UIConfig::Save();
            Desktop::SetWallpaper(c);
        }
#if !defined(KUI_BACKEND_WAYLAND)
        Desktop::WallpaperPicked();   // ring 3: the settings service does it
#endif
        apply_live();
    }
    EndGroup();

    live_build();

    Group("Lock screen");
    if(Segmented("Behind the clock", kLockBg, 2, &s_lock_bg)){
        UIConfig::Set("lock.background", s_lock_bg ? "color" : "smoke", true);
        UIConfig::Save();
    }
    if(s_lock_bg == 0){
        const char* sp = s_lock_smoke == 0 ? "Still" : (s_lock_smoke < 70 ? "Slow" : (s_lock_smoke <= 150 ? "Normal" : "Fast"));
        if(Slider("The smoke drifts", &s_lock_smoke, 0, 400, 10, sp)){
            UIConfig::SetInt("lock.smoke.speed", s_lock_smoke, true);
            if(Committed()) UIConfig::Save();
        }
    }
    if(Segmented("Sign in on the", kLockPos, 3, &s_lock_pos)){
        UIConfig::Set("lock.login.position", s_lock_pos == 0 ? "left" : (s_lock_pos == 2 ? "right" : "center"), true);
        UIConfig::Save();
    }
    if(Segmented("Clock", kLockClock, 2, &s_lock_clock)){
        UIConfig::Set("lock.clock.format", s_lock_clock ? "12h" : "24h", true);
        UIConfig::Save();
    }
    if(Toggle("Seconds", &s_lock_secs)){
        UIConfig::Set("lock.clock.seconds", s_lock_secs ? "1" : "0", true);
        UIConfig::Save();
    }
    if(Toggle("Motion", &s_lock_anim)){
        UIConfig::Set("lock.animations", s_lock_anim ? "1" : "0", true);
        UIConfig::Save();
    }
    if(Toggle("\"Kurono, a product of Amanaric\"", &s_lock_sig)){
        UIConfig::Set("lock.signature", s_lock_sig ? "1" : "0", true);
        UIConfig::Save();
    }
    EndGroup();

    // the classic style has a taskbar; the modern style uses the menu bar + dock
    if(s_style == 1){
        Group("Taskbar");
        if(Segmented("Position", kBarPos, 2, &s_bar_pos)){
            UIConfig::Set("taskbar.position", s_bar_pos ? "top" : "bottom", true);
            UIConfig::Save();
            apply_live();
        }
        IntToStr(s_bar_h, buf, 32); StrApp(buf, " px", 32);
        if(Slider("Height", &s_bar_h, 32, 72, 2, buf)){
            UIConfig::SetInt("taskbar.height", s_bar_h, true);
            if(Committed()) UIConfig::Save();
            apply_live();
        }
        if(Swatches("Background", kBars, kBarsCount, &s_bar_bg) && s_bar_bg >= 0){
            UIConfig::SetColor("taskbar.bg", kBars[s_bar_bg], true);
            UIConfig::Save();
            apply_live();
        }
        EndGroup();
    }
}

extern const SettingsModule g_personalize_module = {
    "personalize", "Appearance", "", personalize_on_show, nullptr, nullptr, nullptr, personalize_build
};
// end of file.

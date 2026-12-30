//  kurono os - settings module: touchpad
//  the pad at the top is for trying: what the fingers do on the real one shows on it (the pointer's path, taps, the
//  scroll). the settings below it are read by the touchpad code within a tenth of a second (input.* in ui.conf).
#include <string.h>
#include "system_settings.h"
#include "settings_kit.h"
#include "../kui/kui.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"
#include "../system/ui_config.h"
#include "settings_drivers.h"   // Restart the touchpad driver

using namespace SettingsUI;
using SKit::C;

static void put(const char* key, int v){ UIConfig::SetInt(key, v, true); UIConfig::Save(); }

//  the pad to try
struct Dot { int x, y; uint32_t t; };
static Dot   s_trail[48];
static int   s_head = 0;
static Dot   s_tap[6];                 // rings
static int   s_taps = 0, s_count = 0;
static float s_paper = 0;              // how far the ruled lines on the pad were scrolled
static uint32_t s_scrolled = 0;
static int   s_lx = -1, s_ly = -1;

bool SettingsTouchpadScroll(float notches){          // the shell asks: is the pointer over the trial pad?
    s_paper += notches * 40.0f;
    s_scrolled = C.now;
    Graphics::MarkUIDirty();
    return true;
}
static Rect s_pad;
bool SettingsTouchpadOver(int x, int y){ return s_pad.w && x >= s_pad.x && x < s_pad.x + s_pad.w && y >= s_pad.y && y < s_pad.y + s_pad.h; }

static void try_pad(){
    Rect r = Wide(236);
    const int w = r.w < 460 ? r.w : 400, h = 222, x = r.x + (r.w - w) / 2, y = r.y + 4;
    Act a = Zone("pad", x, y, r.w ? w : 0, h, false);
    if(a.press || (a.click && !a.key)){
        Dot& d = s_tap[s_taps++ % 6]; d.x = a.mx - x; d.y = a.my - y; d.t = C.now;
        if(a.click) s_count++;
    }
    s_pad = Drawing() ? (r.w ? Rect{ x, y - C.dy, w, h } : Rect{ 0, 0, 0, 0 }) : s_pad;
    if(!Drawing() || !r.w) return;
    const Theme& t = T();
    const int style = SKit::L().ctl, R = style == 1 ? 4 : 18;
    const uint32_t body = Mix(t.bg, t.text, t.dark ? 18 : 12), edge = style == 1 || style == 3 || style == 4 ? t.text : Mix(t.bg, t.text, 70);
    if(style == 1) FillRound(x + 6, y + 6, w, h, R, t.text);
    FillRound(x, y, w, h, R, edge);
    FillRound(x + 2, y + 2, w - 4, h - 4, R - 2, body);
    const int mx = C.mx - x, my = C.my - y;
    if(a.hover && (mx != s_lx || my != s_ly)){ Dot& d = s_trail[s_head++ % 48]; d.x = mx; d.y = my; d.t = C.now; s_lx = mx; s_ly = my; }
    SKit::PushClip(x + 2, y + 2, w - 4, h - 4);
    // ruled lines that follow the scroll, only while there is one
    const float vis = Spring(0x70AD0001u, s_scrolled && C.now - s_scrolled < 900u ? 1.0f : 0.0f, 0);
    if(s_scrolled && C.now - s_scrolled < 950u) Graphics::RequestFrameAt(s_scrolled + 960u);
    if(vis > 0.01f){
        const float p = Spring(0x70AD0002u, s_paper, 0);
        int off = (int)p % 24; if(off < 0) off += 24;
        for(int i = -1; i < h / 24 + 1; i++) FillRound(x + 24, y + off + i * 24, w - 48, 2, 1, t.accent, (int)(vis * 130.0f));
    }
    bool live = false;
    for(int i = 0; i < 48; i++){
        const Dot& d = s_trail[(s_head + i) % 48];
        const uint32_t age = C.now - d.t;
        if(!d.t || age > 700u) continue;
        const float k = 1.0f - (float)age / 700.0f;
        Disc((float)(x + d.x), (float)(y + d.y), 3.0f + 7.0f * k, t.accent, (int)(k * k * 150.0f));
        live = true;
    }
    for(const Dot& d : s_tap){
        const uint32_t age = C.now - d.t;
        if(!d.t || age > 600u) continue;
        const float k = (float)age / 600.0f, q = 1.0f - (1.0f - k) * (1.0f - k);
        const int rr = 8 + (int)(q * 30.0f);
        StrokeRound(x + d.x - rr, y + d.y - rr, rr * 2, rr * 2, rr, t.text, (int)((1.0f - k) * 255.0f));
        StrokeRound(x + d.x - rr + 1, y + d.y - rr + 1, rr * 2 - 2, rr * 2 - 2, rr - 1, t.text, (int)((1.0f - k) * 255.0f));
        live = true;
    }
    if(!live && vis < 0.02f){
        const char* m = "Try it here";
        C.under = body;
        Text(x + (w - TextWidth(14.0f, m)) / 2, y + h / 2 - 9, 14.0f, m, t.text2);
        C.under = t.bg;
    }
    SKit::PopClip();
    if(live) C.animating = true;
}

static bool key_toggle(const char* label, const char* key, bool def, const char* sub = nullptr){
    bool v = UIConfig::Bool(key, def);
    if(!Toggle(label, &v, sub)) return v;
    put(key, v ? 1 : 0);
    return v;
}
// sent while it moves too: the pad under the finger is the preview
static void key_slider(const char* label, const char* key, int lo, int hi, int step, int def, const char* text){
    static const char* held = nullptr; static int hv = 0;
    int v = held == key ? hv : UIConfig::Int(key, def);
    if(Slider(label, &v, lo, hi, step, text)){ held = Committed() ? nullptr : key; hv = v; put(key, v); }
}
static const char* speed_word(int v){ return v < -60 ? "Slowest" : v < -15 ? "Slower" : v <= 15 ? "Normal" : v <= 60 ? "Faster" : "Fastest"; }

static void touchpad_build(){
    if(!UIConfig::Bool("input.touchpad_driver", true)){
        Group("Touchpad");
        bool on = false;
        if(Toggle("Use the touchpad", &on)) put("input.touchpad_driver", 1);
        Info("State", "Off");
        EndGroup();
        return;
    }
    try_pad();

    Group("Pointer");
    {
        int sp = UIConfig::Int("input.pointer_speed", 0);
        key_slider("Speed", "input.pointer_speed", -100, 100, 5, 0, speed_word(sp));
        static const char* const p[2] = { "Quick strokes go further", "Always the same" };
        const char* cur = UIConfig::Str("input.accel_profile", "adaptive");
        int sel = cur[0] == 'f' ? 1 : 0;
        if(Dropdown("Acceleration", p, 2, &sel)){ UIConfig::Set("input.accel_profile", sel ? "flat" : "adaptive", true); UIConfig::Save(); }
    }
    EndGroup();

    Group("Click", "One finger clicks, two fingers open the menu, three are the middle button.");
    if(key_toggle("Tap to click", "input.tap_click", true)){
        if(key_toggle("Tap, then drag", "input.tap_drag", true))
            key_toggle("Keep hold until the next tap", "input.drag_lock", false);
        char b[16]; IntToStr(UIConfig::Int("input.tap_timeout_ms", 180), b, 16); StrApp(b, " ms", 16);
        key_slider("Longest tap", "input.tap_timeout_ms", 100, 400, 10, 180, b);
        key_toggle("Ignore taps right after typing", "input.tap_guard", true);
    }
    {
        static const char* const m[3] = { "Two fingers", "Two fingers or the corner", "Areas along the bottom" };
        static const char* const id[3] = { "fingers", "corner", "areas" };
        const char* cur = UIConfig::Str("input.click_method", "fingers");
        int sel = cur[0] == 'c' ? 1 : (cur[0] == 'a' ? 2 : 0);
        if(Dropdown("Right click when pressed", m, 3, &sel)){ UIConfig::Set("input.click_method", id[sel], true); UIConfig::Save(); }
    }
    EndGroup();

    Group("Scroll", "With two fingers.");
    {
        static const char* const d[2] = { "Down moves down", "Content follows" };
        int sel = UIConfig::Bool("input.natural_scroll", false) ? 1 : 0;
        if(Segmented("Direction", d, 2, &sel)) put("input.natural_scroll", sel);
        char b[12]; IntToStr(UIConfig::Int("input.scroll_speed", 100), b, 12); StrApp(b, "%", 12);
        key_slider("Speed", "input.scroll_speed", 25, 300, 5, 100, b);
        key_toggle("Keep rolling after a flick", "input.kinetic_scroll", true);
        key_toggle("Stay on one axis", "input.scroll_lock", true);
    }
    EndGroup();

    Group("Gestures", "Three or four fingers.");
    if(key_toggle("Swipe between workspaces", "input.gestures", true)){
        Info("Left or right", "The next workspace");
        Info("Up", "All workspaces");
        Info("Down", "Back to the desktop");
    }
    key_toggle("Pinch and hold in apps", "input.app_gestures", true);
    EndGroup();

    Group("Mistakes", "What must not count as a touch.");
    key_toggle("Off while typing", "input.disable_while_typing", true);
    {
        char b[12];
        int e = UIConfig::Int("input.palm_edge_mm", 8);
        if(e <= 0) StrCpy(b, "Off", 12); else { IntToStr(e, b, 12); StrApp(b, " mm", 12); }
        key_slider("Edge strips", "input.palm_edge_mm", 0, 20, 1, 8, b);
        IntToStr(UIConfig::Int("input.palm_size_mm", 20), b, 12); StrApp(b, " mm", 12);
        key_slider("Palm from", "input.palm_size_mm", 8, 60, 1, 20, b);
        int j = UIConfig::Int("input.jitter_filter", 10);
        key_slider("Steady hand", "input.jitter_filter", 0, 50, 5, 10, j <= 0 ? "Off" : j <= 10 ? "Light" : j <= 25 ? "Medium" : "Strong");
    }
    key_toggle("Off while a mouse is plugged in", "input.pad_off_with_mouse", false);
    EndGroup();

    Group("Driver");
    bool on = true;
    if(Toggle("Use the touchpad", &on, "Off and on starts the driver again")) put("input.touchpad_driver", 0);
    for(int i = 0; i < SettingsDrivers::Count(); i++){
        char pl[24], fam[24], dev[48], stt[24], rsn[128], sub[200];
        if(!SettingsDrivers::Info(i, pl, sizeof(pl), fam, sizeof(fam), dev, sizeof(dev),
                                  stt, sizeof(stt), rsn, sizeof(rsn), nullptr)) continue;
        if(strcmp(fam, "i2chid") != 0) continue;
        StrCpy(sub, stt, sizeof(sub));
        if(rsn[0]){ StrApp(sub, ": ", sizeof(sub)); StrApp(sub, rsn, sizeof(sub)); }
        if(Button("Touchpad driver", "Restart", BTN_SECONDARY, sub)) SettingsDrivers::Restart("i2chid");
        break;
    }
    EndGroup();
}

extern const SettingsModule g_touchpad_module = {
    "touchpad", "Touchpad", "", nullptr, nullptr, nullptr, nullptr, touchpad_build
};
// end of file.

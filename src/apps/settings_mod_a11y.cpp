//  kurono os - settings module: accessibility
//  high contrast, reduce motion (also calms this app), colour filters, the
//  window switch sound (no screen reader yet), and the keyboard assists. every
//  control persists through UIConfig and is applied live; the boot path re-reads
//  the same keys in kurono_kernel.cpp.
#include "system_settings.h"
#include "../drivers/graphics.h"
#include "../drivers/keyboard.h"
#include "../ui/ui_elements.h"
#include "../ui/window_manager.h"
#include "../ui/desktop.h"
#include "../ui/magnifier.h"   // the screen magnifier section
#include "../drivers/timer.h"
#include "../system/ui_config.h"

using namespace SettingsUI;

static bool s_contrast = false, s_motion = false, s_reader = false;
static bool s_sticky = false, s_slow = false, s_bounce = false;
static int  s_filter = 0;
static const char* kFilters[] = { "None", "Red-green (protanopia)", "Red-green (deuteranopia)", "Blue-yellow (tritanopia)", "Grayscale" };

static void a11y_on_show(){
    s_contrast = UIConfig::Int("a11y.high_contrast", 0) != 0;
    s_motion   = UIConfig::Int("compositor.reduced_motion", 0) != 0;
    s_sticky   = UIConfig::Int("a11y.sticky_keys", 0) != 0;
    s_slow     = UIConfig::Int("a11y.slow_keys", 0) != 0;
    s_bounce   = UIConfig::Int("a11y.bounce_keys", 0) != 0;
    s_reader   = UIConfig::Int("a11y.screen_reader", 0) != 0;
    s_filter   = UIConfig::Int("a11y.color_filter", 0);
    if(s_filter < 0 || s_filter > 4) s_filter = 0;
}

static void persist_apply(){
    UIConfig::SetInt("a11y.high_contrast",        s_contrast ? 1 : 0, true);
    UIConfig::SetInt("compositor.reduced_motion", s_motion   ? 1 : 0, true);
    UIConfig::SetInt("a11y.sticky_keys",          s_sticky   ? 1 : 0, true);
    UIConfig::SetInt("a11y.slow_keys",            s_slow     ? 1 : 0, true);
    UIConfig::SetInt("a11y.bounce_keys",          s_bounce   ? 1 : 0, true);
    UIConfig::SetInt("a11y.screen_reader",        s_reader   ? 1 : 0, true);
    UIConfig::SetInt("a11y.color_filter",         s_filter,           true);
    UIConfig::Save();
    Graphics::SetColorFilter(s_filter);
    Graphics::SetHighContrast(s_contrast);
    Widget::high_contrast_mode = s_contrast;
    Keyboard::SetStickyKeys(s_sticky);
    Keyboard::SetSlowKeys(s_slow ? 250 : 0);
    Keyboard::SetBounceKeys(s_bounce ? 200 : 0);
    Keyboard::SetScreenReader(s_reader);
    WindowManager::ReloadFromConfig();
    Desktop::ReloadFromConfig();
    Taskbar::ReloadFromConfig();
    Graphics::MarkUIDirty();
}

// magnifier: the live state is read from Magnifier:: at every build (the keys
// Super+Plus / Super+Minus change it behind this page); its setters persist and
// apply on their own, so none of this goes through persist_apply.
static const char* kMagView[]   = { "Full screen", "Lens" };
static const char* kMagFollow[] = { "With the pointer", "When it reaches the edge", "Pointer in the middle" };
static const char* kMagEdge[]   = { "Smooth", "Sharp pixels" };

static void mag_zoom_text(int pct, char* out, int mx){
    out[0] = 0;
    IntToStr(pct / 100, out, mx);
    int f = pct % 100;
    if(f){
        char d[4];
        d[0] = '.'; d[1] = (char)('0' + f / 10);
        if(f % 10){ d[2] = (char)('0' + f % 10); d[3] = 0; } else d[2] = 0;
        StrApp(out, d, mx);
    }
    StrApp(out, "x", mx);
}

// ring 3 sends the change to the service and reads it back a frame or two later:
// for a moment after any change the page keeps its own values, so a slider being
// dragged does not jump back to the old one.
static bool s_mon = false, s_minv = false;
static int  s_mview = 0, s_mfollow = 0, s_mzoom = 200, s_mlens = 40, s_medge = 0;
static uint32_t s_mhold = 0;

static void mag_hold(){ s_mhold = Timer::GetRealMs() + 600u; }

static void mag_build(){
    // the page follows the keys and the menu bar: ask for a frame now and then
    uint32_t now = Timer::GetRealMs();
    Graphics::RequestFrameAt(now + 1000);
    if((int32_t)(now - s_mhold) >= 0){
        s_mon = Magnifier::IsOn();
        s_mview = Magnifier::Lens() ? 1 : 0;
        s_mfollow = Magnifier::Mode();
        if(s_mfollow < 0 || s_mfollow > 2) s_mfollow = 0;
        s_mzoom = Magnifier::ZoomPct();
        s_mlens = Magnifier::LensSizePct();
        s_medge = Magnifier::Smooth() ? 0 : 1;
        s_minv = Magnifier::Invert();
    }

    Group("Magnifier", "Super + Plus and Minus zoom, Super + Esc ends it.");
    if(Toggle("Magnifier", &s_mon)){ mag_hold(); Magnifier::SetOn(s_mon); }
    char zt[16]; mag_zoom_text(s_mzoom, zt, sizeof(zt));
    if(Slider("Zoom", &s_mzoom, 100, 1600, 25, zt)){ mag_hold(); Magnifier::SetZoomPct(s_mzoom); }
    if(Segmented("Shows", kMagView, 2, &s_mview)){ mag_hold(); Magnifier::SetLens(s_mview == 1); }
    if(s_mview == 0 && Dropdown("Moves", kMagFollow, 3, &s_mfollow)){ mag_hold(); Magnifier::SetMode(s_mfollow); }
    if(s_mview == 1){
        char lt[16]; lt[0] = 0; IntToStr(s_mlens, lt, sizeof(lt)); StrApp(lt, "%", sizeof(lt));
        if(Slider("Lens size", &s_mlens, 20, 90, 5, lt)){ mag_hold(); Magnifier::SetLensSizePct(s_mlens); }
    }
    if(Segmented("Edges", kMagEdge, 2, &s_medge)){ mag_hold(); Magnifier::SetSmooth(s_medge == 0); }
    if(Toggle("Reverse the colours in it", &s_minv)){ mag_hold(); Magnifier::SetInvert(s_minv); }
    if(s_mon && s_mzoom > 100 && !Magnifier::Active())
        Info("Not now", "It needs a scale of 100% and one screen", nullptr, T().warn);
    EndGroup();
}

static void a11y_build(){
    bool ch = false;
    Group("Seeing");
    ch |= Toggle("Stronger contrast", &s_contrast);
    ch |= Toggle("Less motion", &s_motion, "Windows, pages and themes change at once");
    ch |= Dropdown("Colours", kFilters, 5, &s_filter);
    EndGroup();
    mag_build();

    Group("Typing");
    ch |= Toggle("Shortcut keys one after the other", &s_sticky, "Sticky keys");
    ch |= Toggle("Only count keys held for a moment", &s_slow, "Slow keys, 250 ms");
    ch |= Toggle("Ignore a key hit twice by accident", &s_bounce, "Bounce keys, 200 ms");
    EndGroup();

    Group("Hearing about it", "Kurono has no screen reader yet.");
    ch |= Toggle("A short beep when another window comes to the front", &s_reader);
    EndGroup();

    if(ch) persist_apply();
}

extern const SettingsModule g_a11y_module = {
    "a11y", "Accessibility", "", a11y_on_show, nullptr, nullptr, nullptr, a11y_build
};
// end of file.

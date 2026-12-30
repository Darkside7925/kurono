//  kurono os - settings module: desktop
//  the workspaces in a row (add one, take the last away), what alt tab lists, and how windows and icons look and move.
//  the count, the scope and the slide are owned by ui/workspaces.cpp; ring 3 goes through the settings service.
#include "system_settings.h"
#include "settings_kit.h"
#include "../ui/workspaces.h"
#include "../ui/desktop.h"
#include "../ui/style.h"
#include "../ui/window_manager.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"
#include "../system/ui_config.h"

using namespace SettingsUI;

namespace {

int  s_count = 4;
uint32_t s_count_ms = 0;     // the table follows a moment later
int  s_scope = 0;        // 0 = this workspace, 1 = every workspace
bool s_ws_anim = true;
int  s_icon_size = 56, s_anim_ms = 180;
bool s_anim = true, s_shadow = true, s_shadow_drag = false;

void mt_on_show() {
    s_count = Workspaces::Count();
    s_scope = Workspaces::AltTabAll() ? 1 : 0;
    s_ws_anim = Workspaces::AnimationEnabled();
    s_icon_size = UIConfig::Int("desktop.icon_size", 56);
    if (s_icon_size < 32) s_icon_size = 32;
    if (s_icon_size > 96) s_icon_size = 96;
    s_anim = UIConfig::Bool("compositor.window_animations", true);
    s_anim_ms = UIConfig::Int("compositor.animation_speed_ms", 180);
    if (s_anim_ms < 60) s_anim_ms = 60;
    if (s_anim_ms > 400) s_anim_ms = 400;
    s_shadow = UIConfig::Bool("compositor.shadow_enabled", true);
    s_shadow_drag = UIConfig::Bool("compositor.shadow_during_drag", false);
}

void set_count(int n) { s_count = n; s_count_ms = SKit::C.now; Workspaces::SetCount(n); }

// a workspace per frame, the one you are on filled, a faint one at the end to add
void row_of_spaces() {
    if (SKit::C.now - s_count_ms > 1500u) s_count = Workspaces::Count();
    const int cells = s_count < 9 ? s_count + 1 : 9, gap = 14;
    int w = (SKit::C.col_w - (cells - 1) * gap) / cells;
    if (w > 164) w = 164;
    const int h = w * 10 / 16;
    Rect r = Wide(h + 34);
    const Theme& t = T();
    const bool ink = SKit::L().ctl == 1 || SKit::L().ctl == 3 || SKit::L().ctl == 4;
    const int R = ink ? 3 : 8, cur = Workspaces::Current();
    for (int i = 0; i < cells; i++) {
        const bool add = i == s_count;
        const int x = r.x + i * (w + gap), y = r.y + 4;
        PushId(i);
        Act a = Zone(add ? "add" : "space", x, y, r.w ? w : 0, h, add);
        const bool last = i == s_count - 1 && s_count > 1;
        Act del = Zone("remove", x + w - 26, y + 4, r.w && last ? 22 : 0, 22, last);
        PopId();
        if (del.click) set_count(s_count - 1);
        else if (a.click && add) set_count(s_count + 1);
        if (!Drawing() || !r.w) continue;
        float hv = Spring(a.id ^ 1u, a.hover || del.hover ? 1.0f : 0.0f, 0), on = Spring(0x5BACE000u + (uint32_t)i, i == cur ? 1.0f : 0.0f, 0);
        if (on > 1) on = 1;
        char n[3] = { (char)('1' + i), 0, 0 };
        if (add) {
            StrokeRound(x, y, w, h, R, t.text2, (int)(70 + hv * 185));
            Icon(SKit::IC_PLUS, x + w / 2 - 11, y + h / 2 - 11, 22, t.text2, (int)(130 + hv * 125));
            Ring(a, x, y, w, h, R);
            if (w > 90) { const char* s = "Add one"; Text(x + (w - TextWidth(12.5f, s)) / 2, y + h + 10, 12.5f, s, t.text2); }
            continue;
        }
        if (ink) FillRound(x, y, w, h, R, t.text);
        const int q = ink ? 2 : 0;
        const uint32_t base = Mix(t.bg, t.text, t.dark ? 24 : 16);
        FillRound(x + q, y + q, w - 2 * q, h - 2 * q, ink ? R - 1 : R, Mix(Mix(base, t.text, (int)(hv * 14)), t.accent, (int)(on * 255)));
        const float px = h > 60 ? 30.0f : 20.0f;
        const int face = SKit::L().title_face >= 3 ? SKit::L().title_face : 1;
        SKit::TextIn(x + (w - SKit::TextW(px, n, face)) / 2, y + (h - (int)(px * 1.25f)) / 2, px, n, Mix(t.text, t.on_accent, (int)(on * 255)), face);
        if (i == cur) { const char* s = "You are here"; if (w > 80) Text(x + (w - TextWidth(12.5f, s)) / 2, y + h + 10, 12.5f, s, t.text); }
        if (last) {
            float d = Spring(del.id ^ 1u, del.hover || (del.focus && SKit::C.focus_visible) ? 1.0f : (a.hover ? 0.6f : 0.0f), 0);
            Icon(SKit::IC_CLEAR, x + w - 25, y + 5, 18, Mix(t.text, t.on_accent, (int)(on * 255)), (int)((d > 1 ? 1 : d) * 230));
            Ring(del, x + w - 26, y + 4, 20, 20, 10);
        }
    }
}

void apply_live() {
    Taskbar::ReloadFromConfig();
    Desktop::ReloadFromConfig();
    WindowManager::ReloadFromConfig();
    Graphics::MarkUIDirty();
}
void put(const char* key, bool v) { UIConfig::SetInt(key, v ? 1 : 0, true); UIConfig::Save(); }

void mt_build() {
    // "you are here" follows Super+Ctrl+arrows while the page is open
    Graphics::RequestFrameAt(Timer::GetRealMs() + 1000);
    row_of_spaces();

    Group("Workspaces");
    if (Toggle("Slide from one to the next", &s_ws_anim)) Workspaces::SetAnimationEnabled(s_ws_anim);
    static const char* const scope_items[] = { "This workspace", "All" };
    if (Segmented("Alt Tab shows windows of", scope_items, 2, &s_scope)) Workspaces::SetAltTabAll(s_scope == 1);
    Info("See them all", "Super + Tab");
    Info("Next, previous", "Super + Ctrl + Right, Left");
    Info("Take the window along", "Super + Ctrl + Shift + Right, Left");
    EndGroup();

    Group("Windows");
    if (Toggle("Animations", &s_anim)) { put("compositor.window_animations", s_anim); apply_live(); }
    if (s_anim) {
        const char* sp = s_anim_ms < 140 ? "Fast" : (s_anim_ms <= 240 ? "Normal" : "Slow");
        if (Slider("Speed", &s_anim_ms, 60, 400, 10, sp)) {
            UIConfig::SetInt("compositor.animation_speed_ms", s_anim_ms, true);
            if (Committed()) UIConfig::Save();
            WindowManager::ReloadFromConfig();
        }
    }
    if (Toggle("Shadows", &s_shadow)) { put("compositor.shadow_enabled", s_shadow); apply_live(); }
    if (s_shadow && Toggle("Shadows while a window is moved", &s_shadow_drag)) { put("compositor.shadow_during_drag", s_shadow_drag); apply_live(); }
    EndGroup();

    Group("Icons");
    char buf[16]; IntToStr(s_icon_size, buf, 16);
    if (Slider("Size", &s_icon_size, 32, 96, 4, buf)) {
        UIConfig::SetInt("desktop.icon_size", s_icon_size, true);
        if (Committed()) UIConfig::Save();
        Desktop::ReloadFromConfig();
        Graphics::MarkUIDirty();
    }
    EndGroup();
}

}  // namespace

extern const SettingsModule g_multitasking_module = {
    "multitasking", "Desktop", "", mt_on_show, nullptr, nullptr, nullptr, mt_build
};
// end of file.

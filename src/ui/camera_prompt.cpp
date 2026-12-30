// see camera_prompt.h. the questions live in linux/privacy.*.
#include "camera_prompt.h"
#include "../linux/video_dev.h"
#include "../linux/mic_privacy.h"
#include "../linux/privacy.h"
#include "../drivers/graphics.h"
#include "../drivers/keyboard.h"
#include "../drivers/timer.h"
#include "modern_draw.h"
#include "font.h"
#include "../system/input_manager.h"
#include "lockscreen.h"
#include "../security/admin.h"

namespace CameraPrompt {

static const int W = 440, H = 190, BW = 124, BH = 38;
static void geo(int* x, int* y) { *x = (Graphics::GetWidth() - W) / 2; *y = (Graphics::GetHeight() - H) / 2; }
static const char* kLabel[3] = { "Never", "Allow once", "Always allow" };
static const char* kLabel2[2] = { "Allow once", "Don't allow" };

static uint32_t s_id;
static int s_focus = 0;
static bool s_moved;
static bool s_can_always;
static int s_nbtns = 3;
static bool s_mic;
static char s_name[Privacy::PATH];     // what the question calls the program
static uint32_t s_nav[4];
static uint32_t s_shown_ms;
static bool s_held[KEY_WLAN + 1];
static bool s_held_live;

static void snapshot_held() {
    s_held_live = false;
    for (int i = 0; i <= KEY_WLAN; i++) {
        s_held[i] = Keyboard::IsKeyDown((Key)i);
        if (s_held[i]) s_held_live = true;
    }
}

// a mouse button needs nothing here: only a new press is a click.
static bool prompt_locked() {
    if ((uint32_t)(Timer::GetRealMs() - s_shown_ms) < 700u) return true;
    if (s_held_live) {
        bool any = false;
        for (int i = 0; i <= KEY_WLAN; i++) if (s_held[i] && Keyboard::IsKeyDown((Key)i)) { any = true; break; }
        if (any) return true;
        s_held_live = false;
    }
    return false;
}

static bool asking() { return VideoDev::Answers().Asking() || MicPrivacy::Answers().Asking(); }

// take over the question to show, the camera's first. every new question has a
// new number and starts locked. false: there is none.
static bool sync_prompt() {
    Privacy::Question q;
    bool mic = false;
    if (!VideoDev::Answers().Get(&q)) { mic = true; if (!MicPrivacy::Answers().Get(&q)) { s_id = 0; return false; } }
    if (q.id == s_id) return true;
    s_id = q.id;
    s_mic = mic;
    s_can_always = q.who.can_always;
    s_nbtns = s_can_always ? 3 : 2;
    s_focus = s_can_always ? 0 : 1;   // safe focus starts on Don't allow for user folders
    s_moved = false;
    s_shown_ms = Timer::GetRealMs();
    // only a file in a protected folder is safe to show by its bare name; for
    // any other the whole path says where it is from.
    const char* name = q.who.prog;
    if (AdminGate::PathIsProtected(name))
        for (const char* c = q.who.prog; *c; c++) if (*c == '/' && c[1]) name = c + 1;
    int n = 0;
    for (; name[n]; n++) s_name[n] = name[n];
    s_name[n] = 0;
    // too long for the box: the start, which holds the folder, and the end stay
    while (n > 24 && FontTTF::MeasureText(14.0f, s_name, true) > W - 48) {
        int cut = n / 2 - 2;
        s_name[cut] = s_name[cut + 1] = s_name[cut + 2] = '.';
        for (int i = cut + 3; i < n; i++) s_name[i] = s_name[i + 1];
        n--;
    }
    snapshot_held();
    for (int i = 0; i < 4; i++) s_nav[i] = InputManager::NavPresses(i);
    return true;
}

bool IsActive() { return !LockScreen::IsUp() && (asking() || VideoDev::InUse() || MicPrivacy::InUse()); }
bool QuestionActive() { return !LockScreen::IsUp() && asking(); }

void Render() {
    if (LockScreen::IsUp()) return;
    const bool question = sync_prompt();
    const MDraw::Palette& P = MDraw::Pal();
    int pill_y = 6;
    if (VideoDev::InUse()) {
        int pw = 132, px = (Graphics::GetWidth() - pw) / 2, py = pill_y;
        MDraw::RoundRect(px, py, pw, 26, 13, 0xFF1E7A34, 0xFF1E7A34, 245);
        MDraw::RoundRect(px + 12, py + 9, 8, 8, 4, 0xFF9CFFB4, 255);
        FontTTF::DrawText(px + 28, py + 5, 13.0f, "Camera is on", 0xFFFFFFFF, true);
        pill_y += 32;
    }
    if (MicPrivacy::InUse()) {
        int pw = 160, px = (Graphics::GetWidth() - pw) / 2, py = pill_y;
        MDraw::RoundRect(px, py, pw, 26, 13, 0xFF1E7A34, 0xFF1E7A34, 245);
        MDraw::RoundRect(px + 12, py + 9, 8, 8, 4, 0xFF9CFFB4, 255);
        FontTTF::DrawText(px + 28, py + 5, 13.0f, "Microphone is on", 0xFFFFFFFF, true);
    }
    if (!question) return;
    Graphics::MarkFullScreenDirty();   // one full pass owns the dim, never a partial scissor pass
    int x, y;
    geo(&x, &y);
    Graphics::FillRectAlpha(0, 0, Graphics::GetWidth(), Graphics::GetHeight(), 110, 0xFF000000);
    MDraw::Shadow(x, y, W, H, 16, 28, 12, P.dark ? 150 : 80);
    MDraw::RoundRect(x, y, W, H, 16, P.panel, P.panel2, 252);
    FontTTF::DrawText(x + 24, y + 22, 19.0f, s_mic ? "Use the microphone?" : "Use the camera?", P.text, true);
    FontTTF::DrawText(x + 24, y + 62, 14.0f, s_name, P.text, true);
    FontTTF::DrawText(x + 24, y + 86, 13.0f, s_mic ? "wants to listen through your microphone." : "wants to see through your camera.", P.text2);
    if (!s_can_always)
        FontTTF::DrawText(x + 24, y + 108, 12.5f, "Programs in your own folder are asked each time.", P.text2);
    int bw = s_can_always ? BW : 150;
    int total = s_nbtns * bw + (s_nbtns - 1) * 12;
    int bx0 = x + (W - total) / 2;
    for (int i = 0; i < s_nbtns; i++) {
        int bx = bx0 + i * (bw + 12), by = y + H - BH - 20;
        const char* lbl = s_can_always ? kLabel[i] : kLabel2[i];
        MDraw::RoundRect(bx, by, bw, BH, 10, i == 0 ? P.panel2 : P.accent, 255);
        MDraw::RoundOutline(bx, by, bw, BH, 10, P.line, 60);
        if (s_focus == i) MDraw::RoundOutline(bx - 2, by - 2, bw + 4, BH + 4, 12, P.accent, 255);
        int tw = FontTTF::MeasureText(13.5f, lbl, true);
        FontTTF::DrawText(bx + (bw - tw) / 2, by + 11, 13.5f, lbl, i == 0 ? P.text : 0xFFFFFFFF, true);
    }
}

static int button_choice(int i) {
    if (s_can_always) return i;
    return i == 0 ? 1 : 3;   // Allow once, Don't allow (not saved)
}

static void answer_prompt(int i) {
    int choice = button_choice(i);
    if (s_mic) MicPrivacy::Answers().Answer(s_id, choice);
    else VideoDev::Answer(choice, s_id);
}

static void move_focus(int dir) {
    if (!sync_prompt() || prompt_locked()) return;
    s_focus = (s_focus + dir + s_nbtns) % s_nbtns;
    s_moved = true;
    Graphics::MarkUIDirty();
}

bool HandleClick(int mx, int my) {
    if (LockScreen::IsUp() || !sync_prompt()) return false;
    if (prompt_locked()) return true;   // ignore clicks under the pointer and until held keys release
    int x, y;
    geo(&x, &y);
    int bw = s_can_always ? BW : 150;
    int total = s_nbtns * bw + (s_nbtns - 1) * 12;
    int bx0 = x + (W - total) / 2;
    for (int i = 0; i < s_nbtns; i++) {
        int bx = bx0 + i * (bw + 12), by = y + H - BH - 20;
        if (mx >= bx && mx < bx + bw && my >= by && my < by + BH) answer_prompt(i);
    }
    return true;   // modal: a stray click answers nothing
}

bool HandleKeys() {
    if (LockScreen::IsUp() || !sync_prompt()) return false;
    if (prompt_locked()) {
        // a nav press made while locked must not replay after it.
        for (int i = 0; i < 4; i++) s_nav[i] = InputManager::NavPresses(i);
        return true;
    }
    bool used = false;
    for (int i = 0; i < 4; i++) {
        uint32_t n = InputManager::NavPresses(i);
        if (n == s_nav[i]) continue;
        s_nav[i] = n;
        move_focus(i < 2 ? (i == 0 ? -1 : 1) : (i == 2 ? -1 : 1));
        used = true;
    }
    return used;
}

bool HandleEsc() {
    static uint32_t seen;
    uint32_t now = InputManager::EscPresses();
    if (LockScreen::IsUp() || !sync_prompt()) { seen = now; return false; }
    if (now == seen) return false;
    seen = now;
    if (prompt_locked()) return true;
    answer_prompt(3);   // Esc = not now, no saved Never
    return true;
}

bool HandleKey(int key) {
    if (LockScreen::IsUp() || !sync_prompt()) return false;
    if (prompt_locked()) return true;
    if (key == '\t') {
        move_focus(Keyboard::GetState().shift ? -1 : 1);
        return true;
    }
    if (key == '\n' || key == '\r') {
        if (!s_can_always || s_focus == 0 || s_moved) answer_prompt(s_focus);
        return true;
    }
    return true;   // plain keys including 1 and 2 never grant
}

}  // namespace CameraPrompt
